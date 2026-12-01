#include "scarlett_fence.h"
#include "desktop_fence.h"

#include <d3d12_xs.h>
#include <atomic>
#include <new>
#include <vector>

namespace revenge::scarlett {
namespace {
struct ScarlettFence : ID3D12Fence {
    ScarlettFence(IGraphicsUnknown* device, desktop::Fence* fence);
    ~ScarlettFence() {
        desktop::destroy_fence(host);
        if (parent) parent->Release();
    }

    std::atomic<ULONG> references{1};
    IGraphicsUnknown* parent;
    desktop::Fence* host;
};

ULONG D3DAPI add_ref(IGraphicsUnknown* object) {
    return ++static_cast<ScarlettFence*>(object)->references;
}

ULONG D3DAPI release_ref(IGraphicsUnknown* object) {
    auto* fence = static_cast<ScarlettFence*>(object);
    ULONG remaining = --fence->references;
    if (!remaining) delete fence;
    return remaining;
}

HRESULT D3DAPI query(IGraphicsUnknown* object, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto* fence = static_cast<ScarlettFence*>(object);
    if (iid == __uuidof(ID3D12Fence)) *out = static_cast<ID3D12Fence*>(fence);
    else if (iid == __uuidof(ID3D12Pageable)) *out = static_cast<ID3D12Pageable*>(fence);
    else if (iid == __uuidof(ID3D12DeviceChild)) *out = static_cast<ID3D12DeviceChild*>(fence);
    else if (iid == __uuidof(ID3D12Object)) *out = static_cast<ID3D12Object*>(fence);
    else if (iid == __uuidof(IGraphicsUnknown)) *out = object;
    else return E_NOINTERFACE;
    add_ref(object);
    return S_OK;
}

HRESULT D3DAPI get_private_data(ID3D12Object* object, REFGUID key, UINT* size, void* data) {
    return desktop::get_private_data(static_cast<ScarlettFence*>(object)->host, key, size, data);
}
HRESULT D3DAPI set_private_data(ID3D12Object* object, REFGUID key, UINT size, const void* data) {
    return desktop::set_private_data(static_cast<ScarlettFence*>(object)->host, key, size, data);
}
HRESULT D3DAPI set_private_interface(ID3D12Object* object, REFGUID key, const IUnknown* data) {
    return desktop::set_private_interface(static_cast<ScarlettFence*>(object)->host, key, data);
}
HRESULT D3DAPI set_name(ID3D12Object* object, LPCWSTR name) {
    return desktop::set_name(static_cast<ScarlettFence*>(object)->host, name);
}
void D3DAPI get_device(ID3D12DeviceChild* object, REFIID iid, void** out) {
    if (!out) return;
    *out = nullptr;
    auto* parent = static_cast<ScarlettFence*>(object)->parent;
    if (parent) parent->QueryInterface(iid, out);
}
UINT64 D3DAPI native_value(ID3D12Fence* fence) {
    return desktop::completed_value(static_cast<ScarlettFence*>(fence)->host);
}
HRESULT D3DAPI native_completion(ID3D12Fence* fence, UINT64 value, HANDLE event) {
    return desktop::event_on_completion(static_cast<ScarlettFence*>(fence)->host, value, event);
}
HRESULT D3DAPI native_signal(ID3D12Fence* fence, UINT64 value) {
    return desktop::signal(static_cast<ScarlettFence*>(fence)->host, value);
}

D3D12Fence_Function_Table functions{
    {{{{query, add_ref, release_ref}, get_private_data, set_private_data, set_private_interface,
       set_name}, get_device}},
    native_value, native_completion, native_signal
};

ScarlettFence::ScarlettFence(IGraphicsUnknown* device, desktop::Fence* fence)
    : ID3D12Fence{}, parent(device), host(fence) {
    m_pFunction = &functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    m_DisableCollectiveRefCount = 1;
    if (parent) parent->AddRef();
}

}

desktop::Fence* native_fence(ID3D12Fence* fence) {
    const auto* dispatch = &functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    return fence && fence->m_pFunction == dispatch ? static_cast<ScarlettFence*>(fence)->host : nullptr;
}

HRESULT create_fence(desktop::Device* device, IGraphicsUnknown* parent, UINT64 initial_value, ID3D12Fence** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    desktop::Fence* fence = nullptr;
    HRESULT status = desktop::create_fence(device, initial_value, &fence);
    if (FAILED(status)) return status;
    *out = new (std::nothrow) ScarlettFence(parent, fence);
    if (*out) return S_OK;
    desktop::destroy_fence(fence);
    return E_OUTOFMEMORY;
}

void retain(ID3D12Fence* fence) { fence->AddRef(); }
void release(ID3D12Fence* fence) { fence->Release(); }
UINT64 completed_value(ID3D12Fence* fence) { return fence->GetCompletedValue(); }
HRESULT signal(ID3D12Fence* fence, UINT64 value) { return fence->Signal(value); }
HRESULT event_on_completion(ID3D12Fence* fence, UINT64 value, HANDLE event) {
    return fence->SetEventOnCompletion(value, event);
}

HRESULT event_on_multiple_fences(desktop::Device* device, ID3D12Fence* const* fences, const UINT64* values,
                                 UINT count, UINT flags, HANDLE event) {
    if (!fences || !values || !count || !event) return E_INVALIDARG;
    desktop::Fence* inline_fences[8]{};
    std::vector<desktop::Fence*> overflow;
    auto** native = inline_fences;
    if (count > ARRAYSIZE(inline_fences)) {
        try { overflow.resize(count); }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        native = overflow.data();
    }
    for (UINT i = 0; i < count; ++i) {
        native[i] = native_fence(fences[i]);
        if (!native[i]) return E_INVALIDARG;
    }
    return desktop::event_on_multiple_fences(device, native, values, count, flags, event);
}

HRESULT queue_wait(desktop::DirectQueue* queue, ID3D12Fence* fence, UINT64 value) {
    auto* host = native_fence(fence);
    return queue && host ? desktop::wait(queue, host, value) : E_INVALIDARG;
}
HRESULT queue_signal(desktop::DirectQueue* queue, ID3D12Fence* fence, UINT64 value) {
    auto* host = native_fence(fence);
    return queue && host ? desktop::signal(queue, host, value) : E_INVALIDARG;
}
}
