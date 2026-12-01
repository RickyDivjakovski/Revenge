#include <windows.h>
#include <dstorage_xs.h>
#include "scarlett_fence.h"
#include "tracked_reads.h"

extern "C" UINT32 revenge_inflate_zlib(const void* input, size_t input_size, void* output, size_t output_size);
extern "C" BOOL WINAPI RevengeCopyPhysicalPages(const ULONG_PTR* ids, size_t count, size_t offset,
                                                  void* buffer, size_t bytes, BOOL write_to_pages);
extern "C" void* WINAPI RevengeRetainPhysicalPages(const ULONG_PTR* ids, size_t count);
extern "C" void WINAPI RevengeReleasePhysicalPages(void* token);

#include <atomic>
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <memory>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <wrl/client.h>

namespace {
using Microsoft::WRL::ComPtr;

std::mutex stats_mutex;
DSTORAGE_STATS stats{};
std::atomic<unsigned> background_decodes{0};
std::atomic<UINT64> completed_background_decodes{0};
std::atomic<UINT64> decode_buffer_growths{0};
std::atomic<DWORD_PTR> storage_affinity{0};
std::atomic<UINT64> observed_worker_affinity{0}, observed_companion_affinity{0};

HRESULT apply_storage_affinity(DWORD_PTR mask, DWORD_PTR& previous, std::atomic<UINT64>& observed) {
    const HANDLE thread = GetCurrentThread();
    previous = SetThreadAffinityMask(thread, mask);
    if (!previous) return HRESULT_FROM_WIN32(GetLastError());
    GROUP_AFFINITY actual{};
    if (!GetThreadGroupAffinity(thread, &actual) || actual.Mask != mask) {
        SetThreadAffinityMask(thread, previous);
        previous = 0;
        return E_UNEXPECTED;
    }
    observed.store(actual.Mask, std::memory_order_release);
    return S_OK;
}

class FileStaging {
public:
    class Object {
    public:
        Object() = default;
        Object(Object&& other) noexcept : owner_(std::exchange(other.owner_, nullptr)) {}
        ~Object() {
            if (!owner_) return;
            std::lock_guard lock(owner_->mutex_);
            --owner_->live_objects_;
        }
    private:
        friend class FileStaging;
        FileStaging* owner_ = nullptr;
    };

    class Slice {
    public:
        Slice() = default;
        Slice(const Slice&) = delete;
        Slice& operator=(const Slice&) = delete;
        ~Slice() {
            if (!owner_) return;
            {
                std::lock_guard lock(owner_->mutex_);
                owner_->active_.erase(offset_);
            }
            owner_->changed_.notify_all();
        }
        unsigned char* data() const { return owner_->bytes_.get() + offset_; }
    private:
        friend class FileStaging;
        FileStaging* owner_ = nullptr;
        UINT32 offset_ = 0;
    };

    HRESULT configure(UINT32 size) {
        switch (size) {
        case DSTORAGE_STAGING_BUFFER_SIZE_0:
        case DSTORAGE_STAGING_BUFFER_SIZE_16MB:
        case DSTORAGE_STAGING_BUFFER_SIZE_20MB:
        case DSTORAGE_STAGING_BUFFER_SIZE_24MB:
        case DSTORAGE_STAGING_BUFFER_SIZE_28MB:
        case DSTORAGE_STAGING_BUFFER_SIZE_32MB:
            break;
        default:
            return E_INVALIDARG;
        }
        std::unique_ptr<unsigned char[]> old;
        {
            std::lock_guard lock(mutex_);
            if (live_objects_) return HRESULT_FROM_WIN32(ERROR_BUSY);
            if (capacity_ != size) {
                old = std::move(bytes_);
                capacity_ = size;
            }
        }
        return S_OK;
    }

    HRESULT register_object(bool creates_file_queue, Object& object) {
        std::lock_guard lock(mutex_);
        if (creates_file_queue && !capacity_) return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
        ++live_objects_;
        object.owner_ = this;
        return S_OK;
    }

    HRESULT acquire(UINT32 size, Slice& slice) {
        std::unique_lock lock(mutex_);
        if (!size || size > capacity_) return E_OUTOFMEMORY;
        if (!bytes_) {
            bytes_.reset(new (std::nothrow) unsigned char[capacity_]);
            if (!bytes_) return E_OUTOFMEMORY;
        }
        UINT32 offset = 0;
        changed_.wait(lock, [&] {
            offset = 0;
            for (const auto& [start, length] : active_) {
                if (size <= start - offset) return true;
                offset = start + length;
            }
            return size <= capacity_ - offset;
        });
        active_.emplace(offset, size);
        slice.owner_ = this;
        slice.offset_ = offset;
        return S_OK;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<UINT32, UINT32> active_;
    std::unique_ptr<unsigned char[]> bytes_;
    UINT32 capacity_ = DSTORAGE_STAGING_BUFFER_SIZE_32MB;
    size_t live_objects_ = 0;
};

FileStaging file_staging;

template<class F>
void update_stats(F update) {
    std::lock_guard lock(stats_mutex);
    update(stats);
}

DSTORAGE_PRIORITY_STATS& priority_stats(DSTORAGE_STATS& stats, DSTORAGE_PRIORITY priority) {
    // The provider currently accepts these two queue priorities.
    return priority == DSTORAGE_PRIORITY_REALTIME ? stats.RealtimePriorityStats : stats.NormalPriorityStats;
}

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE value) : value_(value) {}
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        Handle previous(std::exchange(value_, std::exchange(other.value_, nullptr)));
        return *this;
    }
    ~Handle() { if (get()) CloseHandle(value_); }
    HANDLE get() const { return value_ == INVALID_HANDLE_VALUE ? nullptr : value_; }

private:
    HANDLE value_ = nullptr;
};

HANDLE duplicate(HANDLE handle, DWORD access) {
    if (!handle) {
        SetLastError(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    HANDLE copy = nullptr;
    HANDLE process = GetCurrentProcess();
    if (!DuplicateHandle(process, handle, process, &copy, access, FALSE, 0)) return nullptr;
    return copy;
}

template<class Self, class Interface, class... Bases>
class Object : public Interface {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(Interface)) *out = static_cast<Interface*>(this);
        else if (iid == __uuidof(IUnknown)) *out = static_cast<IUnknown*>(this);
        else if (!((iid == __uuidof(Bases) && (*out = static_cast<Bases*>(this))) || ...)) return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG remaining = --references_;
        if (!remaining) delete static_cast<Self*>(this);
        return remaining;
    }

private:
    std::atomic<ULONG> references_{1};
};

class __declspec(uuid("bd1b9a2d-5154-41d7-8f55-ab55bfbace53")) File final : public Object<File, IDStorageFileX> {
public:
    File(FileStaging::Object registration, Handle handle, const WCHAR* path)
        : registration_(std::move(registration)), handle_(std::move(handle)), path_(path) {
        update_stats([](DSTORAGE_STATS& stats) {
            ++stats.CurrentOpenFileCount;
            ++stats.CumulativeOpenFileCount;
            stats.MaxOpenFileCount = std::max(stats.MaxOpenFileCount, stats.CurrentOpenFileCount);
        });
    }
    ~File() { Close(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        return Object::QueryInterface(iid == __uuidof(File) ? __uuidof(IDStorageFileX) : iid, out);
    }
    void Close() override {
        std::unique_lock lock(mutex_);
        closing_ = true;
        finished_.wait(lock, [&] { return submitted_reads_ == 0; });
        if (!handle_.get()) return;
        handle_ = Handle();
        update_stats([](DSTORAGE_STATS& stats) { --stats.CurrentOpenFileCount; });
    }
    HANDLE GetHandle() override {
        std::lock_guard lock(mutex_);
        return duplicate(closing_ ? nullptr : handle_.get(), GENERIC_READ | SYNCHRONIZE);
    }
    HANDLE retain_for_submission() {
        std::lock_guard lock(mutex_);
        if (closing_) return nullptr;
        ++submitted_reads_;
        return handle_.get();
    }
    void finish_submission() {
        std::lock_guard lock(mutex_);
        if (--submitted_reads_ == 0) finished_.notify_all();
    }
    const std::wstring& path() const { return path_; }

private:
    FileStaging::Object registration_;
    std::mutex mutex_;
    std::condition_variable finished_;
    Handle handle_;
    std::wstring path_;
    size_t submitted_reads_ = 0;
    bool closing_ = false;
};

class __declspec(uuid("43736248-56c2-4060-b18c-f452944e00d5")) Status final : public Object<Status, IDStorageStatusArrayX> {
public:
    explicit Status(UINT32 size) : slots_(size, S_OK) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        return Object::QueryInterface(iid == __uuidof(Status) ? __uuidof(IDStorageStatusArrayX) : iid, out);
    }
    bool IsComplete(UINT32 index) override {
        return GetHResult(index) != E_PENDING;
    }
    HRESULT GetHResult(UINT32 index) override {
        std::lock_guard lock(mutex_);
        return index < slots_.size() ? slots_[index] : E_INVALIDARG;
    }
    bool mark_pending(UINT32 index, HRESULT* previous = nullptr) {
        std::lock_guard lock(mutex_);
        if (index >= slots_.size() || slots_[index] == E_PENDING) return false;
        if (previous) *previous = slots_[index];
        slots_[index] = E_PENDING;
        return true;
    }
    void complete(UINT32 index, HRESULT status) {
        std::lock_guard lock(mutex_);
        slots_[index] = status;
    }

private:
    std::mutex mutex_;
    std::vector<HRESULT> slots_;
};

template<class Implementation, class Interface>
ComPtr<Implementation> provider_object(Interface* input) {
    ComPtr<Implementation> result;
    if (input) {
        void* object = nullptr;
        if (SUCCEEDED(input->QueryInterface(__uuidof(Implementation), &object))) {
            result.Attach(static_cast<Implementation*>(static_cast<Interface*>(object)));
        }
    }
    return result;
}

struct Work {
    DSTORAGE_COMMAND_TYPE type = DSTORAGE_COMMAND_TYPE_REQUEST;
    DSTORAGE_REQUEST request{};
    std::vector<ULONG_PTR> source_pages;
    std::vector<ULONG_PTR> destination_pages;
    std::unique_ptr<void, decltype(&RevengeReleasePhysicalPages)> source_pin{nullptr, RevengeReleasePhysicalPages};
    std::unique_ptr<void, decltype(&RevengeReleasePhysicalPages)> destination_pin{nullptr, RevengeReleasePhysicalPages};
    ComPtr<File> file;
    HANDLE submitted_file = nullptr;
    Handle event;
    std::unique_ptr<ID3D12Fence, decltype(&revenge::scarlett::release)> fence{nullptr, revenge::scarlett::release};
    UINT64 fence_value = 0;
    ComPtr<Status> status;
    UINT32 index = 0;
    HRESULT validation = S_OK;
    bool cancelled = false;

    void finish_io() {
        source_pin.reset();
        destination_pin.reset();
        if (std::exchange(submitted_file, nullptr)) file->finish_submission();
    }

    HRESULT retain_pages() {
        if (!source_pages.empty()) {
            source_pin.reset(RevengeRetainPhysicalPages(source_pages.data(), source_pages.size()));
            if (!source_pin) return HRESULT_FROM_WIN32(GetLastError());
        }
        if (!destination_pages.empty()) {
            destination_pin.reset(RevengeRetainPhysicalPages(destination_pages.data(), destination_pages.size()));
            if (!destination_pin) {
                const HRESULT status = HRESULT_FROM_WIN32(GetLastError());
                source_pin.reset();
                return status;
            }
        }
        return S_OK;
    }
};

bool can_decode_pair(const Work& first, const Work& second) {
    const auto eligible = [](const Work& item) {
        constexpr UINT32 max_parallel_destination = 4 * 1024 * 1024;
        return item.type == DSTORAGE_COMMAND_TYPE_REQUEST && !item.cancelled && SUCCEEDED(item.validation) &&
            item.submitted_file && item.request.Options.ZlibDecompress && !item.request.Options.DestinationIsPhysicalPages &&
            item.request.DestinationSize <= max_parallel_destination;
    };
    if (!eligible(first) || !eligible(second)) return false;
    const auto left = reinterpret_cast<ULONG_PTR>(first.request.Destination);
    const auto right = reinterpret_cast<ULONG_PTR>(second.request.Destination);
    return left < right ? first.request.DestinationSize <= right - left
                        : second.request.DestinationSize <= left - right;
}

bool reserve_background_decode() {
    static const bool available = std::thread::hardware_concurrency() >= 4;
    if (!available) return false;
    auto running = background_decodes.load(std::memory_order_relaxed);
    while (running < 2) {
        if (background_decodes.compare_exchange_weak(running, running + 1, std::memory_order_relaxed)) return true;
    }
    return false;
}

constexpr size_t physical_page_size = 64 * 1024;

void snapshot_pages(PULONG_PTR pages, UINT16 offset, UINT32 bytes, std::vector<ULONG_PTR>& output) {
    size_t count = (static_cast<size_t>(offset) + bytes + physical_page_size - 1) / physical_page_size;
    output.assign(pages, pages + count);
}

HRESULT read_range(HANDLE file, HANDLE event, const DSTORAGE_REQUEST& request) {
    OVERLAPPED io{};
    io.Offset = static_cast<DWORD>(request.FileOffset);
    io.OffsetHigh = static_cast<DWORD>(request.FileOffset >> 32);
    io.hEvent = event;
    if (!ResetEvent(event)) return HRESULT_FROM_WIN32(GetLastError());
    if (!ReadFile(file, request.Destination, request.SourceSize, nullptr, &io)) {
        const DWORD error = GetLastError();
        if (error != ERROR_IO_PENDING) return HRESULT_FROM_WIN32(error);
    }
    DWORD count = 0;
    if (!GetOverlappedResult(file, &io, &count, TRUE)) return HRESULT_FROM_WIN32(GetLastError());
    return count == request.SourceSize ? S_OK : HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
}

HRESULT read_submitted(HANDLE file, HANDLE event, const DSTORAGE_REQUEST& request) {
    update_stats([](DSTORAGE_STATS& stats) {
        ++stats.PendingStorageRequestCount;
        ++stats.TotalStorageRequestCount;
    });
    const HRESULT status = read_range(file, event, request);
    update_stats([&](DSTORAGE_STATS& stats) {
        --stats.PendingStorageRequestCount;
        if (FAILED(status)) ++stats.StorageErrors;
    });
    return status;
}

class Queue final : public Object<Queue, IDStorageQueueX2, IDStorageQueueX1, IDStorageQueueX>, public IRevengeStorageTrackedReads1 {
public:
    Queue(FileStaging::Object registration, const DSTORAGE_QUEUE_DESC& desc, DSTORAGE_QUEUE_OPTIONS options, Handle error, Handle io)
        : registration_(std::move(registration)), name_(desc.Name ? desc.Name : ""), desc_(desc), options_(options), error_event_(std::move(error)),
          io_event_(std::move(io)), worker_([this] { process(); }) {
        desc_.Name = desc.Name ? name_.c_str() : nullptr;
        update_stats([&](DSTORAGE_STATS& stats) {
            auto& priority = priority_stats(stats, desc_.Priority);
            ++priority.CurrentQueueCount;
            ++priority.CumulativeQueueCount;
            priority.MaxQueueCount = std::max(priority.MaxQueueCount, priority.CurrentQueueCount);
        });
    }
    ~Queue() { Close(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IRevengeStorageTrackedReads)) *out = static_cast<IRevengeStorageTrackedReads*>(this);
        else if (iid == __uuidof(IRevengeStorageTrackedReads1)) *out = static_cast<IRevengeStorageTrackedReads1*>(this);
        else return Object::QueryInterface(iid, out);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return Object::AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return Object::Release(); }

    void EnqueueRequest(const DSTORAGE_REQUEST* request) override {
        enqueue(prepare_request(request));
    }

    HRESULT STDMETHODCALLTYPE SubmitRead(const DSTORAGE_REQUEST* request, IDStorageStatusArrayX* status,
        UINT32 index, ID3D12Fence* ready, UINT64 value) override {
        return admit_read(request, status, index, ready, value, true);
    }

    HRESULT STDMETHODCALLTYPE EnqueueRead(const DSTORAGE_REQUEST* request, IDStorageStatusArrayX* status,
        UINT32 index, ID3D12Fence* ready, UINT64 value) override {
        return admit_read(request, status, index, ready, value, false);
    }

private:
    HRESULT admit_read(const DSTORAGE_REQUEST* request, IDStorageStatusArrayX* status,
        UINT32 index, ID3D12Fence* ready, UINT64 value, bool submit) {
        if (!request || desc_.SourceType != DSTORAGE_REQUEST_SOURCE_FILE || !ready || !value || value == UINT64_MAX)
            return E_INVALIDARG;
        auto result = provider_object<Status>(status);
        if (!result) return E_INVALIDARG;
        auto work = prepare_request(request);
        if (FAILED(work.validation)) return work.validation;
        work.status = result;
        work.index = index;
        revenge::scarlett::retain(ready);
        work.fence.reset(ready);
        work.fence_value = value;
        std::lock_guard lock(mutex_);
        if (closed_) return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
        if (!empty_slots()) return E_PENDING;
        HRESULT previous;
        if (!result->mark_pending(index, &previous)) return E_INVALIDARG;
        try {
            pending_.push_back(std::move(work));
        } catch (const std::bad_alloc&) {
            result->complete(index, previous);
            return E_OUTOFMEMORY;
        }
        const auto& queued = pending_.back();
        update_stats([&](DSTORAGE_STATS& stats) {
            auto& priority = priority_stats(stats, desc_.Priority);
            ++priority.PendingRequestCount;
            ++priority.TotalRequestCount;
            priority.TotalRequestSourceByteCount += queued.request.SourceSize;
            priority.TotalRequestDestinationByteCount += queued.request.DestinationSize;
            ++priority.TotalStatusCount;
            ++priority.TotalFenceCount;
        });
        if (submit || (!options_.AutoSubmitDisabled && pending_.size() - ready_ >= threshold())) submit_locked();
        return S_OK;
    }

    Work prepare_request(const DSTORAGE_REQUEST* request) {
        Work work;
        work.validation = E_INVALIDARG;
        if (request) {
            work.request = *request;
            DSTORAGE_REQUEST_OPTIONS supported{};
            supported.SourceType = desc_.SourceType;
            supported.ZlibDecompress = request->Options.ZlibDecompress;
            supported.DestinationIsPhysicalPages = request->Options.DestinationIsPhysicalPages;
            if (desc_.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY) {
                supported.SourceIsPhysicalPages = request->Options.SourceIsPhysicalPages;
            }
            if (request->Options.SourceType != desc_.SourceType) {
                work.validation = E_INVALIDARG;
            } else if (request->Options.AsUINT64 != supported.AsUINT64 || request->IntermediateSize != 0) {
                work.validation = E_NOTIMPL;
            } else if (supported.ZlibDecompress && desc_.SourceType == DSTORAGE_REQUEST_SOURCE_FILE &&
                       request->FileOffset % 16 != 0) {
                work.validation = E_DSTORAGE_INVALID_FILE_OFFSET;
            } else if ((supported.DestinationIsPhysicalPages ? request->DestinationPageArray != nullptr :
                                                               request->Destination != nullptr) && request->SourceSize > 0 &&
                       request->DestinationSize <= DSTORAGE_MAX_DESTINATION_SIZE &&
                       (supported.ZlibDecompress ? request->SourceSize < request->DestinationSize
                                                 : request->SourceSize == request->DestinationSize)) {
                if (desc_.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY &&
                    (supported.SourceIsPhysicalPages ? request->SourcePageArray != nullptr : request->Source != nullptr)) {
                    work.validation = S_OK;
                } else if (desc_.SourceType == DSTORAGE_REQUEST_SOURCE_FILE && request->File &&
                           request->FileOffset <= UINT64_MAX - request->SourceSize) {
                    work.file = provider_object<File>(request->File);
                    work.validation = work.file ? S_OK : E_INVALIDARG;
                }
            }
            if (SUCCEEDED(work.validation)) {
                try {
                    if (supported.SourceIsPhysicalPages) snapshot_pages(request->SourcePageArray,
                        request->SourcePageOffset, request->SourceSize, work.source_pages);
                    if (supported.DestinationIsPhysicalPages) snapshot_pages(request->DestinationPageArray,
                        request->DestinationPageOffset, request->DestinationSize, work.destination_pages);
                    work.validation = work.retain_pages();
                } catch (const std::bad_alloc&) {
                    work.validation = E_OUTOFMEMORY;
                }
            }
        }
        return work;
    }

public:
    void EnqueueStatus(IDStorageStatusArrayX* status, UINT32 index) override {
        Work work;
        work.type = DSTORAGE_COMMAND_TYPE_STATUS;
        work.index = index;
        // The provider only accepts arrays created by its factory.
        auto owned = provider_object<Status>(status);
        if (owned && owned->mark_pending(index)) {
            work.status = std::move(owned);
        } else {
            work.validation = E_INVALIDARG;
        }
        enqueue(std::move(work));
    }

    void EnqueueSignal(ID3D12Fence* fence, UINT64 value) override {
        Work work;
        work.type = DSTORAGE_COMMAND_TYPE_SIGNAL;
        work.fence_value = value;
        if (fence) {
            revenge::scarlett::retain(fence);
            work.fence.reset(fence);
        } else {
            work.validation = E_INVALIDARG;
        }
        enqueue(std::move(work));
    }

    void STDMETHODCALLTYPE EnqueueSetEvent(HANDLE event) override {
        Work work;
        work.type = DSTORAGE_COMMAND_TYPE_EVENT;
        work.event = Handle(duplicate(event, EVENT_MODIFY_STATE));
        if (!work.event.get()) work.validation = HRESULT_FROM_WIN32(GetLastError());
        enqueue(std::move(work));
    }

    void Submit() override {
        std::lock_guard lock(mutex_);
        if (!closed_) submit_locked();
    }

    void CancelRequestsWithTag(UINT64 mask, UINT64 value) override {
        std::lock_guard lock(mutex_);
        if (closed_) return;
        for (auto& work : pending_) {
            if (work.type == DSTORAGE_COMMAND_TYPE_REQUEST &&
                (work.request.CancellationTag & mask) == value) work.cancelled = true;
        }
    }

    void Close() override {
        std::lock_guard join_lock(join_mutex_);
        {
            std::lock_guard lock(mutex_);
            if (closed_) return;
            closed_ = true;
            update_stats([&](DSTORAGE_STATS& stats) { --priority_stats(stats, desc_.Priority).CurrentQueueCount; });
            ready_ = 0;
            wake_.notify_all();
        }
        // Let already executing requests publish their earlier fence values first.
        if (worker_.joinable()) worker_.join();
        std::unique_lock lock(mutex_);
        while (!pending_.empty()) {
            Work work = std::move(pending_.front());
            pending_.pop_front();
            lock.unlock();
            work.finish_io();
            lock.lock();
            constexpr auto aborted = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
            if (work.type == DSTORAGE_COMMAND_TYPE_REQUEST) {
                update_stats([&](DSTORAGE_STATS& stats) { --priority_stats(stats, desc_.Priority).PendingRequestCount; });
                if (work.status) complete_tracked_read(work, aborted);
            } else if (work.status) {
                work.status->complete(work.index, aborted);
            }
        }
    }

    HANDLE GetErrorEvent() override { return duplicate(error_event_.get(), SYNCHRONIZE); }

    void RetrieveErrorRecord(DSTORAGE_ERROR_RECORD* record) override {
        if (!record) return;
        std::lock_guard lock(mutex_);
        *record = errors_;
        errors_ = {};
        errors_.FirstFailure.CommandType = DSTORAGE_COMMAND_TYPE_NONE;
        ResetEvent(error_event_.get());
    }

    void Query(DSTORAGE_QUEUE_INFO* info) override {
        if (!info) return;
        std::lock_guard lock(mutex_);
        *info = {};
        info->Desc = desc_;
        if (!closed_) {
            info->EmptySlotCount = empty_slots();
            info->RequestCountUntilAutoSubmit = until_submit();
        }
    }

    void Query1(DSTORAGE_QUEUE_INFO1* info) override {
        if (!info) return;
        std::lock_guard lock(mutex_);
        *info = {};
        info->Desc = {desc_.SourceType, desc_.Capacity, desc_.Priority, desc_.Name, options_};
        if (!closed_) {
            info->EmptySlotCount = empty_slots();
            info->RequestCountUntilAutoSubmit = until_submit();
        }
    }

private:
    size_t threshold() const { return desc_.Capacity / 2 + 1; }
    UINT16 empty_slots() const { return static_cast<UINT16>(desc_.Capacity - 1 - pending_.size() - in_flight_); }
    UINT16 until_submit() const {
        return options_.AutoSubmitDisabled ? 0 : static_cast<UINT16>(threshold() - (pending_.size() - ready_));
    }

    void submit_locked() {
        for (size_t index = ready_; index < pending_.size(); ++index) {
            auto& work = pending_[index];
            if (work.file && SUCCEEDED(work.validation) && !work.cancelled) {
                work.submitted_file = work.file->retain_for_submission();
                if (!work.submitted_file) work.validation = HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
            }
        }
        ready_ = pending_.size();
        wake_.notify_all();
    }

    void enqueue(Work work) {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return closed_ || pending_.size() + in_flight_ < desc_.Capacity - size_t{1}; });
        HRESULT failure = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
        if (!closed_) {
            try {
                pending_.push_back(std::move(work));
                const auto& queued = pending_.back();
                update_stats([&](DSTORAGE_STATS& stats) {
                    auto& priority = priority_stats(stats, desc_.Priority);
                    if (queued.type == DSTORAGE_COMMAND_TYPE_REQUEST) {
                        ++priority.PendingRequestCount;
                        ++priority.TotalRequestCount;
                        priority.TotalRequestSourceByteCount += queued.request.SourceSize;
                        priority.TotalRequestDestinationByteCount += queued.request.DestinationSize;
                    } else if (queued.type == DSTORAGE_COMMAND_TYPE_STATUS) ++priority.TotalStatusCount;
                    else if (queued.type == DSTORAGE_COMMAND_TYPE_SIGNAL) ++priority.TotalFenceCount;
                });
                if (!options_.AutoSubmitDisabled && pending_.size() - ready_ >= threshold()) submit_locked();
                return;
            } catch (const std::bad_alloc&) {
                failure = E_OUTOFMEMORY;
                record_failure(work, failure, work.type);
                if (SUCCEEDED(first_failure_)) first_failure_ = failure;
            }
        }
        if (work.status) work.status->complete(work.index, failure);
    }

    struct DecodeBuffers {
        std::vector<unsigned char> input, output;

        static void resize(std::vector<unsigned char>& buffer, size_t bytes) {
            const bool grows = bytes > buffer.capacity();
            buffer.resize(bytes);
            if (grows) decode_buffer_growths.fetch_add(1, std::memory_order_relaxed);
        }

        void trim() {
            constexpr size_t idle_capacity = 64 * 1024;
            if (input.capacity() > idle_capacity) std::vector<unsigned char>().swap(input);
            if (output.capacity() > idle_capacity) std::vector<unsigned char>().swap(output);
        }
    };

    static HRESULT process_request(const Work& work, HANDLE event, DecodeBuffers& buffers, bool deferred = false) {
        const auto& request = work.request;
        if (!request.Options.ZlibDecompress && work.source_pages.empty() && work.destination_pages.empty()) {
            if (work.submitted_file) return read_submitted(work.submitted_file, event, request);
            std::memmove(request.Destination, request.Source, request.SourceSize);
            return S_OK;
        }

        try {
            FileStaging::Slice stage;
            auto& compressed = buffers.input;
            const void* source = nullptr;
            if (work.submitted_file) {
                HRESULT status = file_staging.acquire(request.SourceSize, stage);
                if (FAILED(status)) return status;
                auto read = request;
                read.Destination = stage.data();
                status = read_submitted(work.submitted_file, event, read);
                if (FAILED(status)) return status;
                source = stage.data();
            } else if (!work.source_pages.empty()) {
                DecodeBuffers::resize(compressed, request.SourceSize);
                if (!RevengeCopyPhysicalPages(work.source_pages.data(), work.source_pages.size(),
                    request.SourcePageOffset, compressed.data(), compressed.size(), FALSE)) {
                    return HRESULT_FROM_WIN32(GetLastError());
                }
                source = compressed.data();
            } else {
                source = request.Source;
            }
            auto& output = buffers.output;
            if (request.Options.ZlibDecompress) {
                // Publish output only after the stream and checksum are verified.
                DecodeBuffers::resize(output, request.DestinationSize);
                update_stats([](DSTORAGE_STATS& stats) {
                    ++stats.TotalDecompressionRequestCount;
                    ++stats.PendingDecompressionRequestCount;
                });
                const UINT32 decoded = revenge_inflate_zlib(source, request.SourceSize, output.data(), output.size());
                update_stats([&](DSTORAGE_STATS& stats) {
                    --stats.PendingDecompressionRequestCount;
                    if (decoded != 0) ++stats.DecompressionErrors;
                });
                if (decoded == 2) return E_DSTORAGE_ZLIB_PARITY_FAIL;
                if (decoded != 0) return E_DSTORAGE_ZLIB_BAD_DATA;
                if (deferred) return S_OK;
                source = output.data();
            }
            if (!work.destination_pages.empty()) {
                if (!RevengeCopyPhysicalPages(work.destination_pages.data(), work.destination_pages.size(),
                    request.DestinationPageOffset, const_cast<void*>(source), request.DestinationSize, TRUE)) {
                    return HRESULT_FROM_WIN32(GetLastError());
                }
            } else {
                std::memcpy(request.Destination, source, request.DestinationSize);
            }
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

    struct DeferredDecode {
        const Work& work;
        HANDLE event;
        DecodeBuffers& buffers;
        DWORD_PTR affinity = 0;
        HRESULT result = E_UNEXPECTED;
    };

    static void CALLBACK decode_on_worker(PTP_CALLBACK_INSTANCE, void* argument, PTP_WORK) {
        auto& decode = *static_cast<DeferredDecode*>(argument);
        DWORD_PTR previous = 0;
        if (decode.affinity) {
            decode.result = apply_storage_affinity(decode.affinity, previous, observed_companion_affinity);
            if (FAILED(decode.result)) return;
        }
        decode.result = process_request(decode.work, decode.event, decode.buffers, true);
        if (previous && !SetThreadAffinityMask(GetCurrentThread(), previous)) {
            decode.result = HRESULT_FROM_WIN32(GetLastError());
        }
        completed_background_decodes.fetch_add(1, std::memory_order_relaxed);
    }

    HRESULT process_work(const Work& work, DecodeBuffers& buffers) {
        if (work.cancelled) return S_OK;
        if (FAILED(work.validation)) return work.validation;
        if (work.type == DSTORAGE_COMMAND_TYPE_REQUEST) {
            const HRESULT result = process_request(work, io_event_.get(), buffers);
            buffers.trim();
            return result;
        }
        if (work.type == DSTORAGE_COMMAND_TYPE_EVENT && !SetEvent(work.event.get())) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        return work.fence ? revenge::scarlett::signal(work.fence.get(), work.fence_value) : S_OK;
    }

    void complete_tracked_read(const Work& work, HRESULT result) {
        // Release backing and publish the per-read result before waking the consumer.
        work.status->complete(work.index, result);
        const HRESULT signal = revenge::scarlett::signal(work.fence.get(), work.fence_value);
        if (FAILED(signal)) {
            record_failure(work, signal, DSTORAGE_COMMAND_TYPE_SIGNAL);
            if (SUCCEEDED(result)) work.status->complete(work.index, signal);
        }
    }

    void complete(const Work& work, HRESULT result) {
        if (work.type == DSTORAGE_COMMAND_TYPE_REQUEST) {
            update_stats([&](DSTORAGE_STATS& stats) { --priority_stats(stats, desc_.Priority).PendingRequestCount; });
            if (work.status) {
                if (!work.cancelled && FAILED(result)) record_failure(work, result, work.type);
                complete_tracked_read(work, work.cancelled ? HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED) : result);
                return;
            }
        }
        if (FAILED(result)) {
            record_failure(work, result, work.type);
            if (SUCCEEDED(first_failure_)) first_failure_ = result;
        }
        if (work.status) {
            work.status->complete(work.index, first_failure_);
            first_failure_ = S_OK;
        }
    }

    void process() {
        DecodeBuffers primary_buffers, companion_buffers;
        Handle companion_event;
        DWORD_PTR applied_affinity = 0;
        std::unique_lock lock(mutex_);
        const auto retire = [&](Work& item, HRESULT result) {
            item.finish_io();
            lock.lock();
            complete(item, result);
            --in_flight_;
            wake_.notify_all();
            lock.unlock();
        };
        for (;;) {
            wake_.wait(lock, [&] { return closed_ || ready_ != 0; });
            if (closed_) return;
            Work work = std::move(pending_.front());
            pending_.pop_front();
            --ready_;
            Work companion;
            const bool paired = ready_ && can_decode_pair(work, pending_.front()) && reserve_background_decode();
            if (paired) {
                companion = std::move(pending_.front());
                pending_.pop_front();
                --ready_;
            }
            in_flight_ = paired ? 2 : 1;
            lock.unlock();
            const DWORD_PTR affinity = storage_affinity.load(std::memory_order_acquire);
            HRESULT affinity_status = S_OK;
            if (affinity && affinity != applied_affinity && work.type == DSTORAGE_COMMAND_TYPE_REQUEST &&
                !work.cancelled && SUCCEEDED(work.validation)) {
                DWORD_PTR previous = 0;
                affinity_status = apply_storage_affinity(affinity, previous, observed_worker_affinity);
                if (SUCCEEDED(affinity_status)) applied_affinity = affinity;
            }
            if (FAILED(affinity_status)) {
                retire(work, affinity_status);
                if (paired) {
                    background_decodes.fetch_sub(1, std::memory_order_relaxed);
                    retire(companion, affinity_status);
                }
            } else if (paired) {
                if (!companion_event.get()) companion_event = Handle(CreateEventW(nullptr, FALSE, FALSE, nullptr));
                DeferredDecode decode{companion, companion_event.get(), companion_buffers, affinity};
                PTP_WORK callback = decode.event ? CreateThreadpoolWork(decode_on_worker, &decode, nullptr) : nullptr;
                if (callback) SubmitThreadpoolWork(callback);
                retire(work, process_work(work, primary_buffers));
                HRESULT companion_result = S_OK;
                if (callback) {
                    WaitForThreadpoolWorkCallbacks(callback, FALSE);
                    CloseThreadpoolWork(callback);
                    companion_result = decode.result;
                    if (SUCCEEDED(companion_result)) {
                        const auto& output = companion_buffers.output;
                        std::memcpy(companion.request.Destination, output.data(), output.size());
                    }
                    companion_buffers.trim();
                } else {
                    companion_result = process_work(companion, primary_buffers);
                }
                background_decodes.fetch_sub(1, std::memory_order_relaxed);
                retire(companion, companion_result);
            } else {
                retire(work, process_work(work, primary_buffers));
            }
            work = Work{};
            companion = Work{};
            lock.lock();
        }
    }

    void record_failure(const Work& work, HRESULT status, DSTORAGE_COMMAND_TYPE type) {
        update_stats([](DSTORAGE_STATS& stats) { ++stats.ErrorCount; });
        if (errors_.FailureCount == 0) {
            auto& first = errors_.FirstFailure;
            first.HResult = status;
            first.CommandType = type;
            if (type == DSTORAGE_COMMAND_TYPE_REQUEST) {
                first.Request.Options = work.request.Options;
                first.Request.DestinationSize = work.request.DestinationSize;
                first.Request.SourceSize = work.request.SourceSize;
                first.Request.CancellationTag = work.request.CancellationTag;
                if (!work.request.Options.DestinationIsPhysicalPages) {
                    first.Request.Destination = work.request.Destination;
                }
                if (work.request.Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE) {
                    first.Request.FileOffset = work.request.FileOffset;
                    if (work.file) wcsncpy_s(first.Request.Filename, work.file->path().c_str(), _TRUNCATE);
                } else if (!work.request.Options.SourceIsPhysicalPages) {
                    first.Request.Source = work.request.Source;
                }
            } else if (type == DSTORAGE_COMMAND_TYPE_STATUS) {
                first.Status.Index = work.index;
            } else if (type == DSTORAGE_COMMAND_TYPE_SIGNAL) {
                first.Signal.Fence = work.fence.get();
                first.Signal.Value = work.fence_value;
            }
        }
        if (errors_.FailureCount < UINT32_MAX) ++errors_.FailureCount;
        SetEvent(error_event_.get());
    }

    FileStaging::Object registration_;
    std::string name_;
    DSTORAGE_QUEUE_DESC desc_;
    DSTORAGE_QUEUE_OPTIONS options_;
    Handle error_event_;
    Handle io_event_;
    std::mutex join_mutex_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Work> pending_;
    size_t ready_ = 0;
    size_t in_flight_ = 0;
    bool closed_ = false;
    HRESULT first_failure_ = S_OK;
    DSTORAGE_ERROR_RECORD errors_{};
    std::thread worker_;
};

template<class... Interfaces>
HRESULT prepare_output(REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    return (((iid == __uuidof(Interfaces)) || ...) || iid == __uuidof(IUnknown)) ? S_OK : E_NOINTERFACE;
}

template<class Interface, class Class, class... Args>
HRESULT create(void** out, Args&&... args) {
    try {
        *out = static_cast<Interface*>(new Class(std::forward<Args>(args)...));
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::system_error&) {
        return HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES);
    }
}

class Factory final : public Object<Factory, IDStorageFactoryX2, IDStorageFactoryX1, IDStorageFactoryX> {
public:
    HRESULT CreateQueue(const DSTORAGE_QUEUE_DESC* desc, REFIID iid, void** out) override {
        return create_queue(desc, {}, iid, out);
    }

    HRESULT CreateQueue1(const DSTORAGE_QUEUE_DESC1* desc, REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!desc || desc->Options.Reserved != 0) return E_INVALIDARG;
        const DSTORAGE_QUEUE_DESC base{desc->SourceType, desc->Capacity, desc->Priority, desc->Name};
        return create_queue(&base, desc->Options, iid, out);
    }

    void GetStats(DSTORAGE_STATS* out) override {
        if (out) update_stats([&](DSTORAGE_STATS& stats) { *out = stats; });
    }

    HRESULT create_queue(const DSTORAGE_QUEUE_DESC* desc, DSTORAGE_QUEUE_OPTIONS options, REFIID iid, void** out) {
        HRESULT status = prepare_output<IDStorageQueueX2, IDStorageQueueX1, IDStorageQueueX>(iid, out);
        if (FAILED(status)) return status;
        if (!desc || desc->Capacity < DSTORAGE_MIN_QUEUE_CAPACITY ||
            desc->Capacity > DSTORAGE_MAX_QUEUE_CAPACITY) return E_INVALIDARG;
        const bool file_queue = desc->SourceType == DSTORAGE_REQUEST_SOURCE_FILE &&
            desc->Priority == DSTORAGE_PRIORITY_NORMAL;
        const bool memory_queue = desc->SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY &&
            desc->Priority == DSTORAGE_PRIORITY_REALTIME;
        if (!file_queue && !memory_queue) return E_NOTIMPL;
        FileStaging::Object registration;
        status = file_staging.register_object(file_queue, registration);
        if (FAILED(status)) return status;
        Handle error(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!error.get()) return HRESULT_FROM_WIN32(GetLastError());
        Handle io(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!io.get()) return HRESULT_FROM_WIN32(GetLastError());
        if (iid == __uuidof(IDStorageQueueX2)) {
            return create<IDStorageQueueX2, Queue>(out, std::move(registration), *desc, options, std::move(error), std::move(io));
        } else if (iid == __uuidof(IDStorageQueueX1)) {
            return create<IDStorageQueueX1, Queue>(out, std::move(registration), *desc, options, std::move(error), std::move(io));
        }
        return create<IDStorageQueueX, Queue>(out, std::move(registration), *desc, options, std::move(error), std::move(io));
    }

    HRESULT OpenFile(const WCHAR* path, REFIID iid, void** out) override {
        HRESULT status = prepare_output<IDStorageFileX>(iid, out);
        if (FAILED(status)) return status;
        if (!path || !*path) return E_INVALIDARG;
        FileStaging::Object registration;
        status = file_staging.register_object(false, registration);
        if (FAILED(status)) return status;
        Handle file(CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr));
        if (!file.get()) return HRESULT_FROM_WIN32(GetLastError());
        if (GetFileType(file.get()) != FILE_TYPE_DISK) return E_INVALIDARG;
        return create<IDStorageFileX, File>(out, std::move(registration), std::move(file), path);
    }

    HRESULT CreateStatusArray(UINT32 capacity, PCSTR, REFIID iid, void** out) override {
        HRESULT status = prepare_output<IDStorageStatusArrayX>(iid, out);
        if (FAILED(status)) return status;
        if (!capacity || capacity > 0x2000) return E_INVALIDARG;
        return create<IDStorageStatusArrayX, Status>(out, capacity);
    }

    HRESULT SetCpuAffinity(UINT64 affinity) override {
        if (!affinity) return E_INVALIDARG;
        if (GetActiveProcessorGroupCount() != 1) return E_NOTIMPL;
        DWORD_PTR process = 0, system = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system)) return HRESULT_FROM_WIN32(GetLastError());
        if (affinity & ~static_cast<UINT64>(process)) return E_INVALIDARG;
        storage_affinity.store(static_cast<DWORD_PTR>(affinity), std::memory_order_release);
        return S_OK;
    }
    void SetDebugFlags(UINT32 flags) override {
        if (flags) OutputDebugStringW(L"Revenge DirectStorage debug flags are unsupported\n");
    }
    HRESULT SetStagingBufferSize(UINT32 size) override { return file_staging.configure(size); }
};
}

extern "C" UINT64 WINAPI RevengeGetDirectStorageBackgroundDecodeCount() {
    return completed_background_decodes.load(std::memory_order_relaxed);
}

extern "C" UINT64 WINAPI RevengeGetDirectStorageDecodeBufferGrowths() {
    return decode_buffer_growths.load(std::memory_order_relaxed);
}

extern "C" UINT64 WINAPI RevengeGetDirectStorageObservedAffinity(BOOL companion) {
    return (companion ? observed_companion_affinity : observed_worker_affinity).load(std::memory_order_acquire);
}

HRESULT WINAPI DStorageGetFactory(REFIID iid, void** out) {
    static Factory factory;
    return factory.QueryInterface(iid, out);
}
