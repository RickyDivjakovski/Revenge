#include "desktop_fence.h"
#include "development_cache.h"

#include <d3d12.h>
#include "development/pipeline_stream.h"
#include <dxgi1_4.h>
#include <psapi.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <new>
#include <memory>
#include <map>
#include <mutex>
#include <utility>
#include <vector>
#include <wrl/client.h>

namespace revenge::desktop {
using Microsoft::WRL::ComPtr;

namespace {
using MemoryClass = RevengeGraphicsMemoryClass;

struct AllocationLedger {
    std::mutex lock;
    RevengeGraphicsMemorySnapshot totals{};
    std::atomic<UINT64> local_commit_bytes{0};
    std::atomic<UINT64> local_upload_bytes{0};

    static bool charges_local_commit(MemoryClass category) {
        return category == MemoryClass::Device || category == MemoryClass::Texture ||
            category == MemoryClass::CopyScratch || category == MemoryClass::PlacedHeap;
    }

    void created(MemoryClass category, UINT64 bytes) {
        std::lock_guard guard(lock);
        auto& entry = totals.classes[static_cast<unsigned>(category)];
        ++entry.created;
        ++entry.live_resources;
        entry.live_bytes += bytes;
        entry.peak_bytes = std::max(entry.peak_bytes, entry.live_bytes);
        totals.live_bytes += bytes;
        totals.peak_bytes = std::max(totals.peak_bytes, totals.live_bytes);
        if (charges_local_commit(category)) local_commit_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }

    void released(MemoryClass category, UINT64 bytes) {
        std::lock_guard guard(lock);
        auto& entry = totals.classes[static_cast<unsigned>(category)];
        ++entry.released;
        --entry.live_resources;
        entry.live_bytes -= bytes;
        totals.live_bytes -= bytes;
        if (charges_local_commit(category)) local_commit_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    }
};

struct LocalUploadReservation {
    std::shared_ptr<AllocationLedger> ledger;
    UINT64 bytes = 0;

    ~LocalUploadReservation() {
        if (bytes) ledger->local_upload_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    }
};

// Use native final release as the accounting boundary, including COM references
// exported to the Win32 bridge and scratch referenced by submitted lists.
class AllocationLifetime final : public IUnknown {
public:
    AllocationLifetime(std::shared_ptr<AllocationLedger> ledger, MemoryClass category, UINT64 bytes,
                       std::shared_ptr<void> storage)
        : ledger(std::move(ledger)), storage(std::move(storage)), category(category), bytes(bytes) {
        this->ledger->created(category, bytes);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --refs;
        if (!remaining) delete this;
        return remaining;
    }

private:
    ~AllocationLifetime() { ledger->released(category, bytes); }
    std::atomic<ULONG> refs{1};
    std::shared_ptr<AllocationLedger> ledger;
    std::shared_ptr<void> storage;
    MemoryClass category;
    UINT64 bytes;
};

MemoryClass memory_class(ResourceKind kind) {
    switch (kind) {
    case ResourceKind::Upload: return MemoryClass::Upload;
    case ResourceKind::Readback: return MemoryClass::Readback;
    case ResourceKind::Bgra8Texture:
    case ResourceKind::Rgba8Texture:
    case ResourceKind::Rgba8StorageTexture:
    case ResourceKind::Depth32Texture:
    case ResourceKind::Bc1Texture: return MemoryClass::Texture;
    case ResourceKind::CopyScratch: return MemoryClass::CopyScratch;
    default: return MemoryClass::Device;
    }
}

constexpr GUID allocation_lifetime_key{0xa55b7fce, 0x1971, 0x468e, {0xac, 0xd1, 0x3e, 0x78, 0x9e, 0xe5, 0xb9, 0xf0}};

HRESULT track(Device* device, ID3D12Object* object, MemoryClass category, UINT64 bytes, std::shared_ptr<void> storage = {});

constexpr UINT64 scratch_cache_capacity(UINT64 headroom, UINT64 sampled_bytes, UINT64 current_bytes) {
    const auto growth = current_bytes > sampled_bytes ? current_bytes - sampled_bytes : 0;
    constexpr UINT64 ceiling = 8 * 1024 * 1024;
    return growth < headroom ? std::min(ceiling, (headroom - growth) / 4) : 0;
}

static_assert(scratch_cache_capacity(8 * 65536, 65536, 5 * 65536) == 65536);
static_assert(scratch_cache_capacity(65536, 65536, 2 * 65536) == 0);
static_assert(scratch_cache_capacity(65536, 65536, 0) == 16384);

class ScratchPool {
    struct Entry { ComPtr<ID3D12Resource> resource; UINT64 bytes = 0; };
    struct IdleHeap { ComPtr<ID3D12Heap> heap; UINT64 bytes = 0; HeapKind kind{}; };
    static constexpr size_t scratch_entries = 8, heap_entries = 4;
    struct Trimmed {
        std::array<ComPtr<IUnknown>, scratch_entries + heap_entries> objects{};
        size_t count = 0;
        void retain(IUnknown* object) { objects[count++].Attach(object); }
    };
public:
    static constexpr UINT64 block = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    static constexpr UINT64 max_reused_size = 4 * 1024 * 1024;
    ScratchPool(IDXGIAdapter3* adapter, std::shared_ptr<AllocationLedger> ledger)
        : adapter(adapter), ledger(std::move(ledger)) {
        if (!adapter) return;
        budget_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (budget_event && FAILED(adapter->RegisterVideoMemoryBudgetChangeNotificationEvent(budget_event, &budget_cookie))) {
            CloseHandle(budget_event);
            budget_event = nullptr;
        }
    }
    ~ScratchPool() {
        if (budget_event) {
            adapter->UnregisterVideoMemoryBudgetChangeNotification(budget_cookie);
            CloseHandle(budget_event);
        }
    }

    void refresh_budget() {
        Trimmed trimmed;
        const UINT64 now = GetTickCount64();
        UINT64 generation = 0;
        {
            std::lock_guard guard(lock);
            const bool budget_changed = budget_event && WaitForSingleObject(budget_event, 0) == WAIT_OBJECT_0;
            if (!budget_changed && last_query && now - last_query < 250) {
                shrink(capacity(), trimmed);
                return;
            }
            last_query = now;
            generation = ++queries;
        }
        const auto sample_bytes = tracked_bytes();
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        UINT64 headroom = 0;
        if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) &&
            info.Budget > info.CurrentUsage) {
            headroom = info.Budget - info.CurrentUsage;
        }
        std::lock_guard guard(lock);
        if (generation != queries) return;
        sampled_headroom = headroom;
        sampled_bytes = sample_bytes;
        shrink(capacity(), trimmed);
    }

    ComPtr<ID3D12Resource> take(UINT64 bytes) {
        Trimmed trimmed;
        std::lock_guard guard(lock);
        shrink(capacity(), trimmed);
        for (auto& entry : idle) {
            if (!entry.resource || entry.bytes != bytes) continue;
            cached -= bytes;
            ++reuses;
            return std::move(entry.resource);
        }
        return {};
    }

    void put(ComPtr<ID3D12Resource> resource, UINT64 bytes) {
        refresh_budget();
        Trimmed trimmed;
        std::lock_guard guard(lock);
        const auto limit = capacity();
        shrink(limit, trimmed);
        if (bytes > max_reused_size || bytes > limit - cached - cached_heaps) return;
        for (auto& entry : idle) {
            if (entry.resource) continue;
            entry = {std::move(resource), bytes};
            cached += bytes;
            return;
        }
    }

    ComPtr<ID3D12Heap> take_placed_heap(UINT64 bytes, HeapKind kind) {
        Trimmed trimmed;
        std::lock_guard guard(lock);
        shrink(capacity(), trimmed);
        for (auto& entry : idle_heaps) {
            if (!entry.heap || entry.bytes != bytes || entry.kind != kind) continue;
            cached_heaps -= bytes;
            return std::move(entry.heap);
        }
        return {};
    }

    void put_placed_heap(ComPtr<ID3D12Heap> heap, UINT64 bytes, HeapKind kind) {
        refresh_budget();
        Trimmed trimmed;
        std::lock_guard guard(lock);
        const auto limit = capacity();
        shrink(limit, trimmed);
        if (bytes > max_reused_size || bytes > limit - cached - cached_heaps) return;
        for (auto& entry : idle_heaps) {
            if (entry.heap) continue;
            entry = {std::move(heap), bytes, kind};
            cached_heaps += bytes;
            return;
        }
    }

    void trim() {
        Trimmed trimmed;
        std::lock_guard guard(lock);
        shrink(0, trimmed);
    }

    void set_limit(UINT64 bytes) {
        Trimmed trimmed;
        std::lock_guard guard(lock);
        idle_limit = bytes;
        shrink(capacity(), trimmed);
    }

    void report(RevengeGraphicsMemorySnapshot& result) {
        std::lock_guard guard(lock);
        result.cached_scratch_bytes = cached;
        result.reused_scratch_resources = reuses;
        result.scratch_cache_limit = capacity();
        for (const auto& entry : idle) if (entry.resource) ++result.cached_scratch_resources;
    }

    UINT64 budgeted_backing_limit() {
        refresh_budget();
        std::lock_guard guard(lock);
        return scratch_cache_capacity(sampled_headroom, sampled_bytes, tracked_bytes());
    }

private:
    UINT64 tracked_bytes() const {
        return ledger->local_commit_bytes.load(std::memory_order_relaxed) +
            ledger->local_upload_bytes.load(std::memory_order_relaxed);
    }

    UINT64 capacity() const {
        // Charge new tracked allocations before the next DXGI sample.
        return std::min(idle_limit, scratch_cache_capacity(sampled_headroom, sampled_bytes, tracked_bytes()));
    }

    // Detach under the cache lock. The caller releases the native references afterwards.
    void shrink(UINT64 capacity, Trimmed& trimmed) {
        for (auto& entry : idle_heaps) {
            if (cached + cached_heaps <= capacity) break;
            if (entry.heap) {
                cached_heaps -= entry.bytes;
                trimmed.retain(entry.heap.Detach());
            }
        }
        for (auto& entry : idle) {
            if (cached + cached_heaps <= capacity) break;
            if (entry.resource) {
                cached -= entry.bytes;
                trimmed.retain(entry.resource.Detach());
            }
        }
    }
    std::mutex lock;
    ComPtr<IDXGIAdapter3> adapter;
    std::shared_ptr<AllocationLedger> ledger;
    std::array<Entry, scratch_entries> idle;
    std::array<IdleHeap, heap_entries> idle_heaps;
    HANDLE budget_event = nullptr;
    DWORD budget_cookie = 0;
    UINT64 cached = 0, cached_heaps = 0, sampled_headroom = 0, sampled_bytes = 0;
    UINT64 reuses = 0, last_query = 0, queries = 0;
    UINT64 idle_limit = UINT64_MAX;
};

// The command-list retention path owns the lease until reset, destruction or
// successful queue retirement. Only then can a different list acquire it.
class ScratchLease final : public IUnknown {
public:
    ScratchLease(std::shared_ptr<ScratchPool> pool, UINT64 bytes, ComPtr<ID3D12Resource> resource)
        : object(std::move(resource)), pool(std::move(pool)), bytes(bytes) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --refs;
        if (!remaining) delete this;
        return remaining;
    }
    ComPtr<ID3D12Resource> object;

private:
    ~ScratchLease() { pool->put(std::move(object), bytes); }
    std::shared_ptr<ScratchPool> pool;
    UINT64 bytes;
    std::atomic<ULONG> refs{1};
};
}

struct Fence {
    ComPtr<ID3D12Fence> object;
    ComPtr<ID3D12Device> device;
};

struct ResidencyBatch {
    ComPtr<ID3D12Fence> fence;
    UINT64 value;
    std::vector<ComPtr<ID3D12Pageable>> resources;
};

struct Device {
    ComPtr<ID3D12Device> object;
    std::shared_ptr<AllocationLedger> ledger;
    ComPtr<IDXGIAdapter3> adapter;
    HRESULT adapter_status;
    std::shared_ptr<ScratchPool> scratch;
    bool unrestricted_texture_copy;
    bool gpu_upload;
    bool rgba8_typed_store;
    bool enhanced_barriers;
    UINT mesh_tier;
    bool per_draw_shading_rate;
    bool inline_ray_query;
    bool min_mip_feedback;
    bool sparse_texture;
    development::DevelopmentCache pipeline_cache{L"pso-", 128, 1024 * 1024};
    std::mutex sparse_allocation_lock;
    std::atomic<UINT64> pipeline_hits{0}, pipeline_misses{0}, pipeline_writes{0}, pipeline_rejections{0};
    LONGLONG driver_build = 0;
    WIN32_FILE_ATTRIBUTE_DATA pipeline_runtime{};
    std::mutex residency_lock;
    std::vector<std::unique_ptr<ResidencyBatch>> residency;
};

void reap_residency(Device* device) {
    auto& work = device->residency;
    const auto completed = std::remove_if(work.begin(), work.end(), [](const auto& batch) {
        return batch->fence->GetCompletedValue() >= batch->value;
    });
    work.erase(completed, work.end());
}

namespace {
HRESULT track(Device* device, ID3D12Object* object, MemoryClass category, UINT64 bytes, std::shared_ptr<void> storage) {
    ComPtr<IUnknown> lifetime;
    lifetime.Attach(new (std::nothrow) AllocationLifetime(device->ledger, category, bytes, std::move(storage)));
    if (!lifetime) return E_OUTOFMEMORY;
    return object->SetPrivateDataInterface(allocation_lifetime_key, lifetime.Get());
}
}

struct DirectQueue {
    ComPtr<ID3D12CommandQueue> object;
    ComPtr<ID3D12Device> device;
};

struct RaySceneBacking {
    ComPtr<ID3D12Resource> bottom;
    UINT vertices, stride, instances;
    bool updatable;
};
struct SparseBacking {
    ComPtr<ID3D12Heap> heap;
    std::vector<D3D12_SUBRESOURCE_TILING> mips;
    UINT64 capacity_bytes = 0;
};
struct HeapBacking;
struct Resource {
    ComPtr<ID3D12Resource> object;
    bool placed = false;
    std::shared_ptr<RaySceneBacking> scene;
    std::shared_ptr<SparseBacking> sparse;
    std::shared_ptr<HeapBacking> placement_heap;
    UINT64 placement_offset = 0;
    const void* placement = nullptr;
};

struct HeapBacking {
    struct Range {
        UINT64 bytes;
        ResourceRequirement shape;
        size_t owners = 1;
        bool exported = false;
    };
    ComPtr<ID3D12Heap> object;
    UINT64 bytes;
    std::mutex lock;
    std::map<UINT64, Range> occupied;
};
struct PlacedHeap {
    std::shared_ptr<HeapBacking> backing;
    std::weak_ptr<ScratchPool> pool;
    HeapKind kind;
    std::atomic<bool> residency_managed{false};
};

namespace {
struct HeapSlot {
    HeapSlot(std::shared_ptr<HeapBacking> backing, UINT64 offset) : backing(std::move(backing)), offset(offset) {}
    ~HeapSlot() {
        if (!registered) return;
        std::lock_guard guard(backing->lock);
        const auto range = backing->occupied.find(offset);
        if (!--range->second.owners) backing->occupied.erase(range);
    }
    std::shared_ptr<HeapBacking> backing;
    UINT64 offset;
    bool registered = false;
};
}

HRESULT create_device(Device** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    ComPtr<ID3D12Device> device;
    HRESULT status = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
    if (FAILED(status)) return status;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter3> adapter;
    HRESULT adapter_status = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(adapter_status)) {
        adapter_status = factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS13 copy_options{};
    wchar_t force_scratch[2]{};
    const bool use_scratch = GetEnvironmentVariableW(L"REVENGE_TEXTURE_COPY_SCRATCH", force_scratch, 2) == 1 &&
        force_scratch[0] == L'1';
    const bool unrestricted_texture_copy = !use_scratch && SUCCEEDED(device->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS13, &copy_options, sizeof(copy_options))) &&
        copy_options.UnrestrictedBufferTextureCopyPitchSupported;
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 barrier_options{};
    wchar_t legacy[2]{};
    const bool force_legacy = GetEnvironmentVariableW(L"REVENGE_LEGACY_BARRIERS", legacy, 2) == 1 && legacy[0] == L'1';
    const bool enhanced_barriers = !force_legacy && SUCCEEDED(device->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS12, &barrier_options, sizeof(barrier_options))) && barrier_options.EnhancedBarriersSupported;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 mesh_options{};
    D3D12_FEATURE_DATA_SHADER_MODEL shader_model{D3D_SHADER_MODEL_6_5};
    ComPtr<ID3D12Device2> mesh_device;
    const bool sm65 = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model))) &&
        shader_model.HighestShaderModel >= D3D_SHADER_MODEL_6_5;
    const bool options7 = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &mesh_options, sizeof mesh_options));
    const UINT mesh_tier = options7 && sm65 && SUCCEEDED(device.As(&mesh_device))
        ? static_cast<UINT>(mesh_options.MeshShaderTier) : 0;
    ComPtr<ID3D12Device8> feedback_device;
    const bool min_mip_feedback = options7 && sm65 && SUCCEEDED(device.As(&feedback_device)) &&
        mesh_options.SamplerFeedbackTier >= D3D12_SAMPLER_FEEDBACK_TIER_0_9;
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    const bool sparse_texture = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options)) &&
        options.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2;
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 shading_options{};
    const bool per_draw_shading_rate = SUCCEEDED(device->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS6, &shading_options, sizeof shading_options)) &&
        shading_options.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_1;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 ray_options{};
    D3D12_FEATURE_DATA_SHADER_MODEL ray_model{D3D_SHADER_MODEL_6_5};
    ComPtr<ID3D12Device5> ray_device;
    const bool inline_ray_query = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &ray_options, sizeof ray_options)) &&
        ray_options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &ray_model, sizeof ray_model)) &&
        ray_model.HighestShaderModel >= D3D_SHADER_MODEL_6_5 && SUCCEEDED(device.As(&ray_device));
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 upload_options{};
    const bool gpu_upload = SUCCEEDED(device->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS16, &upload_options, sizeof(upload_options))) &&
        upload_options.GPUUploadHeapSupported;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT rgba8{DXGI_FORMAT_R8G8B8A8_UNORM};
    const bool rgba8_typed_store = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &rgba8, sizeof(rgba8))) &&
        (rgba8.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
        (rgba8.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    try {
        auto ledger = std::make_shared<AllocationLedger>();
        auto scratch = std::make_shared<ScratchPool>(adapter.Get(), ledger);
        auto* result = new Device{std::move(device), std::move(ledger), std::move(adapter), adapter_status,
            std::move(scratch), unrestricted_texture_copy, gpu_upload, rgba8_typed_store, enhanced_barriers, mesh_tier,
            per_draw_shading_rate, inline_ray_query, min_mip_feedback, sparse_texture};
        LARGE_INTEGER build{};
        if (result->adapter && SUCCEEDED(result->adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &build))) {
            result->driver_build = build.QuadPart;
        }
        if (result->pipeline_cache.enabled() &&
            !development::module_file_identity(GetModuleHandleW(L"d3d12core.dll"), result->pipeline_runtime)) {
            development::module_file_identity(GetModuleHandleW(L"d3d12.dll"), result->pipeline_runtime);
        }
        *out = result;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

void destroy_device(Device* device) {
    if (!device) return;
    reap_residency(device);
    if (!device->residency.empty()) {
        const auto deadline = GetTickCount64() + 5000;
        for (auto& batch : device->residency) {
            if (batch->fence->GetCompletedValue() >= batch->value || FAILED(device->object->GetDeviceRemovedReason())) continue;
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            const auto now = GetTickCount64();
            const auto remaining = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
            const bool finished = event && SUCCEEDED(batch->fence->SetEventOnCompletion(batch->value, event)) &&
                WaitForSingleObject(event, remaining) == WAIT_OBJECT_0;
            if (event) CloseHandle(event);
            // Keep live native allocations if the device cannot establish completion at teardown.
            if (!finished && SUCCEEDED(device->object->GetDeviceRemovedReason())) (void)batch.release();
        }
    }
    delete device;
}
HRESULT device_interface(Device* device, REFIID iid, void** out) { return device->object->QueryInterface(iid, out); }
UINT node_count(Device* device) { return device->object->GetNodeCount(); }
HRESULT removed_reason(Device* device) { return device->object->GetDeviceRemovedReason(); }

void memory_snapshot(Device* device, RevengeGraphicsMemorySnapshot& result) {
    {
        std::lock_guard lock(device->residency_lock);
        reap_residency(device);
    }
    device->scratch->refresh_budget();
    {
        std::lock_guard guard(device->ledger->lock);
        result = device->ledger->totals;
    }
    device->scratch->report(result);
    PROCESS_MEMORY_COUNTERS_EX process{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process), sizeof(process))) {
        result.working_set_bytes = process.WorkingSetSize;
        result.private_commit_bytes = process.PrivateUsage;
    } else {
        result.process_status = HRESULT_FROM_WIN32(GetLastError());
    }
    const auto read_segment = [device](DXGI_MEMORY_SEGMENT_GROUP group) {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        const HRESULT status = device->adapter ? device->adapter->QueryVideoMemoryInfo(0, group, &info) : device->adapter_status;
        return RevengeGraphicsMemorySegment{status, info.CurrentUsage, info.Budget};
    };
    result.local = read_segment(DXGI_MEMORY_SEGMENT_GROUP_LOCAL);
    result.nonlocal = read_segment(DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL);
}
void trim_memory(Device* device) { device->scratch->trim(); }
void set_idle_memory_limit(Device* device, UINT64 bytes) { device->scratch->set_limit(bytes); }

HRESULT create_fence(Device* device, UINT64 initial_value, Fence** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!device) return E_INVALIDARG;
    ComPtr<ID3D12Fence> fence;
    HRESULT status = device->object->CreateFence(initial_value, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(status)) return status;
    *out = new (std::nothrow) Fence{std::move(fence), device->object};
    return *out ? S_OK : E_OUTOFMEMORY;
}

void destroy_fence(Fence* fence) { delete fence; }
UINT64 completed_value(Fence* fence) { return fence->object->GetCompletedValue(); }
HRESULT signal(Fence* fence, UINT64 value) { return fence->object->Signal(value); }
HRESULT event_on_completion(Fence* fence, UINT64 value, HANDLE event) {
    return fence->object->SetEventOnCompletion(value, event);
}
HRESULT get_private_data(Fence* fence, REFGUID key, UINT* size, void* data) {
    return fence->object->GetPrivateData(key, size, data);
}
HRESULT set_private_data(Fence* fence, REFGUID key, UINT size, const void* data) {
    return fence->object->SetPrivateData(key, size, data);
}
HRESULT set_private_interface(Fence* fence, REFGUID key, const IUnknown* data) {
    return fence->object->SetPrivateDataInterface(key, data);
}
HRESULT set_name(Fence* fence, LPCWSTR name) { return fence->object->SetName(name); }

HRESULT create_direct_queue(Device* device, DirectQueue** out) {
    return create_queue(device, D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, 0, out);
}

HRESULT create_queue(Device* device, INT type, INT priority, UINT node, DirectQueue** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!device) return E_INVALIDARG;
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = static_cast<D3D12_COMMAND_LIST_TYPE>(type);
    desc.Priority = priority;
    desc.NodeMask = node;
    ComPtr<ID3D12CommandQueue> queue;
    HRESULT status = device->object->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue));
    if (FAILED(status)) return status;
    *out = new (std::nothrow) DirectQueue{std::move(queue), device->object};
    return *out ? S_OK : E_OUTOFMEMORY;
}

void destroy_queue(DirectQueue* queue) { delete queue; }
HRESULT queue_interface(DirectQueue* queue, REFIID iid, void** out) { return queue->object->QueryInterface(iid, out); }
HRESULT timestamp_frequency(DirectQueue* queue, UINT64* frequency) { return queue->object->GetTimestampFrequency(frequency); }
HRESULT clock_calibration(DirectQueue* queue, UINT64* gpu, UINT64* cpu) { return queue->object->GetClockCalibration(gpu, cpu); }
HRESULT wait(DirectQueue* queue, Fence* fence, UINT64 value) {
    if (!queue || !fence || queue->device.Get() != fence->device.Get()) return E_INVALIDARG;
    return queue->object->Wait(fence->object.Get(), value);
}
HRESULT signal(DirectQueue* queue, Fence* fence, UINT64 value) {
    if (!queue || !fence || queue->device.Get() != fence->device.Get()) return E_INVALIDARG;
    return queue->object->Signal(fence->object.Get(), value);
}

namespace {
D3D12_RESOURCE_STATES native_state(ResourceState state) {
    switch (state) {
    case ResourceState::CopySource: return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case ResourceState::CopyDest: return D3D12_RESOURCE_STATE_COPY_DEST;
    case ResourceState::RenderTarget: return D3D12_RESOURCE_STATE_RENDER_TARGET;
    case ResourceState::DepthWrite: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
    case ResourceState::GenericRead: return D3D12_RESOURCE_STATE_GENERIC_READ;
    case ResourceState::UnorderedAccess: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    case ResourceState::ComputeRead: return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case ResourceState::PixelRead: return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    case ResourceState::ShaderRead: return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case ResourceState::IndirectArgument: return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    case ResourceState::IndirectVertex:
        return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    case ResourceState::IndirectVertexAndComputeRead:
        return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case ResourceState::Common: default: return D3D12_RESOURCE_STATE_COMMON;
    }
}

DXGI_FORMAT texture_format(ResourceKind kind) {
    switch (kind) {
    case ResourceKind::Bgra8Texture: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case ResourceKind::Rgba8Texture:
    case ResourceKind::Rgba8StorageTexture: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case ResourceKind::Bc1Texture: return DXGI_FORMAT_BC1_UNORM;
    case ResourceKind::Depth32Texture: return DXGI_FORMAT_D32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

D3D12_RESOURCE_DESC resource_desc(ResourceKind kind, UINT64 width, UINT height, bool render_target) {
    const auto format = texture_format(kind);
    const bool texture = format != DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = texture ? D3D12_RESOURCE_DIMENSION_TEXTURE2D : D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = texture ? D3D12_TEXTURE_LAYOUT_UNKNOWN : D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = render_target ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
    if (kind == ResourceKind::UnorderedBuffer || kind == ResourceKind::Rgba8StorageTexture) {
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }
    if (kind == ResourceKind::Depth32Texture) {
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    }
    return desc;
}

D3D12_RESOURCE_DESC resource_desc(const ResourceRequirement& shape) {
    auto desc = resource_desc(shape.kind, shape.width, shape.height, shape.render_target);
    desc.MipLevels = shape.mips;
    desc.DepthOrArraySize = shape.slices;
    return desc;
}

D3D12_CLEAR_VALUE resource_clear(DXGI_FORMAT format, const FLOAT* color, const FLOAT* depth) {
    D3D12_CLEAR_VALUE clear{};
    if (color) {
        clear.Format = format;
        std::copy_n(color, 4, clear.Color);
    } else if (depth) {
        clear.Format = format;
        clear.DepthStencil.Depth = *depth;
    }
    return clear;
}

std::shared_ptr<LocalUploadReservation> reserve_local_upload(Device* device, UINT64 bytes) {
    constexpr UINT64 max_buffer = 1024 * 1024;
    constexpr UINT64 max_device = 4 * max_buffer;
    if (!device->gpu_upload || !device->adapter || bytes > max_buffer) return {};
    DXGI_QUERY_VIDEO_MEMORY_INFO budget{};
    if (FAILED(device->adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &budget)) ||
        budget.Budget <= budget.CurrentUsage) return {};
    const UINT64 limit = std::min(max_device, (budget.Budget - budget.CurrentUsage) / 8);
    auto& live = device->ledger->local_upload_bytes;
    auto current = live.load(std::memory_order_relaxed);
    if (current > limit || bytes > limit - current) return {};
    try {
        auto reservation = std::make_shared<LocalUploadReservation>();
        reservation->ledger = device->ledger;
        while (current <= limit && bytes <= limit - current) {
            if (live.compare_exchange_weak(current, current + bytes, std::memory_order_relaxed)) {
                reservation->bytes = bytes;
                return reservation;
            }
        }
    } catch (const std::bad_alloc&) {
        // The optional policy must not prevent ordinary system upload.
    }
    return {};
}
}

HRESULT create_resource(Device* device, ResourceKind kind, UINT64 width, UINT height, ResourceState state,
                        bool render_target, Resource** out, const FLOAT* optimized_color, BOOL* local_upload,
                        UINT16 mip_levels, UINT16 array_size, const FLOAT* optimized_depth) {
    *out = nullptr;
    if (local_upload) *local_upload = FALSE;
    if (kind == ResourceKind::Rgba8StorageTexture && !device->rgba8_typed_store) return DXGI_ERROR_UNSUPPORTED;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = kind == ResourceKind::Upload ? D3D12_HEAP_TYPE_UPLOAD :
        kind == ResourceKind::Readback ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    auto desc = resource_desc(kind, width, height, render_target);
    desc.MipLevels = mip_levels;
    desc.DepthOrArraySize = array_size;
    const UINT64 bytes = device->object->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    if (!bytes || bytes == UINT64_MAX) return E_INVALIDARG;
    auto reservation = local_upload && kind == ResourceKind::Upload ? reserve_local_upload(device, bytes) : nullptr;
    if (reservation) heap.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
    const auto clear = resource_clear(desc.Format, optimized_color, optimized_depth);
    ComPtr<ID3D12Resource> resource;
    const auto create = [&] {
        return device->object->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            native_state(state), clear.Format == DXGI_FORMAT_UNKNOWN ? nullptr : &clear,
            IID_PPV_ARGS(resource.ReleaseAndGetAddressOf()));
    };
    HRESULT status = create();
    if (status == E_OUTOFMEMORY) {
        device->scratch->trim();
        if (reservation) heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        reservation.reset();
        status = create();
    }
    if (FAILED(status)) return status;
    const bool is_local = bool(reservation);
    status = track(device, resource.Get(), memory_class(kind), bytes, std::move(reservation));
    if (FAILED(status)) return status;
    *out = new (std::nothrow) Resource{std::move(resource)};
    if (!*out) return E_OUTOFMEMORY;
    if (local_upload) *local_upload = is_local;
    return S_OK;
}

HRESULT create_placed_heap(Device* device, UINT64 bytes, HeapKind kind, PlacedHeap** out, BOOL* reused) {
    *out = nullptr;
    if (reused) *reused = FALSE;
    const bool pooled = reused && kind != HeapKind::Targets;
    D3D12_HEAP_DESC desc{};
    desc.SizeInBytes = bytes;
    desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    desc.Properties.CreationNodeMask = desc.Properties.VisibleNodeMask = 1;
    switch (kind) {
    case HeapKind::Buffers: desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS; break;
    case HeapKind::Textures: desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES; break;
    case HeapKind::Targets: desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES; break;
    }
    try {
        auto backing = std::make_shared<HeapBacking>();
        backing->bytes = bytes;
        if (pooled) {
            device->scratch->refresh_budget();
            backing->object = device->scratch->take_placed_heap(bytes, kind);
        }
        const bool cache_hit = bool(backing->object);
        if (!cache_hit) {
            HRESULT status = device->object->CreateHeap(&desc, IID_PPV_ARGS(&backing->object));
            if (status == E_OUTOFMEMORY) {
                device->scratch->trim();
                status = device->object->CreateHeap(&desc, IID_PPV_ARGS(backing->object.ReleaseAndGetAddressOf()));
            }
            if (SUCCEEDED(status)) status = track(device, backing->object.Get(), MemoryClass::PlacedHeap, bytes);
            if (FAILED(status)) return status;
        }
        auto* heap = new PlacedHeap{std::move(backing), {}, kind};
        if (pooled) heap->pool = device->scratch;
        if (reused) *reused = cache_hit;
        *out = heap;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
AllocationSize resource_requirements(Device* device, UINT count, const ResourceRequirement* resources) {
    try {
        std::vector<D3D12_RESOURCE_DESC> descriptions;
        descriptions.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            if (resources[i].kind == ResourceKind::Rgba8StorageTexture && !device->rgba8_typed_store) {
                return {UINT64_MAX, 0};
            }
            descriptions.push_back(resource_desc(resources[i]));
        }
        const auto allocation = device->object->GetResourceAllocationInfo(0, count, descriptions.data());
        return {allocation.SizeInBytes, allocation.Alignment};
    } catch (const std::bad_alloc&) { return {UINT64_MAX, 0}; }
}
void destroy_placed_heap(PlacedHeap* heap) {
    std::unique_ptr<PlacedHeap> owner(heap);
    auto pool = heap->pool.lock();
    if (!pool || heap->residency_managed.load(std::memory_order_relaxed)) return;
    auto& backing = *heap->backing;
    ComPtr<ID3D12Heap> idle;
    {
        std::lock_guard guard(backing.lock);
        if (backing.occupied.empty()) idle = std::move(backing.object);
    }
    if (idle) pool->put_placed_heap(std::move(idle), backing.bytes, heap->kind);
}

HRESULT create_placed_resource(Device* device, PlacedHeap* heap, UINT64 offset, const ResourceRequirement& shape,
                              const FLOAT* clear_color, const FLOAT* clear_depth, Resource** out) {
    *out = nullptr;
    if (shape.kind == ResourceKind::Rgba8StorageTexture && !device->rgba8_typed_store) return DXGI_ERROR_UNSUPPORTED;
    const auto desc = resource_desc(shape);
    const auto allocation = device->object->GetResourceAllocationInfo(0, 1, &desc);
    const auto& backing = heap->backing;
    if (!allocation.Alignment || !allocation.SizeInBytes || offset % allocation.Alignment || offset >= backing->bytes ||
        allocation.SizeInBytes > backing->bytes - offset) return E_INVALIDARG;
    try {
        auto slot = std::make_shared<HeapSlot>(backing, offset);
        const bool single_target = (shape.render_target || shape.kind == ResourceKind::Depth32Texture) &&
            shape.mips == 1 && shape.slices == 1;
        const bool allow_aliases = (heap->kind != HeapKind::Targets || single_target) && heap->pool.expired();
        const void* placement = nullptr;
        {
            std::lock_guard guard(backing->lock);
            const auto next = backing->occupied.lower_bound(offset);
            if (next != backing->occupied.end() && next->first == offset) {
                auto& range = next->second;
                const auto& previous = range.shape;
                if (!allow_aliases || range.exported || range.bytes != allocation.SizeInBytes ||
                    previous.width != shape.width ||
                    (heap->kind != HeapKind::Buffers &&
                     (previous.kind != shape.kind || previous.height != shape.height ||
                      previous.mips != shape.mips || previous.slices != shape.slices ||
                      previous.render_target != shape.render_target))) return E_INVALIDARG;
                ++range.owners;
                placement = &range;
            } else {
                if ((next != backing->occupied.end() && allocation.SizeInBytes > next->first - offset) ||
                    (next != backing->occupied.begin() && std::prev(next)->second.bytes > offset - std::prev(next)->first)) {
                    return E_INVALIDARG;
                }
                const auto inserted = backing->occupied.emplace_hint(next, offset,
                    HeapBacking::Range{allocation.SizeInBytes, shape});
                placement = &inserted->second;
            }
            slot->registered = true;
        }
        const auto clear = resource_clear(desc.Format, clear_color, clear_depth);
        ComPtr<ID3D12Resource> resource;
        HRESULT status = device->object->CreatePlacedResource(backing->object.Get(), offset, &desc,
            D3D12_RESOURCE_STATE_COMMON, clear.Format == DXGI_FORMAT_UNKNOWN ? nullptr : &clear, IID_PPV_ARGS(&resource));
        // The heap was charged for these bytes. Track the placed object and its
        // occupied range separately until the last native COM reference leaves.
        if (SUCCEEDED(status)) status = track(device, resource.Get(), memory_class(shape.kind), 0, std::move(slot));
        if (FAILED(status)) return status;
        auto* wrapped = new Resource{std::move(resource), true};
        if (allow_aliases) {
            wrapped->placement_heap = backing;
            wrapped->placement_offset = offset;
            wrapped->placement = placement;
        }
        *out = wrapped;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

void destroy_resource(Resource* resource) { delete resource; }
const void* resource_placement(Resource* resource) { return resource->placement; }
HRESULT native_resource(Resource* resource, IUnknown** out) {
    return resource->object->QueryInterface(IID_PPV_ARGS(out));
}
HRESULT export_native_resource(Resource* resource, IUnknown** out) {
    if (!resource->placement_heap) return native_resource(resource, out);
    auto& heap = *resource->placement_heap;
    std::lock_guard lock(heap.lock);
    auto& range = heap.occupied.find(resource->placement_offset)->second;
    if (range.owners != 1) return E_INVALIDARG;
    const HRESULT status = native_resource(resource, out);
    if (SUCCEEDED(status)) range.exported = true;
    return status;
}
HRESULT map_resource(Resource* resource, const SIZE_T* read, void** out) {
    const D3D12_RANGE range{read ? read[0] : 0, read ? read[1] : 0};
    return resource->object->Map(0, read ? &range : nullptr, out);
}
void unmap_resource(Resource* resource, const SIZE_T* written) {
    const D3D12_RANGE range{written ? written[0] : 0, written ? written[1] : 0};
    resource->object->Unmap(0, written ? &range : nullptr);
}
UINT64 resource_address(Resource* resource) { return resource->object->GetGPUVirtualAddress(); }

HRESULT gpu_virtual_address_limits(Device* device, UINT& resource_bits, UINT& process_bits) {
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT limits{};
    const HRESULT status = device->object->CheckFeatureSupport(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &limits, sizeof limits);
    resource_bits = limits.MaxGPUVirtualAddressBitsPerResource;
    process_bits = limits.MaxGPUVirtualAddressBitsPerProcess;
    return status;
}

void keep_residency_policy_private(UINT count, const ResidentAllocation* resources) {
    for (UINT i = 0; i < count; ++i) {
        if (auto* heap = resources[i].heap) heap->residency_managed.store(true, std::memory_order_relaxed);
    }
}

ID3D12Pageable* resident_pageable(const ResidentAllocation& allocation) {
    if (allocation.heap) return allocation.heap->backing->object.Get();
    if (allocation.descriptors) return static_cast<ID3D12DescriptorHeap*>(allocation.descriptors);
    if (allocation.resource && !allocation.resource->placed) return allocation.resource->object.Get();
    return nullptr;
}

HRESULT change_residency(Device* device, UINT count, const ResidentAllocation* resources, bool resident) {
    try {
        if (resident) device->scratch->refresh_budget();
        std::vector<ID3D12Pageable*> native;
        native.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            auto* object = resident_pageable(resources[i]);
            if (!object) return E_INVALIDARG;
            native.push_back(object);
        }
        keep_residency_policy_private(count, resources);
        const HRESULT status = resident ? device->object->MakeResident(count, native.data()) : device->object->Evict(count, native.data());
        if (SUCCEEDED(status) && !resident) {
            std::lock_guard guard(device->ledger->lock);
            device->ledger->totals.evicted_resources += count;
        }
        return status;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT set_residency_priority(Device* device, UINT count, const ResidentAllocation* resources) {
    ComPtr<ID3D12Device1> native_device;
    HRESULT status = device->object.As(&native_device);
    if (FAILED(status)) return status;
    try {
        std::vector<ID3D12Pageable*> native;
        std::vector<D3D12_RESIDENCY_PRIORITY> priorities;
        native.reserve(count);
        priorities.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            const auto& item = resources[i];
            auto* object = resident_pageable(item);
            if (!object) return E_INVALIDARG;
            native.push_back(object);
            priorities.push_back(static_cast<D3D12_RESIDENCY_PRIORITY>(item.priority));
        }
        // Keep the heap private even if the runtime fails after touching part of the batch.
        keep_residency_policy_private(count, resources);
        return native_device->SetResidencyPriority(count, native.data(), priorities.data());
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT enqueue_residency(Device* device, UINT flags, UINT count, const ResidentAllocation* resources,
                          Fence* fence, UINT64 value) {
    if (!fence || fence->device.Get() != device->object.Get() || !value || value == UINT64_MAX) return E_INVALIDARG;
    ComPtr<ID3D12Device3> native_device;
    HRESULT status = device->object.As(&native_device);
    if (FAILED(status)) return status;
    std::lock_guard lock(device->residency_lock);
    reap_residency(device);
    const auto completed = fence->object->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (value <= completed || std::any_of(device->residency.begin(), device->residency.end(), [&](const auto& batch) {
        return batch->fence.Get() == fence->object.Get() && batch->value >= value;
    })) return E_INVALIDARG;

    try {
        auto batch = std::make_unique<ResidencyBatch>();
        batch->fence = fence->object;
        batch->value = value;
        batch->resources.reserve(count);
        std::vector<ID3D12Pageable*> native;
        native.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            auto* object = resident_pageable(resources[i]);
            if (!object) return E_INVALIDARG;
            native.push_back(object);
            batch->resources.emplace_back(object);
        }
        device->scratch->refresh_budget();
        device->residency.push_back(std::move(batch));
        keep_residency_policy_private(count, resources);
        status = native_device->EnqueueMakeResident(static_cast<D3D12_RESIDENCY_FLAGS>(flags), count, native.data(),
                                                   fence->object.Get(), value);
        if (FAILED(status)) device->residency.pop_back();
        return status;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT create_allocator(Device* device, INT type, IUnknown** out) {
    ComPtr<ID3D12CommandAllocator> allocator;
    HRESULT status = device->object->CreateCommandAllocator(static_cast<D3D12_COMMAND_LIST_TYPE>(type), IID_PPV_ARGS(&allocator));
    if (SUCCEEDED(status)) *out = allocator.Detach();
    return status;
}

HRESULT create_commands(Device* device, INT type, IUnknown* source, IUnknown** out) {
    ComPtr<ID3D12CommandAllocator> allocator;
    HRESULT status = source->QueryInterface(IID_PPV_ARGS(&allocator));
    if (FAILED(status)) return status;
    ComPtr<ID3D12GraphicsCommandList> list;
    status = device->object->CreateCommandList(0, static_cast<D3D12_COMMAND_LIST_TYPE>(type), allocator.Get(),
        nullptr, IID_PPV_ARGS(&list));
    if (SUCCEEDED(status)) *out = list.Detach();
    return status;
}

HRESULT reset_allocator(IUnknown* value) {
    ComPtr<ID3D12CommandAllocator> allocator;
    const HRESULT status = value->QueryInterface(IID_PPV_ARGS(&allocator));
    return FAILED(status) ? status : allocator->Reset();
}

HRESULT close_commands(IUnknown* value) {
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = value->QueryInterface(IID_PPV_ARGS(&list));
    return FAILED(status) ? status : list->Close();
}

HRESULT reset_commands(IUnknown* value, IUnknown* source) {
    ComPtr<ID3D12GraphicsCommandList> list;
    HRESULT status = value->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    ComPtr<ID3D12CommandAllocator> allocator;
    status = source->QueryInterface(IID_PPV_ARGS(&allocator));
    return FAILED(status) ? status : list->Reset(allocator.Get(), nullptr);
}

HRESULT transition(IUnknown* value, Resource* resource, ResourceState before, ResourceState after, UINT subresource) {
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = value->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource->object.Get(), subresource,
        native_state(before), native_state(after)};
    list->ResourceBarrier(1, &barrier);
    return S_OK;
}

bool enhanced_barriers_supported(Device* device) { return device->enhanced_barriers; }
bool inline_ray_query_supported(Device* device) { return device->inline_ray_query; }
UINT mesh_shader_tier(Device* device) { return device->mesh_tier; }
bool per_draw_shading_rate_supported(Device* device) { return device->per_draw_shading_rate; }

HRESULT set_shading_rate(IUnknown* commands, UINT rate) {
    ComPtr<ID3D12GraphicsCommandList5> list;
    const HRESULT status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (SUCCEEDED(status)) list->RSSetShadingRate(static_cast<D3D12_SHADING_RATE>(rate), nullptr);
    return status;
}

HRESULT event_on_multiple_fences(Device* device, Fence* const* fences, const UINT64* values, UINT count, UINT flags, HANDLE event) {
    if (flags != D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL && flags != D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY) return E_INVALIDARG;
    ComPtr<ID3D12Device1> native_device;
    HRESULT status = device->object.As(&native_device);
    if (FAILED(status)) return status;
    ID3D12Fence* inline_fences[8]{};
    std::vector<ID3D12Fence*> overflow;
    auto** native = inline_fences;
    if (count > ARRAYSIZE(inline_fences)) {
        try { overflow.resize(count); }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        native = overflow.data();
    }
    for (UINT i = 0; i < count; ++i) {
        if (fences[i]->device.Get() != device->object.Get()) return E_INVALIDARG;
        native[i] = fences[i]->object.Get();
    }
    return native_device->SetEventOnMultipleFenceCompletion(native, values, count,
        static_cast<D3D12_MULTIPLE_FENCE_WAIT_FLAGS>(flags), event);
}

template<class Native, class Translate, class SetGroup>
HRESULT record_native_barriers(IUnknown* native_list7, const EnhancedBarrier* items, UINT count,
                               D3D12_BARRIER_TYPE kind, Translate translate, SetGroup set_group) {
    std::array<Native, 8> inline_items{};
    std::vector<Native> overflow;
    auto* native = inline_items.data();
    if (count > inline_items.size()) {
        try { overflow.resize(count); }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        native = overflow.data();
    }
    for (UINT i = 0; i < count; ++i) {
        const auto& scopes = items[i].scopes;
        native[i] = translate(items[i], static_cast<D3D12_BARRIER_SYNC>(scopes.sync_before),
            static_cast<D3D12_BARRIER_SYNC>(scopes.sync_after), static_cast<D3D12_BARRIER_ACCESS>(scopes.access_before),
            static_cast<D3D12_BARRIER_ACCESS>(scopes.access_after));
    }
    D3D12_BARRIER_GROUP group{};
    group.Type = kind;
    group.NumBarriers = count;
    set_group(group, native);
    static_cast<ID3D12GraphicsCommandList7*>(native_list7)->Barrier(1, &group);
    return S_OK;
}

HRESULT enhanced_barriers(IUnknown* native_list7, BarrierKind kind, const EnhancedBarrier* items, UINT count) {
    switch (kind) {
    case BarrierKind::Texture: {
        constexpr D3D12_BARRIER_LAYOUT layouts[]{D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_SOURCE,
            D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE,
            D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE};
        return record_native_barriers<D3D12_TEXTURE_BARRIER>(native_list7, items, count, D3D12_BARRIER_TYPE_TEXTURE,
            [&](const EnhancedBarrier& item, auto sb, auto sa, auto ab, auto aa) {
                const auto& texture = item.texture;
                return D3D12_TEXTURE_BARRIER{sb, sa, ab, aa, layouts[static_cast<unsigned>(texture.before)],
                    layouts[static_cast<unsigned>(texture.after)], item.resource->object.Get(),
                    {texture.mip_or_index, texture.mips, texture.first_slice, texture.slices, texture.first_plane, texture.planes},
                    D3D12_TEXTURE_BARRIER_FLAG_NONE};
            }, [](auto& group, const auto* entries) { group.pTextureBarriers = entries; });
    }
    case BarrierKind::Buffer:
        return record_native_barriers<D3D12_BUFFER_BARRIER>(native_list7, items, count, D3D12_BARRIER_TYPE_BUFFER,
            [](const EnhancedBarrier& item, auto sb, auto sa, auto ab, auto aa) {
                return D3D12_BUFFER_BARRIER{sb, sa, ab, aa, item.resource->object.Get(), 0, UINT64_MAX};
            }, [](auto& group, const auto* entries) { group.pBufferBarriers = entries; });
    case BarrierKind::Global:
        return record_native_barriers<D3D12_GLOBAL_BARRIER>(native_list7, items, count, D3D12_BARRIER_TYPE_GLOBAL,
            [](const EnhancedBarrier&, auto sb, auto sa, auto ab, auto aa) {
                return D3D12_GLOBAL_BARRIER{sb, sa, ab, aa};
            }, [](auto& group, const auto* entries) { group.pGlobalBarriers = entries; });
    }
    return E_INVALIDARG;
}

HRESULT get_enhanced_list(IUnknown* list, IUnknown** out) {
    ID3D12GraphicsCommandList7* native = nullptr;
    const HRESULT status = list->QueryInterface(IID_PPV_ARGS(&native));
    *out = native;
    return status;
}

HRESULT build_triangle_scene(Device* device, IUnknown* commands, Resource* previous, UINT64 vertices, UINT count, UINT stride,
    UINT64 indices, UINT index_count, UINT index_size, const RayInstance* transforms, UINT instance_count,
    bool updatable, IUnknown* reusable_scratch,
    Resource** scene, UINT64& scene_bytes, IUnknown** scratch_lifetime, IUnknown** instance_lifetime) {
    *scene = nullptr;
    *scratch_lifetime = *instance_lifetime = nullptr;
    scene_bytes = 0;
    if (!device->inline_ray_query) return E_NOTIMPL;
    const bool build_bottom = vertices != 0;
    if (previous && (!previous->scene || !previous->scene->updatable || previous->scene->instances != instance_count ||
        (build_bottom && (previous->scene->vertices != count || previous->scene->stride != stride)))) return E_INVALIDARG;
    if (!build_bottom && !previous) return E_INVALIDARG;
    ComPtr<ID3D12Device5> ray_device;
    HRESULT status = device->object.As(&ray_device);
    if (FAILED(status)) return status;
    ComPtr<ID3D12GraphicsCommandList4> list;
    status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;

    D3D12_RAYTRACING_GEOMETRY_DESC triangle{};
    triangle.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    triangle.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    triangle.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    triangle.Triangles.VertexCount = count;
    triangle.Triangles.VertexBuffer = {vertices, stride};
    if (indices) {
        triangle.Triangles.IndexBuffer = indices;
        triangle.Triangles.IndexCount = index_count;
        triangle.Triangles.IndexFormat = index_size == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    }
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bottom{}, top{};
    bottom.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    bottom.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    if (updatable) bottom.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    bottom.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    bottom.Inputs.NumDescs = 1;
    bottom.Inputs.pGeometryDescs = &triangle;
    top.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    top.Inputs.Flags = bottom.Inputs.Flags;
    top.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    top.Inputs.NumDescs = instance_count;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottom_sizes{}, top_sizes{};
    if (build_bottom) ray_device->GetRaytracingAccelerationStructurePrebuildInfo(&bottom.Inputs, &bottom_sizes);
    ray_device->GetRaytracingAccelerationStructurePrebuildInfo(&top.Inputs, &top_sizes);
    const UINT64 bottom_scratch = previous ? bottom_sizes.UpdateScratchDataSizeInBytes : bottom_sizes.ScratchDataSizeInBytes;
    const UINT64 top_scratch = previous ? top_sizes.UpdateScratchDataSizeInBytes : top_sizes.ScratchDataSizeInBytes;
    if ((build_bottom && (!bottom_sizes.ResultDataMaxSizeInBytes || !bottom_scratch)) ||
        !top_sizes.ResultDataMaxSizeInBytes || !top_scratch) return E_INVALIDARG;
    if (previous) {
        bottom.Inputs.Flags = top.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        bottom.SourceAccelerationStructureData = previous->scene->bottom->GetGPUVirtualAddress();
        top.SourceAccelerationStructureData = previous->object->GetGPUVirtualAddress();
    }

    const auto allocate = [&](UINT64 size, D3D12_HEAP_TYPE heap_type, D3D12_RESOURCE_STATES state,
                              std::shared_ptr<void> owner, ComPtr<ID3D12Resource>& target) {
        D3D12_RESOURCE_DESC shape{};
        shape.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        shape.Width = size;
        shape.Height = shape.DepthOrArraySize = shape.MipLevels = shape.SampleDesc.Count = 1;
        shape.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = heap_type;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        if (heap_type == D3D12_HEAP_TYPE_DEFAULT) shape.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const UINT64 bytes = device->object->GetResourceAllocationInfo(0, 1, &shape).SizeInBytes;
        if (bytes == UINT64_MAX) return E_INVALIDARG;
        HRESULT hr = device->object->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &shape, state,
            nullptr, IID_PPV_ARGS(target.GetAddressOf()));
        if (SUCCEEDED(hr)) hr = track(device, target.Get(),
            heap_type == D3D12_HEAP_TYPE_DEFAULT ? MemoryClass::Device : MemoryClass::Upload, bytes, std::move(owner));
        return hr;
    };
    try {
        auto backing = std::make_shared<RaySceneBacking>();
        auto result = std::make_unique<Resource>();
        ComPtr<ID3D12Resource> scratch, instances;
        constexpr auto acceleration = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
        if (build_bottom) {
            status = allocate(bottom_sizes.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, acceleration, {}, backing->bottom);
            if (FAILED(status)) return status;
        } else {
            backing->bottom = previous->scene->bottom;
        }
        backing->vertices = build_bottom ? count : previous->scene->vertices;
        backing->stride = build_bottom ? stride : previous->scene->stride;
        backing->instances = instance_count;
        backing->updatable = updatable;
        result->scene = backing;
        status = allocate(top_sizes.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, acceleration, backing, result->object);
        if (FAILED(status)) return status;
        const UINT64 scratch_bytes = std::max(bottom_scratch, top_scratch);
        if (reusable_scratch) {
            status = reusable_scratch->QueryInterface(IID_PPV_ARGS(&scratch));
            if (FAILED(status)) return status;
        }
        if (!scratch || scratch->GetDesc().Width < scratch_bytes) {
            scratch.Reset();
            status = allocate(scratch_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, {}, scratch);
            if (FAILED(status)) return status;
        }
        const size_t instance_bytes = sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * instance_count;
        status = allocate(instance_bytes, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, {}, instances);
        if (FAILED(status)) return status;

        const UINT64 blas = backing->bottom->GetGPUVirtualAddress();
        const D3D12_RANGE no_read{}, written{0, instance_bytes};
        void* mapped = nullptr;
        status = instances->Map(0, &no_read, &mapped);
        if (FAILED(status)) return status;
        auto* descriptors = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(mapped);
        for (UINT i = 0; i < instance_count; ++i) {
            D3D12_RAYTRACING_INSTANCE_DESC instance{};
            std::memcpy(instance.Transform, transforms[i].transform, sizeof instance.Transform);
            instance.InstanceID = transforms[i].id;
            instance.InstanceMask = transforms[i].mask;
            instance.AccelerationStructure = blas;
            descriptors[i] = instance;
        }
        instances->Unmap(0, &written);

        bottom.DestAccelerationStructureData = blas;
        top.DestAccelerationStructureData = result->object->GetGPUVirtualAddress();
        bottom.ScratchAccelerationStructureData = top.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
        top.Inputs.InstanceDescs = instances->GetGPUVirtualAddress();
        D3D12_RESOURCE_BARRIER order{};
        order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        D3D12_RESOURCE_BARRIER prepare{};
        prepare.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        prepare.Transition = {scratch.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        list->ResourceBarrier(1, &prepare);
        if (build_bottom) {
            // The second build reads the BLAS and reuses the first build's scratch.
            list->BuildRaytracingAccelerationStructure(&bottom, 0, nullptr);
            list->ResourceBarrier(1, &order);
        }
        list->BuildRaytracingAccelerationStructure(&top, 0, nullptr);
        order.UAV.pResource = result->object.Get();
        std::swap(prepare.Transition.StateBefore, prepare.Transition.StateAfter);
        const D3D12_RESOURCE_BARRIER finish[]{order, prepare};
        list->ResourceBarrier(static_cast<UINT>(std::size(finish)), finish);
        *scratch_lifetime = scratch.Detach();
        *instance_lifetime = instances.Detach();
        scene_bytes = top_sizes.ResultDataMaxSizeInBytes;
        *scene = result.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

void create_ray_scene_srv(Device* device, Resource* scene, SIZE_T descriptor) {
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.RaytracingAccelerationStructure.Location = scene->object->GetGPUVirtualAddress();
    device->object->CreateShaderResourceView(nullptr, &view, {descriptor});
}

bool min_mip_feedback_supported(Device* device) { return device->min_mip_feedback; }

HRESULT create_min_mip_feedback(Device* device, Resource* texture, UINT region, Resource** out) {
    ComPtr<ID3D12Device8> native;
    HRESULT status = device->object.As(&native);
    if (FAILED(status)) return status;
    const auto paired = texture->object->GetDesc();
    D3D12_RESOURCE_DESC1 desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = paired.Width;
    desc.Height = paired.Height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = paired.MipLevels;
    desc.Format = DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    desc.SamplerFeedbackMipRegion = {region, region, 1};
    const UINT64 bytes = native->GetResourceAllocationInfo2(0, 1, &desc, nullptr).SizeInBytes;
    if (bytes == UINT64_MAX) return E_INVALIDARG;
    std::unique_ptr<Resource> result(new (std::nothrow) Resource());
    if (!result) return E_OUTOFMEMORY;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    status = native->CreateCommittedResource2(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr, nullptr, IID_PPV_ARGS(&result->object));
    if (FAILED(status)) return status;
    try {
        auto backing = std::make_shared<ComPtr<ID3D12Resource>>(texture->object);
        status = track(device, result->object.Get(), MemoryClass::Texture, bytes, std::move(backing));
        if (SUCCEEDED(status)) *out = result.release();
        return status;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT create_feedback_uav(Device* device, Resource* texture, Resource* feedback, SIZE_T descriptor) {
    ComPtr<ID3D12Device8> native;
    const HRESULT status = device->object.As(&native);
    if (SUCCEEDED(status)) native->CreateSamplerFeedbackUnorderedAccessView(texture->object.Get(), feedback->object.Get(), {descriptor});
    return status;
}

HRESULT clear_feedback(Device* device, IUnknown* commands, Resource* texture, Resource* feedback, UINT64 descriptor,
    IUnknown** lifetime) {
    ComPtr<ID3D12GraphicsCommandList> list;
    HRESULT status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    ComPtr<ID3D12DescriptorHeap> cpu;
    const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
    status = device->object->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&cpu));
    if (SUCCEEDED(status)) status = track(device, cpu.Get(), MemoryClass::DescriptorHeap, 0);
    if (FAILED(status)) return status;
    const auto cpu_handle = cpu->GetCPUDescriptorHandleForHeapStart();
    status = create_feedback_uav(device, texture, feedback, cpu_handle.ptr);
    if (FAILED(status)) return status;
    constexpr UINT clear[4]{};
    list->ClearUnorderedAccessViewUint({descriptor}, cpu_handle, feedback->object.Get(), clear, 0, nullptr);
    D3D12_RESOURCE_BARRIER order{};
    order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    order.UAV.pResource = feedback->object.Get();
    list->ResourceBarrier(1, &order);
    *lifetime = cpu.Detach();
    return S_OK;
}

HRESULT decode_min_mip_feedback(IUnknown* commands, Resource* feedback, Resource* destination) {
    ComPtr<ID3D12GraphicsCommandList1> list;
    const HRESULT status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    D3D12_RESOURCE_BARRIER transitions[2]{};
    transitions[0].Transition = {feedback->object.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
    transitions[1].Transition = {destination->object.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RESOLVE_DEST};
    list->ResourceBarrier(2, transitions);
    list->ResolveSubresourceRegion(destination->object.Get(), 0, 0, 0, feedback->object.Get(), UINT_MAX, nullptr,
        DXGI_FORMAT_R8_UINT, D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);
    for (auto& barrier : transitions) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(2, transitions);
    return S_OK;
}

bool sparse_texture_supported(Device* device) { return device->sparse_texture && device->adapter; }

HRESULT create_sparse_texture(Device* device, ResourceKind format, UINT width, UINT height, UINT16 mips,
    UINT capacity, SparseLayout& layout, Resource** out) {
    if (!sparse_texture_supported(device)) return E_NOTIMPL;
    try {
        auto resource = std::make_unique<Resource>();
        auto backing = std::make_shared<SparseBacking>();
        auto desc = resource_desc(ResourceRequirement{format, width, height, mips, 1, false});
        desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        HRESULT status = device->object->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&resource->object));
        if (FAILED(status)) return status;

        UINT count = mips, tiles = 0;
        D3D12_PACKED_MIP_INFO packed{};
        D3D12_TILE_SHAPE shape{};
        backing->mips.resize(count);
        device->object->GetResourceTiling(resource->object.Get(), &tiles, &packed, &shape, &count, 0, backing->mips.data());
        if (!packed.NumStandardMips || packed.NumStandardMips > count || !shape.WidthInTexels || !shape.HeightInTexels)
            return E_NOTIMPL;
        backing->mips.resize(packed.NumStandardMips);
        if (packed.NumTilesForPackedMips > tiles || capacity > tiles) return E_INVALIDARG;

        backing->capacity_bytes = UINT64{capacity} * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        status = track(device, resource->object.Get(), MemoryClass::Texture, 0, backing);
        if (FAILED(status)) return status;
        resource->sparse = std::move(backing);
        layout = {shape.WidthInTexels, shape.HeightInTexels, packed.NumStandardMips, packed.NumTilesForPackedMips};
        *out = resource.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

bool valid_sparse_tile(Resource* texture, TileCoordinate tile) {
    if (tile.mip >= texture->sparse->mips.size()) return false;
    const auto& mip = texture->sparse->mips[tile.mip];
    return tile.x < mip.WidthInTiles && tile.y < mip.HeightInTiles;
}

HRESULT ensure_sparse_backing(Device* device, Resource* texture) {
    auto& backing = *texture->sparse;
    if (backing.heap) return S_OK;
    std::lock_guard lock(device->sparse_allocation_lock);
    if (backing.capacity_bytes > device->scratch->budgeted_backing_limit()) return E_OUTOFMEMORY;
    PlacedHeap* heap = nullptr;
    const HRESULT status = create_placed_heap(device, backing.capacity_bytes, HeapKind::Textures, &heap, nullptr);
    if (FAILED(status)) return status;
    backing.heap = heap->backing->object;
    destroy_placed_heap(heap);
    return S_OK;
}

IUnknown* detach_sparse_backing(Resource* texture) { return texture->sparse->heap.Detach(); }

void update_sparse_mapping(DirectQueue* queue, Resource* texture, TileCoordinate tile, UINT count, UINT slot, bool map) {
    const D3D12_TILED_RESOURCE_COORDINATE coordinate{tile.x, tile.y, 0, tile.mip};
    const D3D12_TILE_REGION_SIZE region{count};
    const auto flag = map ? D3D12_TILE_RANGE_FLAG_NONE : D3D12_TILE_RANGE_FLAG_NULL;
    queue->object->UpdateTileMappings(texture->object.Get(), 1, &coordinate, &region,
        map ? texture->sparse->heap.Get() : nullptr, 1, &flag, map ? &slot : nullptr, nullptr, D3D12_TILE_MAPPING_FLAG_NONE);
}

HRESULT copy_sparse_tile(IUnknown* commands, Resource* texture, TileCoordinate tile, Resource* buffer,
    UINT64 offset, bool upload) {
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    if (upload) {
        D3D12_RESOURCE_BARRIER alias{};
        alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        alias.Aliasing.pResourceAfter = texture->object.Get();
        list->ResourceBarrier(1, &alias);
    }
    const auto state = upload ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
    D3D12_RESOURCE_BARRIER transition{};
    transition.Transition = {texture->object.Get(), tile.mip, D3D12_RESOURCE_STATE_COMMON, state};
    list->ResourceBarrier(1, &transition);
    const D3D12_TILED_RESOURCE_COORDINATE coordinate{tile.x, tile.y, 0, tile.mip};
    const D3D12_TILE_REGION_SIZE region{1};
    const auto flags = upload ? D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE :
        D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER;
    list->CopyTiles(texture->object.Get(), &coordinate, &region, buffer->object.Get(), offset, flags);
    std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
    list->ResourceBarrier(1, &transition);
    return S_OK;
}

HRESULT activate_resource(IUnknown* value, Resource* resource, Resource* before) {
    if (!resource->placed && !resource->sparse) return E_INVALIDARG;
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = value->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceBefore = before ? before->object.Get() : nullptr;
    barrier.Aliasing.pResourceAfter = resource->object.Get();
    list->ResourceBarrier(1, &barrier);
    return S_OK;
}

HRESULT copy_buffer(IUnknown* value, Resource* dst, UINT64 dst_offset, Resource* src, UINT64 src_offset, UINT64 bytes) {
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = value->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    list->CopyBufferRegion(dst->object.Get(), dst_offset, src->object.Get(), src_offset, bytes);
    return S_OK;
}

HRESULT copy_resource(IUnknown* value, Resource* dst, Resource* src) {
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = value->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    list->CopyResource(dst->object.Get(), src->object.Get());
    return S_OK;
}

HRESULT copy_texture(Device* device, IUnknown* value, Resource* dst, const TextureFootprint* target,
                     UINT target_subresource, Resource* src, const TextureFootprint* source,
                     UINT source_subresource, IUnknown** scratch, const TextureRegion* region) {
    *scratch = nullptr;
    const auto* linear = target ? target : source;
    if (linear && linear->row_pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) return E_NOTIMPL;
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = value->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    const auto location = [](Resource* resource, const TextureFootprint* layout, UINT subresource) {
        D3D12_TEXTURE_COPY_LOCATION result{};
        result.pResource = resource->object.Get();
        result.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        if (layout) {
            result.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            const auto format = texture_format(layout->format);
            result.PlacedFootprint = {layout->offset, {format, layout->width, layout->height, 1, layout->row_pitch}};
        } else result.SubresourceIndex = subresource;
        return result;
    };
    if (!linear || device->unrestricted_texture_copy || linear->offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0) {
        const auto to = location(dst, target, target_subresource);
        const auto from = location(src, source, source_subresource);
        if (region) {
            const D3D12_BOX box{region->left, region->top, 0, region->right, region->bottom, 1};
            list->CopyTextureRegion(&to, region->x, region->y, 0, &from, &box);
        } else {
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        return S_OK;
    }
    // Isolate the host footprint at offset zero without remapping CPU memory.
    TextureFootprint aligned = *linear;
    aligned.offset = 0;
    UINT64 linear_start = linear->offset;
    if (region) {
        const UINT block = linear->format == ResourceKind::Bc1Texture ? 4 : 1;
        const UINT block_bytes = linear->row_bytes / (linear->width / block);
        const UINT x = source ? region->left : region->x;
        const UINT y = source ? region->top : region->y;
        linear_start += UINT64{y / block} * linear->row_pitch + (x / block) * block_bytes;
        aligned.width = region->right - region->left;
        aligned.height = region->bottom - region->top;
        aligned.rows = aligned.height / block;
        aligned.row_bytes = (aligned.width / block) * block_bytes;
        constexpr UINT mask = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1;
        aligned.row_pitch = (aligned.row_bytes + mask) & ~mask;
    }
    const UINT64 used_bytes = UINT64{aligned.rows - 1} * aligned.row_pitch + aligned.row_bytes;
    UINT64 size = ScratchPool::block;
    while (size < used_bytes && size < ScratchPool::max_reused_size) size *= 2;
    if (used_bytes > size) size = used_bytes;
    device->scratch->refresh_budget();
    Resource backing{device->scratch->take(size)};
    if (!backing.object) {
        Resource* fresh = nullptr;
        const HRESULT created = create_resource(device, ResourceKind::CopyScratch, size, 1, ResourceState::Common, false, &fresh);
        if (FAILED(created)) return created;
        backing.object = std::move(fresh->object);
        delete fresh;
    }
    ComPtr<ScratchLease> lease;
    lease.Attach(new (std::nothrow) ScratchLease(device->scratch, size, backing.object));
    if (!lease) return E_OUTOFMEMORY;
    auto* raw = backing.object.Get();
    const auto placed = location(&backing, &aligned, 0);
    D3D12_RESOURCE_BARRIER ready{};
    ready.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    ready.Transition = {raw, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_COPY_SOURCE};
    if (source) {
        if (region) {
            for (UINT row = 0; row < aligned.rows; ++row) {
                list->CopyBufferRegion(raw, UINT64{row} * aligned.row_pitch, src->object.Get(),
                    linear_start + UINT64{row} * linear->row_pitch, aligned.row_bytes);
            }
        } else {
            list->CopyBufferRegion(raw, 0, src->object.Get(), linear_start, used_bytes);
        }
        list->ResourceBarrier(1, &ready);
        const auto image = location(dst, nullptr, target_subresource);
        list->CopyTextureRegion(&image, region ? region->x : 0, region ? region->y : 0, 0, &placed, nullptr);
    } else {
        const auto image = location(src, nullptr, source_subresource);
        if (region) {
            const D3D12_BOX box{region->left, region->top, 0, region->right, region->bottom, 1};
            list->CopyTextureRegion(&placed, 0, 0, 0, &image, &box);
        } else {
            list->CopyTextureRegion(&placed, 0, 0, 0, &image, nullptr);
        }
        list->ResourceBarrier(1, &ready);
        // The footprint defines the row stride. Bytes between rows belong to the caller.
        for (UINT row = 0; row < aligned.rows; ++row) {
            list->CopyBufferRegion(dst->object.Get(), linear_start + UINT64{row} * linear->row_pitch, raw,
                UINT64{row} * aligned.row_pitch, aligned.row_bytes);
        }
    }
    *scratch = lease.Detach();
    return S_OK;
}

HRESULT create_root(Device* device, Shader data, RootLayout& layout, RootIdentity& identity, IUnknown** out) {
    ComPtr<ID3D12VersionedRootSignatureDeserializer> parser;
    HRESULT status = D3D12CreateVersionedRootSignatureDeserializer(data.data, data.bytes, IID_PPV_ARGS(&parser));
    if (FAILED(status)) return status;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* version = nullptr;
    status = parser->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &version);
    if (FAILED(status)) return status;
    const auto& desc = version->Desc_1_1;
    const auto root_cbv = [](const D3D12_ROOT_PARAMETER1& parameter, D3D12_SHADER_VISIBILITY visibility) {
        return parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && parameter.ShaderVisibility == visibility &&
            !parameter.Descriptor.ShaderRegister && !parameter.Descriptor.RegisterSpace;
    };
    if (!desc.NumParameters && !desc.NumStaticSamplers && desc.Flags == D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) {
        layout = RootLayout::VertexInput;
    } else if (!desc.NumParameters && !desc.NumStaticSamplers && desc.Flags == D3D12_ROOT_SIGNATURE_FLAG_NONE) {
        layout = RootLayout::Empty;
    } else if (desc.NumParameters == 1 && !desc.NumStaticSamplers &&
               desc.Flags == D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT &&
               root_cbv(desc.pParameters[0], D3D12_SHADER_VISIBILITY_VERTEX)) {
        layout = RootLayout::VertexInputCbv;
    } else if (desc.Flags == D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT &&
               desc.NumParameters == 2 && !desc.NumStaticSamplers) {
        const auto pixel_table = [](const D3D12_ROOT_PARAMETER1& parameter, D3D12_DESCRIPTOR_RANGE_TYPE type) {
            if (parameter.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
                parameter.ShaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL ||
                parameter.DescriptorTable.NumDescriptorRanges != 1) return false;
            const auto& range = parameter.DescriptorTable.pDescriptorRanges[0];
            return range.RangeType == type && range.NumDescriptors == 1 && !range.BaseShaderRegister &&
                !range.RegisterSpace && (range.OffsetInDescriptorsFromTableStart == 0 ||
                 range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);
        };
        if (!pixel_table(desc.pParameters[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV) ||
            !pixel_table(desc.pParameters[1], D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) return E_NOTIMPL;
        layout = RootLayout::VertexTextureSampler;
    } else if (!desc.Flags && desc.NumParameters == 2 && !desc.NumStaticSamplers) {
        const auto& table = desc.pParameters[0];
        const auto& constant = desc.pParameters[1];
        const bool cbv = root_cbv(constant, D3D12_SHADER_VISIBILITY_ALL);
        const bool scalar = constant.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
            constant.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL && constant.Constants.Num32BitValues == 1 &&
            !constant.Constants.ShaderRegister && !constant.Constants.RegisterSpace;
        if (table.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
            table.ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL || table.DescriptorTable.NumDescriptorRanges != 1 ||
            (!cbv && !scalar)) return E_NOTIMPL;
        const auto& range = table.DescriptorTable.pDescriptorRanges[0];
        if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_UAV || range.NumDescriptors != 1 ||
            range.BaseShaderRegister || range.RegisterSpace || (range.OffsetInDescriptorsFromTableStart &&
            range.OffsetInDescriptorsFromTableStart != D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)) return E_NOTIMPL;
        layout = cbv ? RootLayout::ComputeUavCbv : RootLayout::ComputeUavConstants;
    } else {
        if (desc.NumParameters != 1) return E_NOTIMPL;
        const auto& parameter = desc.pParameters[0];
        if (parameter.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) return E_NOTIMPL;
        const auto count = parameter.DescriptorTable.NumDescriptorRanges;
        const auto valid_range = [&](UINT index, D3D12_DESCRIPTOR_RANGE_TYPE type, UINT base_register = 0) {
            const auto& range = parameter.DescriptorTable.pDescriptorRanges[index];
            return range.RangeType == type && range.NumDescriptors == 1 &&
                range.BaseShaderRegister == base_register && !range.RegisterSpace &&
                (range.OffsetInDescriptorsFromTableStart == index ||
                 range.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);
        };
        if (desc.Flags == D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) {
            if (count != 1 || !valid_range(0, D3D12_DESCRIPTOR_RANGE_TYPE_SRV) ||
                parameter.ShaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL || desc.NumStaticSamplers != 1)
                return E_NOTIMPL;
            const auto& sampler = desc.pStaticSamplers[0];
            if (sampler.ShaderRegister || sampler.RegisterSpace ||
                sampler.ShaderVisibility != D3D12_SHADER_VISIBILITY_PIXEL ||
                (sampler.Filter != D3D12_FILTER_MIN_MAG_MIP_POINT && sampler.Filter != D3D12_FILTER_MIN_MAG_MIP_LINEAR) ||
                sampler.AddressU != D3D12_TEXTURE_ADDRESS_MODE_CLAMP ||
                sampler.AddressV != D3D12_TEXTURE_ADDRESS_MODE_CLAMP ||
                sampler.AddressW != D3D12_TEXTURE_ADDRESS_MODE_CLAMP) return E_NOTIMPL;
            layout = RootLayout::VertexTexture;
        } else if (!desc.Flags && !desc.NumStaticSamplers && parameter.ShaderVisibility == D3D12_SHADER_VISIBILITY_MESH &&
                   device->mesh_tier && count == 1 && valid_range(0, D3D12_DESCRIPTOR_RANGE_TYPE_SRV)) {
            layout = RootLayout::MeshTexture;
        } else if (!desc.Flags && desc.NumStaticSamplers == 1 && device->min_mip_feedback &&
                   parameter.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL && count == 2 &&
                   valid_range(0, D3D12_DESCRIPTOR_RANGE_TYPE_UAV) && valid_range(1, D3D12_DESCRIPTOR_RANGE_TYPE_SRV)) {
            const auto& sampler = desc.pStaticSamplers[0];
            if (sampler.ShaderRegister || sampler.RegisterSpace || sampler.ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL ||
                sampler.Filter != D3D12_FILTER_MIN_MAG_MIP_POINT || sampler.AddressU != D3D12_TEXTURE_ADDRESS_MODE_CLAMP ||
                sampler.AddressV != D3D12_TEXTURE_ADDRESS_MODE_CLAMP || sampler.AddressW != D3D12_TEXTURE_ADDRESS_MODE_CLAMP)
                return E_NOTIMPL;
            layout = RootLayout::ComputeMinMipFeedback;
        } else if (!desc.Flags && !desc.NumStaticSamplers && parameter.ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
                   count == 2 && valid_range(0, D3D12_DESCRIPTOR_RANGE_TYPE_UAV) &&
                   valid_range(1, D3D12_DESCRIPTOR_RANGE_TYPE_CBV)) {
            layout = RootLayout::ComputeUavCbvTable;
        } else {
            if (desc.Flags != D3D12_ROOT_SIGNATURE_FLAG_NONE || desc.NumStaticSamplers ||
                parameter.ShaderVisibility != D3D12_SHADER_VISIBILITY_ALL || count < 1 || count > 3 ||
                !valid_range(0, D3D12_DESCRIPTOR_RANGE_TYPE_UAV) ||
                (count >= 2 && !valid_range(1, D3D12_DESCRIPTOR_RANGE_TYPE_SRV)) ||
                (count == 3 && !valid_range(2, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1))) return E_NOTIMPL;
            constexpr RootLayout supported[]{RootLayout::ComputeUav, RootLayout::ComputeUavSrv, RootLayout::ComputeTextureOutput};
            layout = supported[count - 1];
        }
    }
    ComPtr<ID3D12RootSignature> root;
    status = device->object->CreateRootSignature(0, data.data, data.bytes, IID_PPV_ARGS(&root));
    if (SUCCEEDED(status)) status = track(device, root.Get(), MemoryClass::RootSignature, 0);
    if (SUCCEEDED(status)) {
        if (device->pipeline_cache.enabled()) identity = development::digest_of(data.data, data.bytes);
        *out = root.Detach();
    }
    return status;
}

static void pipeline_key(development::CacheKey& key, Device* device, const development::Digest& identity, UINT pipeline_kind) {
    // Bump this schema when the supported native descriptor defaults change.
    key.value(UINT{2});
    device->pipeline_cache.add_generation(key);
    key.value(pipeline_kind);
    const auto adapter = device->object->GetAdapterLuid();
    key.value(adapter.LowPart);
    key.value(adapter.HighPart);
    key.value(device->driver_build);
    key.value(device->pipeline_runtime.ftLastWriteTime);
    key.value(device->pipeline_runtime.nFileSizeHigh);
    key.value(device->pipeline_runtime.nFileSizeLow);
    key.value(identity);
}

namespace {
constexpr UINT32 fourcc(char a, char b, char c, char d) {
    return static_cast<UINT32>(a) | (static_cast<UINT32>(b) << 8) |
        (static_cast<UINT32>(c) << 16) | (static_cast<UINT32>(d) << 24);
}

enum class ShaderStage : UINT32 { Pixel = 0, Vertex = 1, Compute = 5, Mesh = 13, Amplification = 14 };

bool valid_shader_container(Shader shader, ShaderStage stage) {
    constexpr UINT32 header_bytes = 32;
    constexpr UINT32 part_header_bytes = 8;
    constexpr auto dxil = fourcc('D', 'X', 'I', 'L');
    if (!shader.data || shader.bytes < header_bytes) return false;
    const auto* bytes = static_cast<const unsigned char*>(shader.data);
    const auto read_word = [bytes](size_t offset) {
        UINT32 word = 0;
        std::memcpy(&word, bytes + offset, sizeof word);
        return word;
    };
    if (read_word(0) != fourcc('D', 'X', 'B', 'C') || (read_word(20) & 0xffff) != 1) return false;
    const UINT32 size = read_word(24);
    const UINT32 count = read_word(28);
    if (size < header_bytes || size != shader.bytes || !count || count > (size - header_bytes) / sizeof(UINT32)) return false;
    size_t cursor = header_bytes + sizeof(UINT32) * count;
    bool found_executable = false;
    for (UINT32 i = 0; i < count; ++i) {
        const UINT32 offset = read_word(header_bytes + sizeof(UINT32) * i);
        if (offset != cursor || size - cursor < part_header_bytes) return false;
        const UINT32 tag = read_word(offset);
        const UINT32 length = read_word(offset + 4);
        const size_t start = cursor + part_header_bytes;
        if (length > size - start) return false;
        cursor = start + length;
        const bool legacy = tag == fourcc('S', 'H', 'D', 'R') || tag == fourcc('S', 'H', 'E', 'X');
        if (tag != dxil && !legacy) continue;
        if (found_executable || length < 8) return false;
        found_executable = true;
        const UINT32 version = read_word(start);
        const UINT32 model = (version >> 4) & 0xf;
        if ((version >> 16) != static_cast<UINT32>(stage) || (tag == dxil ? model != 6 : model < 4 || model > 5)) return false;
        const UINT32 words = read_word(start + 4);
        if (words < 2 || words > length / 4) return false;
        if (tag == dxil) {
            constexpr UINT32 bitcode_header = 8, bitcode_header_bytes = 16;
            if (words < 6 || read_word(start + bitcode_header) != dxil) return false;
            const UINT32 position = read_word(start + 16), bitcode_size = read_word(start + 20);
            const UINT32 program_bytes = words * 4 - bitcode_header;
            if (position < bitcode_header_bytes || position > program_bytes ||
                bitcode_size < 4 || bitcode_size > program_bytes - position ||
                read_word(start + bitcode_header + position) != 0xdec04342) return false;
        }
    }
    return found_executable && cursor == size;
}
}

template<class Create>
HRESULT create_cached_pipeline(Device* device, D3D12_CACHED_PIPELINE_STATE& cached,
                               const RootIdentity& key, Create create, IUnknown** out) {
    std::vector<unsigned char> blob;
    if (key) blob = device->pipeline_cache.read(*key);
    ComPtr<ID3D12PipelineState> pipeline;
    HRESULT status = E_FAIL;
    if (!blob.empty()) {
        cached = {blob.data(), blob.size()};
        status = create(&pipeline);
        if (SUCCEEDED(status)) ++device->pipeline_hits;
        else if (status == D3D12_ERROR_DRIVER_VERSION_MISMATCH || status == D3D12_ERROR_ADAPTER_NOT_FOUND ||
            status == E_INVALIDARG) {
            ++device->pipeline_rejections;
            cached = {};
            blob.clear();
            pipeline.Reset();
        } else return status;
    }
    if (blob.empty()) {
        if (key) ++device->pipeline_misses;
        status = create(&pipeline);
        if (SUCCEEDED(status) && key) {
            ComPtr<ID3DBlob> fresh;
            if (SUCCEEDED(pipeline->GetCachedBlob(&fresh)) &&
                device->pipeline_cache.write(*key, fresh->GetBufferPointer(), fresh->GetBufferSize())) ++device->pipeline_writes;
        }
    }
    if (SUCCEEDED(status)) status = track(device, pipeline.Get(), MemoryClass::Pipeline, 0);
    if (SUCCEEDED(status)) *out = pipeline.Detach();
    return status;
}

PipelineCacheStats pipeline_cache_stats(Device* device) {
    return {device->pipeline_hits.load(), device->pipeline_misses.load(), device->pipeline_writes.load(),
        device->pipeline_rejections.load()};
}

HRESULT create_graphics_pipeline(Device* device, IUnknown* root, const RootIdentity& identity, const GraphicsPipeline& config, IUnknown** out) {
    if (!valid_shader_container(config.vertex, ShaderStage::Vertex) || !valid_shader_container(config.pixel, ShaderStage::Pixel)) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12RootSignature> signature;
    HRESULT status = root->QueryInterface(IID_PPV_ARGS(&signature));
    if (FAILED(status)) return status;
    D3D12_INPUT_ELEMENT_DESC elements[D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT]{};
    for (UINT i = 0; i < config.count; ++i) {
        const auto& input = config.elements[i];
        elements[i] = {input.semantic, input.index, static_cast<DXGI_FORMAT>(input.format), input.slot, input.offset,
            input.step ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, input.step};
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = signature.Get();
    desc.VS = {config.vertex.data, config.vertex.bytes};
    desc.PS = {config.pixel.data, config.pixel.bytes};
    desc.InputLayout = {elements, config.count};
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc.Count = 1;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = config.target_count;
    for (UINT i = 0; i < config.target_count; ++i) {
        desc.RTVFormats[i] = static_cast<DXGI_FORMAT>(config.targets[i].format);
    }
    desc.BlendState.IndependentBlendEnable = config.independent_blend;
    const UINT blend_count = config.independent_blend ? config.target_count : 1;
    for (UINT i = 0; i < blend_count; ++i) {
        const auto& target = config.targets[i];
        auto& native = desc.BlendState.RenderTarget[i];
        native = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
            D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, target.write_mask};
        if (const auto& blend = target.blend) {
            native.BlendEnable = TRUE;
            native.SrcBlend = static_cast<D3D12_BLEND>(blend->source);
            native.DestBlend = static_cast<D3D12_BLEND>(blend->destination);
            native.BlendOp = static_cast<D3D12_BLEND_OP>(blend->operation);
            native.SrcBlendAlpha = static_cast<D3D12_BLEND>(blend->source_alpha);
            native.DestBlendAlpha = static_cast<D3D12_BLEND>(blend->destination_alpha);
            native.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(blend->alpha_operation);
        }
    }
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = static_cast<D3D12_CULL_MODE>(config.cull_mode);
    desc.RasterizerState.FrontCounterClockwise = config.front_ccw;
    desc.RasterizerState.DepthClipEnable = config.depth_clip;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    if (config.depth_func) {
        desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        desc.DepthStencilState.DepthEnable = TRUE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        desc.DepthStencilState.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(config.depth_func);
    }
    RootIdentity key;
    if (identity) {
        development::CacheKey hashing;
        pipeline_key(hashing, device, *identity, 0);
        hashing.blob(config.vertex.data, config.vertex.bytes);
        hashing.blob(config.pixel.data, config.pixel.bytes);
        hashing.value(config.target_count);
        for (UINT i = 0; i < config.target_count; ++i) hashing.value(config.targets[i].format);
        hashing.value(config.cull_mode);
        hashing.value(config.front_ccw);
        hashing.value(config.depth_clip);
        hashing.value(config.depth_func);
        hashing.value(config.count);
        for (UINT i = 0; i < config.count; ++i) {
            const auto& element = config.elements[i];
            hashing.blob(element.semantic, std::strlen(element.semantic));
            hashing.value(element.index);
            hashing.value(element.format);
            hashing.value(element.offset);
            hashing.value(element.slot);
            hashing.value(element.step);
        }
        hashing.value(config.independent_blend);
        for (UINT i = 0; i < blend_count; ++i) {
            const auto& target = config.targets[i];
            hashing.value(target.write_mask);
            hashing.value(static_cast<UINT>(target.blend.has_value()));
            if (const auto& blend = target.blend) {
                hashing.value(blend->source);
                hashing.value(blend->destination);
                hashing.value(blend->operation);
                hashing.value(blend->source_alpha);
                hashing.value(blend->destination_alpha);
                hashing.value(blend->alpha_operation);
            }
        }
        key = hashing.finish();
    }
    return create_cached_pipeline(device, desc.CachedPSO, key, [&](ID3D12PipelineState** state) {
        return device->object->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(state));
    }, out);
}

HRESULT create_mesh_pipeline(Device* device, IUnknown* root, const RootIdentity& identity, const MeshPipeline& config, IUnknown** out) {
    if (!device->mesh_tier) return E_NOTIMPL;
    if (!valid_shader_container(config.mesh, ShaderStage::Mesh) || !valid_shader_container(config.pixel, ShaderStage::Pixel) ||
        (config.amplification.bytes && !valid_shader_container(config.amplification, ShaderStage::Amplification))) return E_INVALIDARG;
    ComPtr<ID3D12Device2> native_device;
    HRESULT status = device->object.As(&native_device);
    if (FAILED(status)) return status;
    ComPtr<ID3D12RootSignature> signature;
    status = root->QueryInterface(IID_PPV_ARGS(&signature));
    if (FAILED(status)) return status;

    struct MeshStream {
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> mesh;
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> pixel;
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> formats;
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, D3D12_CACHED_PIPELINE_STATE> cached;
    };
    struct AmplifiedMeshStream {
        MeshStream base;
        PipelineStreamItem<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> amplification;
    } stream{};
    stream.base.root.value = signature.Get();
    stream.base.mesh.value = {config.mesh.data, config.mesh.bytes};
    stream.base.pixel.value = {config.pixel.data, config.pixel.bytes};
    stream.base.formats.value.NumRenderTargets = 1;
    stream.base.formats.value.RTFormats[0] = static_cast<DXGI_FORMAT>(config.format);
    stream.base.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    auto& raster = stream.base.rasterizer.value;
    raster.FillMode = D3D12_FILL_MODE_SOLID;
    raster.CullMode = static_cast<D3D12_CULL_MODE>(config.cull_mode);
    raster.FrontCounterClockwise = config.front_ccw;
    raster.DepthClipEnable = config.depth_clip;
    stream.base.depth.value.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    stream.amplification.value = {config.amplification.data, config.amplification.bytes};
    D3D12_PIPELINE_STATE_STREAM_DESC desc{config.amplification.bytes ? sizeof stream : sizeof stream.base, &stream};

    RootIdentity key;
    if (identity) {
        development::CacheKey hashing;
        pipeline_key(hashing, device, *identity, 2);
        hashing.blob(config.mesh.data, config.mesh.bytes);
        hashing.blob(config.pixel.data, config.pixel.bytes);
        hashing.value(static_cast<UINT>(config.amplification.bytes != 0));
        if (config.amplification.bytes) hashing.blob(config.amplification.data, config.amplification.bytes);
        hashing.value(config.format);
        hashing.value(config.cull_mode);
        hashing.value(config.front_ccw);
        hashing.value(config.depth_clip);
        key = hashing.finish();
    }
    return create_cached_pipeline(device, stream.base.cached.value, key, [&](ID3D12PipelineState** state) {
        return native_device->CreatePipelineState(&desc, IID_PPV_ARGS(state));
    }, out);
}

HRESULT dispatch_mesh(IUnknown* commands, UINT x, UINT y, UINT z) {
    ComPtr<ID3D12GraphicsCommandList6> list;
    const HRESULT status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (SUCCEEDED(status)) list->DispatchMesh(x, y, z);
    return status;
}

HRESULT create_compute_pipeline(Device* device, IUnknown* root, const RootIdentity& identity, Shader shader, IUnknown** out) {
    if (!valid_shader_container(shader, ShaderStage::Compute)) return E_INVALIDARG;
    ComPtr<ID3D12RootSignature> signature;
    HRESULT status = root->QueryInterface(IID_PPV_ARGS(&signature));
    if (FAILED(status)) return status;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = signature.Get();
    desc.CS = {shader.data, shader.bytes};
    RootIdentity key;
    if (identity) {
        development::CacheKey hashing;
        pipeline_key(hashing, device, *identity, 1);
        hashing.blob(shader.data, shader.bytes);
        key = hashing.finish();
    }
    return create_cached_pipeline(device, desc.CachedPSO, key, [&](ID3D12PipelineState** state) {
        return device->object->CreateComputePipelineState(&desc, IID_PPV_ARGS(state));
    }, out);
}

static D3D12_DESCRIPTOR_HEAP_TYPE native_descriptor_type(DescriptorType type) {
    switch (type) {
    case DescriptorType::DepthStencil: return D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    case DescriptorType::ShaderResource: return D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    case DescriptorType::Sampler: return D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    default: return D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    }
}

HRESULT create_descriptor_heap(Device* device, DescriptorType type, UINT count, bool visible,
                               IUnknown** out, SIZE_T* start, UINT64* gpu) {
    const D3D12_DESCRIPTOR_HEAP_DESC desc{native_descriptor_type(type), count,
        visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    const HRESULT status = device->object->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
    if (FAILED(status)) return status;
    const HRESULT tracked = track(device, heap.Get(), MemoryClass::DescriptorHeap, 0);
    if (FAILED(tracked)) return tracked;
    *start = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    *gpu = visible ? heap->GetGPUDescriptorHandleForHeapStart().ptr : 0;
    *out = heap.Detach();
    return S_OK;
}

UINT descriptor_stride(Device* device, DescriptorType type) {
    return device->object->GetDescriptorHandleIncrementSize(native_descriptor_type(type));
}
void create_sampler(Device* device, const Sampler& sampler, SIZE_T address) {
    D3D12_SAMPLER_DESC desc{};
    desc.Filter = static_cast<D3D12_FILTER>(sampler.filter);
    desc.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(sampler.address_u);
    desc.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(sampler.address_v);
    desc.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(sampler.address_w);
    desc.MipLODBias = sampler.bias;
    desc.MaxAnisotropy = 1;
    desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    desc.MinLOD = sampler.min_lod;
    desc.MaxLOD = sampler.max_lod;
    device->object->CreateSampler(&desc, {address});
}
void create_rtv(Device* device, Resource* resource, SIZE_T address, UINT mip, UINT first_slice, UINT slices) {
    const auto image = resource->object->GetDesc();
    D3D12_RENDER_TARGET_VIEW_DESC desc{};
    desc.Format = image.Format;
    if (image.DepthOrArraySize == 1) {
        desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        desc.Texture2D = {mip, 0};
    } else {
        desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray = {mip, first_slice, slices, 0};
    }
    device->object->CreateRenderTargetView(resource->object.Get(), &desc, {address});
}
void create_dsv(Device* device, Resource* resource, SIZE_T address) {
    device->object->CreateDepthStencilView(resource->object.Get(), nullptr, {address});
}
void create_structured_uav(Device* device, Resource* resource, SIZE_T address, UINT64 first, UINT count, UINT stride) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    desc.Buffer = {first, count, stride, 0, D3D12_BUFFER_UAV_FLAG_NONE};
    device->object->CreateUnorderedAccessView(resource->object.Get(), nullptr, &desc, {address});
}

void create_structured_srv(Device* device, Resource* resource, SIZE_T address, UINT64 first, UINT count, UINT stride) {
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    desc.Buffer = {first, count, stride, D3D12_BUFFER_SRV_FLAG_NONE};
    device->object->CreateShaderResourceView(resource->object.Get(), &desc, {address});
}

void create_cbv(Device* device, SIZE_T handle, UINT64 address, UINT bytes) {
    const D3D12_CONSTANT_BUFFER_VIEW_DESC desc{address, bytes};
    device->object->CreateConstantBufferView(&desc, {handle});
}

void copy_shader_descriptors(Device* device, UINT count, SIZE_T dest, SIZE_T source) {
    device->object->CopyDescriptorsSimple(count, {dest}, {source}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

void create_texture_uav(Device* device, Resource* resource, SIZE_T address, UINT mip, UINT first_slice, UINT slices) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (resource->object->GetDesc().DepthOrArraySize == 1) {
        desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        desc.Texture2D = {mip, 0};
    } else {
        desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray = {mip, first_slice, slices, 0};
    }
    device->object->CreateUnorderedAccessView(resource->object.Get(), nullptr, &desc, {address});
}

void create_texture_srv(Device* device, Resource* resource, SIZE_T address, UINT first_mip, UINT mips,
                        UINT first_slice, UINT slices) {
    const auto image = resource->object->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = image.Format;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (image.DepthOrArraySize == 1) {
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.Texture2D = {first_mip, mips, 0, 0};
    } else {
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray = {first_mip, mips, first_slice, slices, 0, 0};
    }
    device->object->CreateShaderResourceView(resource->object.Get(), &desc, {address});
}

namespace {
template<class F> HRESULT record(IUnknown* commands, F operation) {
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    operation(list.Get());
    return S_OK;
}
}

HRESULT bind_root(IUnknown* commands, IUnknown* root, bool compute) {
    ComPtr<ID3D12RootSignature> signature;
    const HRESULT status = root->QueryInterface(IID_PPV_ARGS(&signature));
    if (FAILED(status)) return status;
    return record(commands, [&](auto* list) {
        if (compute) list->SetComputeRootSignature(signature.Get());
        else list->SetGraphicsRootSignature(signature.Get());
    });
}
HRESULT bind_pipeline(IUnknown* commands, IUnknown* pipeline) {
    ComPtr<ID3D12PipelineState> state;
    const HRESULT status = pipeline->QueryInterface(IID_PPV_ARGS(&state));
    return FAILED(status) ? status : record(commands, [&](auto* list) { list->SetPipelineState(state.Get()); });
}
HRESULT bind_heaps(IUnknown* commands, IUnknown* resources, IUnknown* samplers) {
    ComPtr<ID3D12DescriptorHeap> owners[2];
    ID3D12DescriptorHeap* native[2]{};
    UINT count = 0;
    for (auto* source : {resources, samplers}) {
        if (!source) continue;
        auto& heap = owners[count];
        const HRESULT status = source->QueryInterface(IID_PPV_ARGS(&heap));
        if (FAILED(status)) return status;
        native[count++] = heap.Get();
    }
    return record(commands, [&](auto* list) {
        list->SetDescriptorHeaps(count, count ? native : nullptr);
    });
}
HRESULT bind_descriptor_table(IUnknown* commands, UINT index, UINT64 handle, bool compute) {
    return record(commands, [&](auto* list) {
        if (compute) list->SetComputeRootDescriptorTable(index, {handle});
        else list->SetGraphicsRootDescriptorTable(index, {handle});
    });
}
HRESULT bind_root_cbv(IUnknown* commands, UINT index, UINT64 address, bool compute) {
    return record(commands, [&](auto* list) {
        if (compute) list->SetComputeRootConstantBufferView(index, address);
        else list->SetGraphicsRootConstantBufferView(index, address);
    });
}
HRESULT bind_compute_constant(IUnknown* commands, UINT index, UINT value) {
    return record(commands, [&](auto* list) { list->SetComputeRoot32BitConstant(index, value, 0); });
}
HRESULT create_indirect_signature(Device* device, IndirectOperation operation, UINT stride, IUnknown** out) {
    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    switch (operation) {
    case IndirectOperation::Draw: argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW; break;
    case IndirectOperation::DrawIndexed: argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED; break;
    case IndirectOperation::Dispatch: argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH; break;
    case IndirectOperation::DispatchMesh:
        if (!device->mesh_tier) return E_NOTIMPL;
        argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
        break;
    }
    const D3D12_COMMAND_SIGNATURE_DESC desc{stride, 1, &argument, 0};
    ComPtr<ID3D12CommandSignature> signature;
    const HRESULT status = device->object->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&signature));
    if (SUCCEEDED(status)) *out = signature.Detach();
    return status;
}
HRESULT execute_indirect(IUnknown* commands, IUnknown* source, UINT count, Resource* arguments, UINT64 offset,
                          Resource* count_buffer, UINT64 count_offset) {
    ComPtr<ID3D12CommandSignature> signature;
    const HRESULT status = source->QueryInterface(IID_PPV_ARGS(&signature));
    return FAILED(status) ? status : record(commands, [&](auto* list) {
        list->ExecuteIndirect(signature.Get(), count, arguments->object.Get(), offset,
            count_buffer ? count_buffer->object.Get() : nullptr, count_offset);
    });
}
HRESULT uav_barrier(IUnknown* commands, Resource* resource) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource ? resource->object.Get() : nullptr;
    return record(commands, [&](auto* list) { list->ResourceBarrier(1, &barrier); });
}
HRESULT render_targets(IUnknown* commands, UINT count, const SIZE_T* addresses, SIZE_T depth_address) {
    D3D12_CPU_DESCRIPTOR_HANDLE targets[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    for (UINT i = 0; i < count; ++i) targets[i].ptr = addresses[i];
    const D3D12_CPU_DESCRIPTOR_HANDLE depth{depth_address};
    return record(commands, [&](auto* list) { list->OMSetRenderTargets(count, targets, FALSE, depth_address ? &depth : nullptr); });
}
HRESULT viewport(IUnknown* commands, const Viewport& view) {
    const D3D12_VIEWPORT native{view.x, view.y, view.width, view.height, view.min_depth, view.max_depth};
    return record(commands, [&](auto* list) { list->RSSetViewports(1, &native); });
}
HRESULT scissor(IUnknown* commands, const RECT& rect) {
    return record(commands, [&](auto* list) { list->RSSetScissorRects(1, &rect); });
}
HRESULT triangle_list(IUnknown* commands) {
    return record(commands, [&](auto* list) { list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); });
}
HRESULT vertex_buffer(IUnknown* commands, UINT slot, UINT64 address, UINT bytes, UINT stride) {
    const D3D12_VERTEX_BUFFER_VIEW view{address, bytes, stride};
    return record(commands, [&](auto* list) { list->IASetVertexBuffers(slot, 1, &view); });
}
HRESULT index_buffer(IUnknown* commands, UINT64 address, UINT bytes, bool wide) {
    const D3D12_INDEX_BUFFER_VIEW view{address, bytes, wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
    return record(commands, [&](auto* list) { list->IASetIndexBuffer(&view); });
}
HRESULT draw(IUnknown* commands, UINT count, UINT instances, UINT start, UINT first_instance) {
    return record(commands, [&](auto* list) { list->DrawInstanced(count, instances, start, first_instance); });
}
HRESULT draw_indexed(IUnknown* commands, UINT count, UINT instances, UINT start, INT base, UINT first_instance) {
    return record(commands, [&](auto* list) { list->DrawIndexedInstanced(count, instances, start, base, first_instance); });
}
HRESULT dispatch(IUnknown* commands, UINT x, UINT y, UINT z) {
    return record(commands, [&](auto* list) { list->Dispatch(x, y, z); });
}
HRESULT clear_rtv(IUnknown* value, SIZE_T address, const FLOAT* color, UINT count, const RECT* rects) {
    ComPtr<ID3D12GraphicsCommandList> list;
    const HRESULT status = value->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    list->ClearRenderTargetView({address}, color, count, rects);
    return S_OK;
}
HRESULT clear_depth(IUnknown* commands, SIZE_T address, FLOAT depth, UINT count, const RECT* rects) {
    return record(commands, [&](auto* list) { list->ClearDepthStencilView({address}, D3D12_CLEAR_FLAG_DEPTH, depth, 0, count, rects); });
}
HRESULT discard_target(IUnknown* commands, Resource* resource) {
    return record(commands, [&](auto* list) { list->DiscardResource(resource->object.Get(), nullptr); });
}
HRESULT begin_render_pass(IUnknown* commands, UINT count, const PassAttachment* colors, const PassAttachment* depth) {
    ComPtr<ID3D12GraphicsCommandList4> list;
    const HRESULT status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (FAILED(status)) return status;
    const auto load = [](const PassAttachment& value, bool is_depth) {
        D3D12_RENDER_PASS_BEGINNING_ACCESS access{};
        switch (value.load) {
        case AttachmentLoad::Preserve: access.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE; break;
        case AttachmentLoad::Clear:
            access.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
            access.Clear.ClearValue.Format = static_cast<DXGI_FORMAT>(value.format);
            if (is_depth) access.Clear.ClearValue.DepthStencil.Depth = value.clear[0];
            else std::copy_n(value.clear, 4, access.Clear.ClearValue.Color);
            break;
        }
        return access;
    };
    D3D12_RENDER_PASS_RENDER_TARGET_DESC targets[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    for (UINT i = 0; i < count; ++i) {
        targets[i].cpuDescriptor = {colors[i].descriptor};
        targets[i].BeginningAccess = load(colors[i], false);
        targets[i].EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
    }
    D3D12_RENDER_PASS_DEPTH_STENCIL_DESC depth_view{};
    if (depth) {
        depth_view.cpuDescriptor = {depth->descriptor};
        depth_view.DepthBeginningAccess = load(*depth, true);
        depth_view.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
        depth_view.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
        depth_view.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
    }
    list->BeginRenderPass(count, count ? targets : nullptr, depth ? &depth_view : nullptr, D3D12_RENDER_PASS_FLAG_NONE);
    return S_OK;
}
HRESULT end_render_pass(IUnknown* commands) {
    ComPtr<ID3D12GraphicsCommandList4> list;
    const HRESULT status = commands->QueryInterface(IID_PPV_ARGS(&list));
    if (SUCCEEDED(status)) list->EndRenderPass();
    return status;
}

HRESULT execute_lists(DirectQueue* queue, UINT count, IUnknown* const* sources) {
    try {
        std::array<ComPtr<ID3D12CommandList>, 4> retained_small;
        std::array<ID3D12CommandList*, 4> native_small;
        std::vector<ComPtr<ID3D12CommandList>> retained_large;
        std::vector<ID3D12CommandList*> native_large;
        if (count > retained_small.size()) {
            retained_large.resize(count);
            native_large.resize(count);
        }
        auto* retained = retained_large.empty() ? retained_small.data() : retained_large.data();
        auto** native = native_large.empty() ? native_small.data() : native_large.data();
        for (UINT i = 0; i < count; ++i) {
            HRESULT status = sources[i]->QueryInterface(IID_PPV_ARGS(&retained[i]));
            if (FAILED(status)) return status;
            native[i] = retained[i].Get();
        }
        queue->object->ExecuteCommandLists(count, native);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

struct BufferTransfer {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Resource> upload;
    ComPtr<ID3D12Resource> local;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12Fence> completion;
    ComPtr<ID3D12CommandQueue> retirement_queue;
    void* mapped = nullptr;
    UINT64 bytes = 0;
    HANDLE completed_event = nullptr;
    bool submitted = false;
    HRESULT submission_status = E_PENDING;

    ~BufferTransfer() {
        // An submitted list still references the allocator and all three resources.
        if (submitted) {
            // A failed Signal does not retract ExecuteCommandLists. Keep the
            // resources live until a retirement point or device removal.
            while (completion->GetCompletedValue() == 0 && SUCCEEDED(device->GetDeviceRemovedReason())) {
                if (retirement_queue && SUCCEEDED(retirement_queue->Signal(completion.Get(), 1))) {
                    retirement_queue.Reset();
                }
                WaitForSingleObject(completed_event, 100);
            }
        }
        if (mapped) upload->Unmap(0, nullptr);
        if (completed_event) CloseHandle(completed_event);
    }
};

namespace {
HRESULT buffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE heap_type,
               D3D12_RESOURCE_STATES state, ID3D12Resource** out) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heap_type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                            nullptr, IID_PPV_ARGS(out));
}
}

HRESULT create_buffer_transfer(Device* device, UINT64 bytes, BufferTransfer** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!device || !bytes) return E_INVALIDARG;
    std::unique_ptr<BufferTransfer> transfer(new (std::nothrow) BufferTransfer);
    if (!transfer) return E_OUTOFMEMORY;
    transfer->device = device->object;
    transfer->bytes = bytes;
    auto* native = device->object.Get();
    HRESULT result = buffer(native, bytes, D3D12_HEAP_TYPE_UPLOAD,
                            D3D12_RESOURCE_STATE_GENERIC_READ, &transfer->upload);
    if (FAILED(result)) return result;
    result = buffer(native, bytes, D3D12_HEAP_TYPE_DEFAULT,
                    D3D12_RESOURCE_STATE_COPY_DEST, &transfer->local);
    if (FAILED(result)) return result;
    result = buffer(native, bytes, D3D12_HEAP_TYPE_READBACK,
                    D3D12_RESOURCE_STATE_COPY_DEST, &transfer->readback);
    if (FAILED(result)) return result;
    const D3D12_RANGE no_read{0, 0};
    result = transfer->upload->Map(0, &no_read, &transfer->mapped);
    if (FAILED(result)) return result;
    result = native->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&transfer->allocator));
    if (FAILED(result)) return result;
    result = native->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, transfer->allocator.Get(),
                                       nullptr, IID_PPV_ARGS(&transfer->commands));
    if (FAILED(result)) return result;
    transfer->commands->CopyBufferRegion(transfer->local.Get(), 0, transfer->upload.Get(), 0, bytes);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {transfer->local.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    transfer->commands->ResourceBarrier(1, &barrier);
    transfer->commands->CopyBufferRegion(transfer->readback.Get(), 0, transfer->local.Get(), 0, bytes);
    result = transfer->commands->Close();
    if (FAILED(result)) return result;
    result = native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&transfer->completion));
    if (FAILED(result)) return result;
    transfer->completed_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!transfer->completed_event) return HRESULT_FROM_WIN32(GetLastError());
    result = transfer->completion->SetEventOnCompletion(1, transfer->completed_event);
    if (FAILED(result)) return result;
    *out = transfer.release();
    return S_OK;
}

void destroy_buffer_transfer(BufferTransfer* transfer) { delete transfer; }
void* upload_address(BufferTransfer* transfer) { return transfer ? transfer->mapped : nullptr; }

HRESULT execute(DirectQueue* queue, BufferTransfer* transfer) {
    if (!queue || !transfer || queue->device.Get() != transfer->device.Get() || transfer->submitted) {
        return E_INVALIDARG;
    }
    ID3D12CommandList* lists[] = {transfer->commands.Get()};
    transfer->submitted = true;
    queue->object->ExecuteCommandLists(1, lists);
    transfer->submission_status = queue->object->Signal(transfer->completion.Get(), 1);
    if (FAILED(transfer->submission_status)) transfer->retirement_queue = queue->object;
    return transfer->submission_status;
}

HRESULT read_buffer_transfer(BufferTransfer* transfer, void* output, SIZE_T bytes) {
    if (!transfer || !transfer->submitted || !output || transfer->bytes != bytes) return E_INVALIDARG;
    if (FAILED(transfer->submission_status)) return transfer->submission_status;
    const UINT64 completed = transfer->completion->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (completed == 0) return E_PENDING;
    void* data = nullptr;
    const D3D12_RANGE read{0, bytes};
    HRESULT result = transfer->readback->Map(0, &read, &data);
    if (FAILED(result)) return result;
    std::memcpy(output, data, bytes);
    const D3D12_RANGE no_write{0, 0};
    transfer->readback->Unmap(0, &no_write);
    return S_OK;
}
}
