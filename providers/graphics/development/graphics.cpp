#include "graphics.h"
#include "interop.h"

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

extern "C" {
HRESULT WINAPI revenge_game_window_open(const wchar_t*, INT, INT, BOOL, RevengeGameWindow**, HWND*);
void WINAPI revenge_game_window_close(RevengeGameWindow*);
BOOL WINAPI revenge_game_window_closing(const RevengeGameWindow*);
UINT64 WINAPI revenge_game_window_splash_ms(const RevengeGameWindow*);
HRESULT WINAPI revenge_game_window_extent(const RevengeGameWindow*, INT*, INT*);
void WINAPI revenge_game_window_startup_error(const RevengeGameWindow*, const char*, BOOL);
HRESULT WINAPI revenge_game_window_prepare(HWND);
}

HRESULT WINAPI RevengeOpenGameWindow(const wchar_t* executable, INT width, INT height, BOOL visible,
                                    RevengeGameWindow** state, HWND* window) {
    return revenge_game_window_open(executable, width, height, visible, state, window);
}

void WINAPI RevengeCloseGameWindow(RevengeGameWindow* state) { revenge_game_window_close(state); }
BOOL WINAPI RevengeGameWindowClosing(const RevengeGameWindow* state) { return revenge_game_window_closing(state); }
UINT64 WINAPI RevengeGameWindowSplashMilliseconds(const RevengeGameWindow* state) { return revenge_game_window_splash_ms(state); }
HRESULT WINAPI RevengeWaitGameWindowExtent(const RevengeGameWindow* state, INT* width, INT* height) {
    return revenge_game_window_extent(state, width, height);
}
void WINAPI RevengeShowGameWindowStartupError(const RevengeGameWindow* state, const char* message, BOOL wait) {
    revenge_game_window_startup_error(state, message, wait);
}

namespace {
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::Event;

const GUID surface_key{0x53cddcb5, 0x262b, 0x4c64, {0x9f, 0x70, 0xb1, 0x2d, 0x64, 0x10, 0x7f, 0x61}};
std::atomic<UINT64> next_token{1};

HRESULT wait_event(HANDLE event, DWORD timeout) {
    const DWORD result = WaitForSingleObject(event, timeout);
    if (result == WAIT_OBJECT_0) return S_OK;
    if (result == WAIT_TIMEOUT) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    return HRESULT_FROM_WIN32(GetLastError());
}

DWORD remaining_wait(ULONGLONG start, DWORD timeout) {
    if (timeout == INFINITE) return INFINITE;
    const ULONGLONG elapsed = GetTickCount64() - start;
    return elapsed >= timeout ? 0 : timeout - static_cast<DWORD>(elapsed);
}

HRESULT wait_fence(ID3D12Device* device, ID3D12Fence* fence, UINT64 value, HANDLE event, DWORD timeout = 5000) {
    UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX) return device->GetDeviceRemovedReason();
    if (completed >= value) return S_OK;
    if (!timeout) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    const ULONGLONG start = GetTickCount64();
    HRESULT status = fence->SetEventOnCompletion(value, event);
    if (FAILED(status)) return status;
    do {
        status = wait_event(event, remaining_wait(start, timeout));
        if (FAILED(status)) return status;
        completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return device->GetDeviceRemovedReason();
    } while (completed < value);
    return S_OK;
}

struct Capture {
    ComPtr<ID3D12Resource> plane;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    Event completion;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 bytes = 0;
    UINT64 token = 0;
    bool submitted = false;
    bool signalled = false;
    bool presented = false;

    HRESULT prepare(ID3D12Device* device, ID3D12Resource* resource) {
        const auto desc = resource->GetDesc();
        if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || desc.SampleDesc.Count != 1) return E_NOTIMPL;
        plane = resource;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &bytes);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = bytes;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT status = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
        if (FAILED(status)) return status;
        status = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
        if (FAILED(status)) return status;
        status = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
            nullptr, IID_PPV_ARGS(&list));
        if (FAILED(status)) return status;
        status = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        if (FAILED(status)) return status;
        completion.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!completion.IsValid()) return HRESULT_FROM_WIN32(GetLastError());

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {plane.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION target{};
        target.pResource = readback.Get();
        target.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        target.PlacedFootprint = layout;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = plane.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        return list->Close();
    }

    HRESULT submit(ID3D12CommandQueue* queue) {
        ID3D12CommandList* commands[]{list.Get()};
        queue->ExecuteCommandLists(1, commands);
        submitted = true;
        return signal(queue);
    }

    HRESULT signal(ID3D12CommandQueue* queue) {
        const HRESULT status = queue->Signal(fence.Get(), 1);
        signalled = SUCCEEDED(status);
        return status;
    }

    HRESULT wait(ID3D12CommandQueue* queue, ID3D12Device* device) {
        if (!submitted) return S_OK;
        if (!signalled) {
            const HRESULT status = signal(queue);
            if (FAILED(status)) return status;
        }
        return wait_fence(device, fence.Get(), 1, completion.Get());
    }
};

struct Submission {
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Resource> plane;
    ComPtr<ID3D12Resource> source;
    UINT64 token;
};

struct PresentCopy {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;

    HRESULT begin(ID3D12Device* device) {
        if (commands) {
            HRESULT status = allocator->Reset();
            if (FAILED(status)) return status;
            return commands->Reset(allocator.Get(), nullptr);
        }
        HRESULT status = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
        if (FAILED(status)) return status;
        return device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&commands));
    }
};

struct Surface final : IUnknown {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> retirement;
    Event origin;
    Event retired;
    std::array<std::unique_ptr<Submission>, DXGI_MAX_SWAP_CHAIN_BUFFERS> slots;
    std::array<PresentCopy, DXGI_MAX_SWAP_CHAIN_BUFFERS> present_copies;
    std::mutex mutex;
    UINT64 last_signalled = 0;
    UINT64 pending_token = 0;
    UINT64 present_count = 0;
    UINT pending_index = 0;
    bool origin_ready = false;
    bool capture_next = false;
    std::unique_ptr<Capture> capture;

    ~Surface() {
        if (capture && FAILED(capture->wait(queue.Get(), device.Get())) && SUCCEEDED(device->GetDeviceRemovedReason())) {
            // Submitted work can still reference these objects after a timeout.
            (void)capture.release();
        }
        if (FAILED(drain()) && SUCCEEDED(device->GetDeviceRemovedReason())) {
            for (auto& slot : slots) (void)slot.release();
            (void)queue.Detach();
            (void)retirement.Detach();
        }
    }

    HRESULT signal(UINT64 value) {
        const HRESULT status = queue->Signal(retirement.Get(), value);
        if (SUCCEEDED(status)) last_signalled = value;
        return status;
    }

    HRESULT retire(std::unique_ptr<Submission>& slot, DWORD timeout = 5000) {
        if (!slot) return S_OK;
        if (last_signalled < slot->token) {
            const HRESULT status = signal(slot->token);
            if (FAILED(status)) return status;
        }
        HRESULT status = wait_fence(device.Get(), retirement.Get(), slot->token, retired.Get(), timeout);
        if (SUCCEEDED(status)) slot.reset();
        return status;
    }

    HRESULT drain() {
        for (auto& slot : slots) {
            const HRESULT status = retire(slot);
            if (FAILED(status)) return status;
        }
        return S_OK;
    }

    HRESULT finish_frames() {
        HRESULT status = drain();
        if (FAILED(status) || !capture) return status;
        status = capture->wait(queue.Get(), device.Get());
        if (SUCCEEDED(status)) capture.reset();
        return status;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references;
        if (!remaining) delete this;
        return remaining;
    }

private:
    std::atomic<ULONG> references{1};
};

HRESULT surface_for(IDXGISwapChain3* swap, ComPtr<Surface>& surface) {
    if (!swap) return E_INVALIDARG;
    IUnknown* state = nullptr;
    UINT size = sizeof(state);
    HRESULT status = swap->GetPrivateData(surface_key, &size, &state);
    if (FAILED(status)) return status;
    if (size != sizeof(state) || !state) return E_UNEXPECTED;
    surface.Attach(static_cast<Surface*>(state));
    return S_OK;
}
}

HRESULT WINAPI RevengeCreateDevelopmentDevice(IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID iid, void** device) {
    return D3D12CreateDevice(adapter, level, iid, device);
}

HRESULT WINAPI RevengeCreateDevelopmentSwapChain(
    IDXGIFactory2* factory, ID3D12CommandQueue* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** swap) {
    if (!swap) return E_POINTER;
    *swap = nullptr;
    if (!factory || !queue || !window || !desc) return E_INVALIDARG;
    if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT || (fullscreen && !fullscreen->Windowed)) return E_NOTIMPL;
    ComPtr<Surface> surface;
    surface.Attach(new (std::nothrow) Surface);
    if (!surface) return E_OUTOFMEMORY;
    surface->queue = queue;
    HRESULT status = queue->GetDevice(IID_PPV_ARGS(&surface->device));
    if (FAILED(status)) return status;
    status = surface->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&surface->retirement));
    if (FAILED(status)) return status;
    surface->retired.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!surface->retired.IsValid()) return HRESULT_FROM_WIN32(GetLastError());
    auto settings = *desc;
    settings.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<IDXGISwapChain1> created;
    status = revenge_game_window_prepare(window);
    if (FAILED(status)) return status;
    const bool managed_window = status == S_OK;
    status = factory->CreateSwapChainForHwnd(queue, window, &settings, fullscreen, output, &created);
    if (FAILED(status)) return status;
    ComPtr<IDXGISwapChain2> paced;
    status = created.As(&paced);
    if (FAILED(status)) return status;
    status = paced->SetMaximumFrameLatency(1);
    if (FAILED(status)) return status;
    surface->origin.Attach(paced->GetFrameLatencyWaitableObject());
    if (!surface->origin.IsValid()) return E_FAIL;
    status = paced->SetPrivateDataInterface(surface_key, surface.Get());
    if (FAILED(status)) return status;
    // Borderless fullscreen is owned by the native window's message loop.
    // Keep DXGI from creating a second fullscreen transition on Alt+Enter.
    if (managed_window) {
        status = factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER);
        if (FAILED(status)) return status;
    }
    *swap = created.Detach();
    return S_OK;
}

HRESULT WINAPI RevengeResizeDevelopmentSwapChain(
    IDXGISwapChain3* swap, UINT buffers, UINT width, UINT height, DXGI_FORMAT format, UINT flags) {
    ComPtr<Surface> surface;
    HRESULT status = surface_for(swap, surface);
    if (FAILED(status)) return status;
    std::lock_guard lock(surface->mutex);
    if (surface->pending_token) return DXGI_ERROR_INVALID_CALL;
    status = surface->finish_frames();
    if (FAILED(status)) return status;
    surface->present_copies = {};
    return swap->ResizeBuffers(buffers, width, height, format, flags | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
}

HRESULT WINAPI RevengeFinishDevelopmentFrames(IDXGISwapChain3* swap) {
    ComPtr<Surface> surface;
    HRESULT status = surface_for(swap, surface);
    if (FAILED(status)) return status;
    std::lock_guard lock(surface->mutex);
    return surface->finish_frames();
}

HRESULT WINAPI RevengeWaitDevelopmentFrame(IDXGISwapChain3* swap, DWORD timeout, UINT64* token) {
    if (!token) return E_POINTER;
    *token = 0;
    const ULONGLONG start = GetTickCount64();
    ComPtr<Surface> surface;
    HRESULT status = surface_for(swap, surface);
    if (FAILED(status)) return status;
    std::lock_guard lock(surface->mutex);
    if (surface->pending_token) return DXGI_ERROR_INVALID_CALL;
    if (!surface->origin_ready) {
        status = wait_event(surface->origin.Get(), remaining_wait(start, timeout));
        if (FAILED(status)) return status;
        surface->origin_ready = true;
    }
    const UINT index = swap->GetCurrentBackBufferIndex();
    if (index >= surface->slots.size()) return E_UNEXPECTED;
    status = surface->retire(surface->slots[index], remaining_wait(start, timeout));
    if (FAILED(status)) return status;
    surface->pending_index = index;
    surface->pending_token = next_token.fetch_add(1, std::memory_order_relaxed);
    if (!surface->pending_token) return E_UNEXPECTED;
    surface->origin_ready = false;
    *token = surface->pending_token;
    return S_OK;
}

static HRESULT submit_frame_locked(Surface& surface, IDXGISwapChain3* swap, ID3D12Resource* plane,
    ID3D12GraphicsCommandList* commands, ID3D12CommandAllocator* allocator, ID3D12Resource* source,
    UINT64 token, UINT interval) {
    std::unique_ptr<Submission> submission(new (std::nothrow) Submission{commands, allocator, plane, source, token});
    if (!submission) return E_OUTOFMEMORY;
    std::unique_ptr<Capture> capture;
    if (surface.capture_next) {
        capture.reset(new (std::nothrow) Capture);
        if (!capture) return E_OUTOFMEMORY;
        HRESULT status = capture->prepare(surface.device.Get(), plane);
        if (FAILED(status)) return status;
        capture->token = token;
    }
    surface.slots[surface.pending_index] = std::move(submission);
    surface.pending_token = 0;
    ID3D12CommandList* lists[]{commands};
    surface.queue->ExecuteCommandLists(1, lists);
    HRESULT status = surface.signal(token);
    if (FAILED(status)) return status;
    if (capture) {
        surface.capture_next = false;
        surface.capture = std::move(capture);
        status = surface.capture->submit(surface.queue.Get());
        if (FAILED(status)) return status;
    }
    status = swap->Present(interval, 0);
    if (status == S_OK) {
        ++surface.present_count;
        if (surface.capture && surface.capture->token == token) surface.capture->presented = true;
    }
    return status;
}

HRESULT WINAPI RevengeSubmitDevelopmentFrame(
    IDXGISwapChain3* swap, ID3D12Resource* plane, ID3D12GraphicsCommandList* commands,
    ID3D12CommandAllocator* allocator, UINT64 token, UINT interval, UINT flags) {
    if (!plane || !token || interval > 4 || flags) return E_INVALIDARG;
    ComPtr<Surface> surface;
    HRESULT status = surface_for(swap, surface);
    if (FAILED(status)) return status;
    std::lock_guard lock(surface->mutex);
    if (surface->pending_token != token || swap->GetCurrentBackBufferIndex() != surface->pending_index) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if (!commands || !allocator || commands->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return E_INVALIDARG;
    ComPtr<ID3D12Device> command_device;
    status = commands->GetDevice(IID_PPV_ARGS(&command_device));
    if (FAILED(status)) return status;
    ComPtr<ID3D12Device> allocator_device;
    status = allocator->GetDevice(IID_PPV_ARGS(&allocator_device));
    if (FAILED(status)) return status;
    if (command_device.Get() != surface->device.Get() || allocator_device.Get() != surface->device.Get()) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Resource> current;
    status = swap->GetBuffer(surface->pending_index, IID_PPV_ARGS(&current));
    if (FAILED(status)) return status;
    if (current.Get() != plane) return E_INVALIDARG;

    return submit_frame_locked(*surface.Get(), swap, plane, commands, allocator, nullptr, token, interval);
}

HRESULT WINAPI RevengeGetDevelopmentPresentCount(IDXGISwapChain3* swap, UINT64* count) {
    if (!count) return E_POINTER;
    *count = 0;
    ComPtr<Surface> surface;
    HRESULT status = surface_for(swap, surface);
    if (FAILED(status)) return status;
    std::lock_guard lock(surface->mutex);
    *count = surface->present_count;
    return S_OK;
}

HRESULT WINAPI RevengeOwnsDevelopmentSurface(IUnknown* swap, IUnknown* queue) {
    if (!swap || !queue) return E_INVALIDARG;
    ComPtr<IDXGISwapChain3> typed;
    HRESULT status = swap->QueryInterface(IID_PPV_ARGS(&typed));
    if (FAILED(status)) return status;
    ComPtr<Surface> surface;
    status = surface_for(typed.Get(), surface);
    if (FAILED(status)) return status;
    ComPtr<IUnknown> owner;
    status = surface->queue.As(&owner);
    if (FAILED(status)) return status;
    return queue == owner.Get() ? S_OK : E_INVALIDARG;
}

HRESULT WINAPI RevengeInteropWaitDevelopmentFrame(IUnknown* swap, DWORD timeout, UINT64* token) {
    if (!swap) return E_INVALIDARG;
    ComPtr<IDXGISwapChain3> typed;
    HRESULT status = swap->QueryInterface(IID_PPV_ARGS(&typed));
    return FAILED(status) ? status : RevengeWaitDevelopmentFrame(typed.Get(), timeout, token);
}

HRESULT WINAPI RevengeInteropSubmitDevelopmentFrame(
    IUnknown* swap, IUnknown* plane, IUnknown* commands, IUnknown* allocator, UINT64 token) {
    if (!swap || !plane || !commands || !allocator) return E_INVALIDARG;
    ComPtr<IDXGISwapChain3> typed_swap;
    ComPtr<ID3D12Resource> typed_plane;
    ComPtr<ID3D12GraphicsCommandList> typed_commands;
    ComPtr<ID3D12CommandAllocator> typed_allocator;
    HRESULT status = swap->QueryInterface(IID_PPV_ARGS(&typed_swap));
    if (FAILED(status)) return status;
    status = plane->QueryInterface(IID_PPV_ARGS(&typed_plane));
    if (FAILED(status)) return status;
    status = commands->QueryInterface(IID_PPV_ARGS(&typed_commands));
    if (FAILED(status)) return status;
    status = allocator->QueryInterface(IID_PPV_ARGS(&typed_allocator));
    if (FAILED(status)) return status;
    return RevengeSubmitDevelopmentFrame(typed_swap.Get(), typed_plane.Get(), typed_commands.Get(),
        typed_allocator.Get(), token, 1, 0);
}

HRESULT WINAPI RevengeInteropPresentDevelopmentResource(IUnknown* swap, IUnknown* plane, UINT64 token, const RECT* crop) {
    if (!swap || !plane || !token) return E_INVALIDARG;
    ComPtr<IDXGISwapChain3> typed_swap;
    HRESULT status = swap->QueryInterface(IID_PPV_ARGS(&typed_swap));
    if (FAILED(status)) return status;
    ComPtr<ID3D12Resource> source;
    status = plane->QueryInterface(IID_PPV_ARGS(&source));
    if (FAILED(status)) return status;
    ComPtr<Surface> surface;
    status = surface_for(typed_swap.Get(), surface);
    if (FAILED(status)) return status;
    std::lock_guard lock(surface->mutex);
    if (surface->pending_token != token || typed_swap->GetCurrentBackBufferIndex() != surface->pending_index) {
        return DXGI_ERROR_INVALID_CALL;
    }
    ComPtr<ID3D12Device> source_device;
    status = source->GetDevice(IID_PPV_ARGS(&source_device));
    if (FAILED(status)) return status;
    if (source_device.Get() != surface->device.Get()) return E_INVALIDARG;
    ComPtr<ID3D12Resource> back_buffer;
    status = typed_swap->GetBuffer(surface->pending_index, IID_PPV_ARGS(&back_buffer));
    if (FAILED(status)) return status;
    const auto src = source->GetDesc();
    const auto dst = back_buffer->GetDesc();
    if (source.Get() == back_buffer.Get() || src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        src.DepthOrArraySize != 1 || src.MipLevels != 1 ||
        src.Format != dst.Format || src.SampleDesc.Count != 1 || src.SampleDesc.Quality != 0) return E_NOTIMPL;
    D3D12_BOX region{};
    if (crop) {
        if (crop->left < 0 || crop->top < 0 || crop->right <= crop->left || crop->bottom <= crop->top ||
            static_cast<UINT64>(crop->right) > src.Width || static_cast<UINT>(crop->bottom) > src.Height) return E_INVALIDARG;
        if (static_cast<UINT64>(crop->right - crop->left) != dst.Width ||
            static_cast<UINT>(crop->bottom - crop->top) != dst.Height) return E_NOTIMPL;
        region = {static_cast<UINT>(crop->left), static_cast<UINT>(crop->top), 0,
            static_cast<UINT>(crop->right), static_cast<UINT>(crop->bottom), 1};
    } else if (src.Width != dst.Width || src.Height != dst.Height) {
        return E_NOTIMPL;
    }

    // The frame-origin wait retired this slot before giving the caller a token.
    auto& copy = surface->present_copies[surface->pending_index];
    status = copy.begin(surface->device.Get());
    if (FAILED(status)) { copy = {}; return status; }
    auto* commands = copy.commands.Get();
    D3D12_RESOURCE_BARRIER transitions[2]{};
    transitions[0].Type = transitions[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    transitions[0].Transition = {source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    transitions[1].Transition = {back_buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST};
    commands->ResourceBarrier(2, transitions);
    D3D12_TEXTURE_COPY_LOCATION from{source.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION to{back_buffer.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    commands->CopyTextureRegion(&to, 0, 0, 0, &from, crop ? &region : nullptr);
    for (auto& entry : transitions) std::swap(entry.Transition.StateBefore, entry.Transition.StateAfter);
    commands->ResourceBarrier(2, transitions);
    status = commands->Close();
    if (FAILED(status)) { copy = {}; return status; }
    return submit_frame_locked(*surface.Get(), typed_swap.Get(), back_buffer.Get(), commands, copy.allocator.Get(), source.Get(), token, 1);
}

HRESULT WINAPI RevengeCaptureNextDevelopmentFrame(IDXGISwapChain3* swap) {
    ComPtr<Surface> surface;
    HRESULT status = surface_for(swap, surface);
    if (FAILED(status)) return status;
    std::lock_guard lock(surface->mutex);
    if (surface->capture || surface->capture_next) return DXGI_ERROR_INVALID_CALL;
    surface->capture_next = true;
    return S_OK;
}

HRESULT WINAPI RevengeReadDevelopmentPixels(IDXGISwapChain3* swap, UINT64* token,
                                             const POINT* points, UINT count, UINT32* bgra) {
    if (!token || !points || !count || !bgra) return E_INVALIDARG;
    *token = 0;
    ComPtr<Surface> surface;
    HRESULT status = surface_for(swap, surface);
    if (FAILED(status)) return status;
    std::lock_guard lock(surface->mutex);
    if (!surface->capture || !surface->capture->presented) return E_PENDING;
    auto& capture = *surface->capture;
    const auto& layout = capture.layout.Footprint;
    for (UINT index = 0; index < count; ++index) {
        const auto [x, y] = points[index];
        if (x < 0 || y < 0 || static_cast<UINT>(x) >= layout.Width || static_cast<UINT>(y) >= layout.Height) {
            return E_INVALIDARG;
        }
    }
    status = capture.wait(surface->queue.Get(), surface->device.Get());
    if (FAILED(status)) return status;
    const D3D12_RANGE read{0, static_cast<SIZE_T>(capture.bytes)};
    const D3D12_RANGE written{};
    void* data = nullptr;
    status = capture.readback->Map(0, &read, &data);
    if (FAILED(status)) return status;
    for (UINT index = 0; index < count; ++index) {
        const auto [x, y] = points[index];
        const auto offset = capture.layout.Offset + static_cast<size_t>(y) * layout.RowPitch + static_cast<size_t>(x) * 4;
        std::memcpy(&bgra[index], static_cast<const unsigned char*>(data) + offset, 4);
    }
    capture.readback->Unmap(0, &written);
    *token = capture.token;
    surface->capture.reset();
    return S_OK;
}
