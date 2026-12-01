#include "scarlett_interop.h"
#include "interop.h"
#include "desktop_fence.h"
#include "scarlett_fence.h"

#include <d3d12_xs.h>
#include <dstorage_xs.h>
#include "../../directstorage/tracked_reads.h"
#include "pipeline_stream.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <type_traits>
#include <vector>
#include <wrl/client.h>

namespace {
using Microsoft::WRL::ComPtr;
namespace host = revenge::desktop;

[[noreturn]] void invalid_void_call() {
    OutputDebugStringA("Unsupported or invalid Scarlett graphics operation in the development provider\n");
    RaiseFailFastException(nullptr, nullptr, 0);
    std::abort();
}

template<class Function> struct Unsupported;
template<class R, class... A> struct Unsupported<R (D3DAPI*)(A...)> {
    static R D3DAPI call(A...) {
        if constexpr (std::is_same_v<R, HRESULT>) return E_NOTIMPL;
        invalid_void_call();
    }
};

struct DescriptorHeap;
struct Resource;
struct ResourceUse {
    std::shared_ptr<host::Fence> fence;
    UINT64 value = 0;
};
struct ResourcePlacement {
    size_t owners = 0;
    UINT64 next_owner = 0;
    std::atomic<bool> aliased{false};
    UINT64 submitted_owner = 0;
    bool needs_initialization = false;
    bool submitted_initialized = false;
    std::vector<ResourceUse> outstanding;
};
struct PendingLists {
    UINT64 value = 0;
    ComPtr<IGraphicsUnknown> first;
    std::vector<ComPtr<IGraphicsUnknown>> lists;
    std::vector<ResourceUse> resource_waits;
    std::unique_ptr<PendingLists> next;
};

struct RetiredLists {
    std::unique_ptr<PendingLists> head;
    ~RetiredLists() {
        while (head) {
            auto batch = std::move(head);
            head = std::move(batch->next);
        }
    }
};

struct Device : ID3D12Device3 {
    explicit Device(host::Device* native);
    ~Device() {
        if (origin_timer) CloseHandle(origin_timer);
        host::destroy_device(native);
    }
    host::Device* native;
    std::atomic<ULONG> references{1};
    std::mutex lock;
    std::mutex origin_wait;
    std::shared_mutex descriptors_lock;
    std::map<SIZE_T, DescriptorHeap*> descriptor_heaps;
    std::shared_mutex resources_lock;
    std::multimap<UINT64, Resource*> buffers;
    std::map<const void*, std::weak_ptr<ResourcePlacement>> placements;
    std::mutex resource_submit_lock;
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT address_limits{};
    HRESULT address_limits_status = E_FAIL;
    ComPtr<IUnknown> swap;
    ComPtr<IUnknown> surface_queue;
    bool interval_set = false;
    bool origin_scheduled = false;
    HANDLE origin_timer = nullptr;
    std::chrono::steady_clock::time_point next_origin{};
};

struct Queue : ID3D12CommandQueue {
    Queue(Device* device, host::DirectQueue* native, const D3D12_COMMAND_QUEUE_DESC& desc);
    ~Queue();
    void reap(RetiredLists& retired);
    HRESULT ensure_completion();
    Device* device;
    host::DirectQueue* native;
    D3D12_COMMAND_QUEUE_DESC desc;
    std::atomic<ULONG> references{1};
    std::mutex submit_lock;
    std::shared_ptr<host::Fence> completion;
    std::deque<std::unique_ptr<PendingLists>> pending;
    UINT64 next_value = 1;
};

struct SparseTiles {
    struct Slot {
        host::TileCoordinate tile{};
        UINT64 reusable_after = 0;
        bool mapped = false;
    };
    std::shared_ptr<host::Fence> queue_fence;
    ResourceUse last_use;
    std::vector<Slot> slots;
    UINT standard_mips = 0;
    UINT packed_tiles = 0;

    auto find(host::TileCoordinate wanted) {
        return std::find_if(slots.begin(), slots.end(), [=](const Slot& slot) {
            return slot.mapped && slot.tile.mip == wanted.mip && slot.tile.x == wanted.x && slot.tile.y == wanted.y;
        });
    }
};

void track_resource_wait(PendingLists& batch, const Queue& queue, const ResourceUse& use) {
    if (!use.fence || use.fence == queue.completion || host::completed_value(use.fence.get()) >= use.value) return;
    const auto found = std::find_if(batch.resource_waits.begin(), batch.resource_waits.end(), [&](const ResourceUse& queued) {
        return queued.fence == use.fence;
    });
    if (found == batch.resource_waits.end()) batch.resource_waits.push_back(use);
    else found->value = (std::max)(found->value, use.value);
}

HRESULT wait_resource_producers(Queue& queue, const PendingLists& batch) {
    for (const auto& use : batch.resource_waits) {
        const HRESULT status = host::wait(queue.native, use.fence.get(), use.value);
        if (FAILED(status)) return status;
    }
    return S_OK;
}

void prepare_placement_use(ResourcePlacement& placement, const Queue& queue, PendingLists& batch, bool ordered) {
    auto& outstanding = placement.outstanding;
    const auto finished = std::remove_if(outstanding.begin(), outstanding.end(), [](const ResourceUse& entry) {
        return host::completed_value(entry.fence.get()) >= entry.value;
    });
    outstanding.erase(finished, outstanding.end());
    if (ordered) {
        for (const auto& entry : outstanding) track_resource_wait(batch, queue, entry);
        outstanding.reserve(1);
    } else if (std::none_of(outstanding.begin(), outstanding.end(), [&](const ResourceUse& entry) {
        return entry.fence == queue.completion;
    })) {
        // A later alias must wait for all prior queues, including concurrent readers.
        outstanding.reserve(outstanding.size() + 1);
    }
}

void stamp_placement_use(ResourcePlacement& placement, const ResourceUse& submitted, UINT64 owner, bool initialized,
                         bool ordered) {
    auto& outstanding = placement.outstanding;
    if (ordered) outstanding.clear();
    const auto previous = std::find_if(outstanding.begin(), outstanding.end(),
        [&](const ResourceUse& entry) { return entry.fence == submitted.fence; });
    if (previous == outstanding.end()) outstanding.push_back(submitted);
    else *previous = submitted;
    placement.submitted_owner = owner;
    placement.submitted_initialized = initialized;
}

struct Resource : ID3D12Resource {
    Resource(Device* device, host::Resource* native, const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE heap);
    ~Resource() {
        host::destroy_resource(native);
        device->Release();
    }
    void unregister_address() {
        if (!registered_address && !placement) return;
        std::lock_guard lock(device->resources_lock);
        if (placement && !--placement->owners) {
            device->placements.erase(host::resource_placement(native));
        }
        if (registered_address) {
            const auto [first, after] = device->buffers.equal_range(registered_address);
            const auto own = std::find_if(first, after, [this](const auto& entry) { return entry.second == this; });
            device->buffers.erase(own);
        }
    }
    Device* device;
    host::Resource* native;
    D3D12_RESOURCE_DESC desc;
    D3D12_HEAP_TYPE heap;
    UINT64 registered_address = 0;
    UINT64 placement_owner = 0;
    std::shared_ptr<ResourcePlacement> placement;
    bool ray_scene = false;
    ComPtr<Resource> feedback_pair;
    UINT64 feedback_bytes = 0;
    std::unique_ptr<SparseTiles> sparse;
    std::atomic<ULONG> references{1};
};

struct ResourceHeap : ID3D12Heap {
    ResourceHeap(Device* device, host::PlacedHeap* native, const D3D12_HEAP_DESC& desc);
    ~ResourceHeap() { host::destroy_placed_heap(native); device->Release(); }
    Device* device;
    host::PlacedHeap* native;
    D3D12_HEAP_DESC desc;
    std::atomic<ULONG> references{1};
};
ResourceHeap* checked_heap(Device* device, IGraphicsUnknown* value);

// The view is produced inside the explicit source interop call. It represents
// one native back buffer and the already recorded host commands for that frame.
GraphicsUnknown_Function_Table plane_key{};
struct FramePlane : ID3D12Resource {
    FramePlane(IUnknown* plane, IUnknown* commands, IUnknown* allocator)
        : ID3D12Resource{}, plane(plane), commands(commands), allocator(allocator) {
        m_pFunction = &plane_key;
    }
    IUnknown* plane;
    IUnknown* commands;
    IUnknown* allocator;
};

HRESULT export_resource(Resource* resource, IUnknown** out) {
    if (resource->placement && resource->placement->aliased) return E_INVALIDARG;
    ComPtr<IUnknown> native;
    const HRESULT status = host::export_native_resource(resource->native, native.GetAddressOf());
    if (FAILED(status)) return status;
    // The native reservation now excludes new aliases. Check for one admitted during export.
    if (resource->placement && resource->placement->aliased) return E_INVALIDARG;
    *out = native.Detach();
    return S_OK;
}

template<class Object> ULONG D3DAPI retain(IGraphicsUnknown* value) {
    return ++static_cast<Object*>(value)->references;
}
template<class Object> ULONG D3DAPI release(IGraphicsUnknown* value) {
    auto* object = static_cast<Object*>(value);
    const ULONG remaining = --object->references;
    if (!remaining) {
        // Readers of an address registry must finish inspecting a zero-ref
        // object before its destructor can begin. They may never retain it.
        if constexpr (std::is_same_v<Object, Resource> || std::is_same_v<Object, DescriptorHeap>) {
            object->unregister_address();
        }
        delete object;
    }
    return remaining;
}
template<class Object, class... Interfaces> HRESULT D3DAPI query(IGraphicsUnknown* value, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto* object = static_cast<Object*>(value);
    if (!((iid == __uuidof(Interfaces) && (*out = static_cast<Interfaces*>(object))) || ...)) return E_NOINTERFACE;
    retain<Object>(value);
    return S_OK;
}

UINT D3DAPI get_node_count(ID3D12Device* device) { return host::node_count(static_cast<Device*>(device)->native); }
HRESULT D3DAPI removed_reason(ID3D12Device* device) { return host::removed_reason(static_cast<Device*>(device)->native); }

HRESULT D3DAPI check_graphics_feature(ID3D12Device* device, D3D12_FEATURE feature, void* data, UINT size) {
    if (feature == D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT) {
        auto* wrapper = static_cast<Device*>(device);
        if (!data || size != sizeof wrapper->address_limits) return E_INVALIDARG;
        if (SUCCEEDED(wrapper->address_limits_status)) {
            std::memcpy(data, &wrapper->address_limits, sizeof wrapper->address_limits);
        }
        return wrapper->address_limits_status;
    }
    if (feature == D3D12_FEATURE_D3D12_OPTIONS6) {
        if (!data || size != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS6)) return E_INVALIDARG;
        auto& options = *static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS6*>(data);
        options = {};
        if (host::per_draw_shading_rate_supported(static_cast<Device*>(device)->native)) {
            options.VariableShadingRateTier = D3D12_VARIABLE_SHADING_RATE_TIER_1;
        }
        return S_OK;
    }
    if (feature == D3D12_FEATURE_D3D12_OPTIONS7) {
        if (!data || size != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS7)) return E_INVALIDARG;
        auto& options = *static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS7*>(data);
        options = {};
        options.MeshShaderTier = static_cast<D3D12_MESH_SHADER_TIER>(host::mesh_shader_tier(static_cast<Device*>(device)->native));
        return S_OK;
    }
    if (feature != D3D12_FEATURE_D3D12_OPTIONS12) return E_NOTIMPL;
    if (!data || size != sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS12)) return E_INVALIDARG;
    auto& options = *static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS12*>(data);
    options = {};
    options.EnhancedBarriersSupported = host::enhanced_barriers_supported(static_cast<Device*>(device)->native);
    return S_OK;
}

HRESULT D3DAPI multiple_fence_event(ID3D12Device1* device, ID3D12Fence* const* fences, const UINT64* values,
    UINT count, D3D12_MULTIPLE_FENCE_WAIT_FLAGS flags, HANDLE event) {
    return revenge::scarlett::event_on_multiple_fences(static_cast<Device*>(device)->native, fences, values, count, flags, event);
}

HRESULT D3DAPI create_queue(ID3D12Device* device, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_INVALIDARG;
    if (iid != __uuidof(ID3D12CommandQueue)) return E_NOINTERFACE;
    if ((desc->Type != D3D12_COMMAND_LIST_TYPE_DIRECT && desc->Type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
         desc->Type != D3D12_COMMAND_LIST_TYPE_COPY) || desc->Flags != D3D12_COMMAND_QUEUE_FLAG_NONE) return E_NOTIMPL;
    auto* parent = static_cast<Device*>(device);
    host::DirectQueue* queue = nullptr;
    HRESULT status = host::create_queue(parent->native, desc->Type, desc->Priority, desc->NodeMask, &queue);
    if (FAILED(status)) return status;
    auto* wrapper = new (std::nothrow) Queue(parent, queue, *desc);
    if (!wrapper) { host::destroy_queue(queue); return E_OUTOFMEMORY; }
    *out = static_cast<ID3D12CommandQueue*>(wrapper);
    return S_OK;
}

HRESULT D3DAPI create_fence(ID3D12Device* device, UINT64 value, D3D12_FENCE_FLAGS flags, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12Fence)) return E_NOINTERFACE;
    if (flags != D3D12_FENCE_FLAG_NONE) return E_NOTIMPL;
    auto* parent = static_cast<Device*>(device);
    return revenge::scarlett::create_fence(parent->native, parent, value, reinterpret_cast<ID3D12Fence**>(out));
}

HRESULT register_resource(Resource* resource) {
    auto* device = resource->device;
    const auto identity = host::resource_placement(resource->native);
    const bool buffer = !resource->ray_scene && resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        resource->heap != D3D12_HEAP_TYPE_READBACK;
    if (!buffer && !identity) return S_OK;
    const UINT64 base = buffer ? host::resource_address(resource->native) : 0;
    const UINT64 bytes = resource->desc.Width;
    const UINT bits = device->address_limits.MaxGPUVirtualAddressBitsPerProcess;
    const UINT64 last_address = bits && bits < 64 ? (UINT64{1} << bits) - 1 : UINT64_MAX;
    if (buffer && (!base || !bytes || base > last_address || bytes - 1 > last_address - base)) return E_UNEXPECTED;
    try {
        std::lock_guard lock(device->resources_lock);
        const auto [first, after] = device->buffers.equal_range(base);
        if (buffer && after != device->buffers.end() && after->first - base < bytes) return E_INVALIDARG;
        if (buffer && first != device->buffers.begin()) {
            const auto previous = std::prev(first);
            if (base - previous->first < previous->second->desc.Width) return E_UNEXPECTED;
        }
        const auto existing = device->placements.find(identity);
        auto placement = existing != device->placements.end() ? existing->second.lock() : nullptr;
        const bool shared_address = buffer && first != after;
        if (shared_address && (!placement || first->second->placement != placement || first->second->desc.Width != bytes)) {
            return E_INVALIDARG;
        }
        const bool new_placement = identity && !placement;
        if (new_placement) {
            placement = std::make_shared<ResourcePlacement>();
            placement->needs_initialization = (resource->desc.Flags &
                (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
        }
        const auto inserted = buffer ? device->buffers.emplace_hint(after, base, resource) : device->buffers.end();
        if (new_placement) {
            try { device->placements.emplace(identity, placement); }
            catch (const std::bad_alloc&) {
                if (buffer) device->buffers.erase(inserted);
                throw;
            }
        }
        if (placement) {
            resource->placement_owner = ++placement->next_owner;
            if (++placement->owners > 1) placement->aliased = true;
        }
        resource->placement = std::move(placement);
        resource->registered_address = base;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

HRESULT wrap_resource(Device* device, host::Resource* native, const D3D12_RESOURCE_DESC& desc,
                      D3D12_HEAP_TYPE heap, void** out, bool ray_scene = false) {
    ComPtr<Resource> resource;
    resource.Attach(new (std::nothrow) Resource(device, native, desc, heap));
    if (!resource) { host::destroy_resource(native); return E_OUTOFMEMORY; }
    resource->ray_scene = ray_scene;
    const HRESULT status = register_resource(resource.Get());
    if (FAILED(status)) return status;
    *out = static_cast<ID3D12Resource*>(resource.Detach());
    return S_OK;
}

struct TextureFormat { host::ResourceKind kind; UINT block, bytes; };

TextureFormat texture_format(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: return {host::ResourceKind::Bgra8Texture, 1, 4};
    case DXGI_FORMAT_R8G8B8A8_UNORM: return {host::ResourceKind::Rgba8Texture, 1, 4};
    case DXGI_FORMAT_BC1_UNORM: return {host::ResourceKind::Bc1Texture, 4, 8};
    default: return {};
    }
}

bool portable_texture_layout(const D3D12_RESOURCE_DESC& desc) {
    const auto format = texture_format(desc.Format);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.Width < 1 || desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.Height < 1 || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.DepthOrArraySize < 1 || desc.DepthOrArraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION ||
        desc.MipLevels < 1 || desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality || desc.Alignment ||
        desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN || !format.block ||
        desc.Width % format.block || desc.Height % format.block ||
        (format.block > 1 && desc.Flags != D3D12_RESOURCE_FLAG_NONE)) return false;
    UINT levels = 1;
    for (auto edge = (std::max)(desc.Width, UINT64{desc.Height}); edge > 1; edge >>= 1) ++levels;
    return desc.MipLevels <= levels;
}

bool shader_texture_layout(const Resource& resource) {
    auto desc = resource.desc;
    if (resource.sparse) desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    return portable_texture_layout(desc);
}

bool is_storage_texture(const D3D12_RESOURCE_DESC& desc) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
        desc.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
}

UINT subresource_count(const D3D12_RESOURCE_DESC& desc) {
    return static_cast<UINT>(desc.MipLevels) * desc.DepthOrArraySize;
}

bool valid_color_clear(const D3D12_RESOURCE_DESC& desc, const D3D12_CLEAR_VALUE* clear) {
    if (!clear) return true;
    if (desc.Flags != D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || clear->Format != desc.Format) return false;
    for (const FLOAT channel : clear->Color) if (!(channel >= 0 && channel <= 1)) return false;
    return true;
}

bool portable_depth_target(const D3D12_RESOURCE_DESC& desc) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Format == DXGI_FORMAT_D32_FLOAT &&
        desc.Width > 0 && desc.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        desc.Height > 0 && desc.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        desc.MipLevels == 1 && desc.DepthOrArraySize == 1 && desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        desc.SampleDesc.Count == 1 && !desc.SampleDesc.Quality && !desc.Alignment &&
        desc.Flags == (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
}

bool valid_depth_clear(const D3D12_RESOURCE_DESC& desc, const D3D12_CLEAR_VALUE* clear) {
    return !clear || (clear->Format == desc.Format && !clear->DepthStencil.Stencil &&
        clear->DepthStencil.Depth >= 0 && clear->DepthStencil.Depth <= 1);
}

std::pair<UINT, UINT> texture_extent(const D3D12_RESOURCE_DESC& desc, UINT subresource) {
    const UINT mip = subresource % desc.MipLevels;
    const UINT width = (std::max)(1u, static_cast<UINT>(desc.Width) >> mip);
    const UINT height = (std::max)(1u, desc.Height >> mip);
    return {width, height};
}

D3D12_SUBRESOURCE_FOOTPRINT texture_level(const D3D12_RESOURCE_DESC& desc, UINT subresource) {
    const auto extent = texture_extent(desc, subresource);
    const auto format = texture_format(desc.Format);
    const auto block_mask = format.block - 1;
    const auto width = (extent.first + block_mask) & ~block_mask;
    const auto height = (extent.second + block_mask) & ~block_mask;
    constexpr UINT alignment = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const UINT pitch = ((width / format.block) * format.bytes + alignment - 1) & ~(alignment - 1);
    return {desc.Format, width, height, 1, pitch};
}

void D3DAPI copyable_footprints(ID3D12Device*, const D3D12_RESOURCE_DESC* desc, UINT first, UINT count,
    UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, UINT* rows, UINT64* row_sizes, UINT64* total) {
    if (total) *total = UINT64_MAX;
    if (!desc || !portable_texture_layout(*desc)) return;
    const auto subresources = subresource_count(*desc);
    if (first > subresources || count > subresources - first) return;
    const auto format = texture_format(desc->Format);
    constexpr UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const auto pack = [&](bool write) {
        UINT64 end = 0;
        for (UINT i = 0; i < count; ++i) {
            const auto level = texture_level(*desc, first + i);
            const auto offset = (end + alignment - 1) & ~(alignment - 1);
            const UINT row_size = (level.Width / format.block) * format.bytes;
            const UINT row_count = level.Height / format.block;
            end = offset + UINT64{level.RowPitch} * (row_count - 1) + row_size;
            if (write) {
                if (layouts) layouts[i] = {base + offset, level};
                if (rows) rows[i] = row_count;
                if (row_sizes) row_sizes[i] = row_size;
            }
        }
        return end;
    };
    const auto bytes = pack(false);
    if (bytes > UINT64_MAX - base) return;
    if (layouts || rows || row_sizes) pack(true);
    if (total) *total = bytes;
}

HRESULT D3DAPI create_resource(ID3D12Device* value, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS flags,
    const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!heap || !desc || !desc->Width || !desc->Height) return E_INVALIDARG;
    if (iid != __uuidof(ID3D12Resource)) return E_NOINTERFACE;
    if (flags != D3D12_HEAP_FLAG_NONE || heap->CreationNodeMask > 1 || heap->VisibleNodeMask > 1 ||
        heap->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN || heap->MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN ||
        desc->Alignment || !desc->DepthOrArraySize || !desc->MipLevels || desc->SampleDesc.Count != 1 ||
        desc->SampleDesc.Quality) return E_NOTIMPL;
    host::ResourceKind kind;
    host::ResourceState native_state = state == D3D12_RESOURCE_STATE_COPY_DEST ?
        host::ResourceState::CopyDest : host::ResourceState::Common;
    const bool default_state = state == D3D12_RESOURCE_STATE_COPY_DEST || state == D3D12_RESOURCE_STATE_COMMON;
    const bool render_target = desc->Flags == D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const bool depth_target = portable_depth_target(*desc);
    const bool storage_texture = is_storage_texture(*desc);
    if (depth_target) {
        if (heap->Type != D3D12_HEAP_TYPE_DEFAULT ||
            (state != D3D12_RESOURCE_STATE_COMMON && state != D3D12_RESOURCE_STATE_DEPTH_WRITE)) return E_NOTIMPL;
        if (!valid_depth_clear(*desc, clear)) return E_INVALIDARG;
        kind = host::ResourceKind::Depth32Texture;
        if (state == D3D12_RESOURCE_STATE_DEPTH_WRITE) native_state = host::ResourceState::DepthWrite;
    } else if (!valid_color_clear(*desc, clear)) {
        return E_INVALIDARG;
    } else if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && desc->Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR &&
        desc->Format == DXGI_FORMAT_UNKNOWN && desc->Height == 1 && desc->DepthOrArraySize == 1 && desc->MipLevels == 1) {
        if (desc->Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS && heap->Type == D3D12_HEAP_TYPE_DEFAULT &&
            (default_state || state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
            kind = host::ResourceKind::UnorderedBuffer;
            if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) native_state = host::ResourceState::UnorderedAccess;
        } else if (desc->Flags != D3D12_RESOURCE_FLAG_NONE) {
            return E_NOTIMPL;
        } else if (heap->Type == D3D12_HEAP_TYPE_UPLOAD && state == D3D12_RESOURCE_STATE_GENERIC_READ) {
            kind = host::ResourceKind::Upload;
            native_state = host::ResourceState::GenericRead;
        } else if (heap->Type == D3D12_HEAP_TYPE_READBACK && state == D3D12_RESOURCE_STATE_COPY_DEST) {
            kind = host::ResourceKind::Readback;
        } else if (heap->Type == D3D12_HEAP_TYPE_DEFAULT && default_state) {
            kind = host::ResourceKind::DefaultBuffer;
        } else return E_NOTIMPL;
    } else if (portable_texture_layout(*desc) &&
               heap->Type == D3D12_HEAP_TYPE_DEFAULT &&
               (default_state || (render_target && state == D3D12_RESOURCE_STATE_RENDER_TARGET) ||
                (storage_texture && state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) &&
               (render_target || storage_texture || desc->Flags == D3D12_RESOURCE_FLAG_NONE)) {
        kind = storage_texture ? host::ResourceKind::Rgba8StorageTexture : texture_format(desc->Format).kind;
        if (state == D3D12_RESOURCE_STATE_RENDER_TARGET) native_state = host::ResourceState::RenderTarget;
        if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) native_state = host::ResourceState::UnorderedAccess;
    } else return E_NOTIMPL;
    auto* device = static_cast<Device*>(value);
    host::Resource* native = nullptr;
    const HRESULT status = host::create_resource(device->native, kind, desc->Width, desc->Height, native_state, render_target,
        &native, clear && !depth_target ? clear->Color : nullptr, nullptr, desc->MipLevels, desc->DepthOrArraySize,
        clear && depth_target ? &clear->DepthStencil.Depth : nullptr);
    return FAILED(status) ? status : wrap_resource(device, native, *desc, heap->Type, out);
}

HRESULT D3DAPI resource_map(ID3D12Resource* value, UINT subresource, const D3D12_RANGE* range, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto* resource = static_cast<Resource*>(value);
    if (subresource || (range && (range->Begin > range->End || range->End > resource->desc.Width))) return E_INVALIDARG;
    if (resource->heap == D3D12_HEAP_TYPE_DEFAULT) return E_NOTIMPL;
    const SIZE_T bytes[]{range ? range->Begin : 0, range ? range->End : 0};
    return host::map_resource(resource->native, range ? bytes : nullptr, out);
}

void D3DAPI resource_unmap(ID3D12Resource* value, UINT subresource, const D3D12_RANGE* range) {
    auto* resource = static_cast<Resource*>(value);
    if (subresource || resource->heap == D3D12_HEAP_TYPE_DEFAULT ||
        (range && (range->Begin > range->End || range->End > resource->desc.Width))) {
        return Unsupported<decltype(D3D12Resource_Function_Table::Unmap)>::call(value, subresource, range);
    }
    const SIZE_T bytes[]{range ? range->Begin : 0, range ? range->End : 0};
    host::unmap_resource(resource->native, range ? bytes : nullptr);
}

void D3DAPI resource_desc(ID3D12Resource* value, D3D12_RESOURCE_DESC* out) { *out = static_cast<Resource*>(value)->desc; }
UINT64 D3DAPI resource_address(ID3D12Resource* value) { return host::resource_address(static_cast<Resource*>(value)->native); }

bool is_resource(IGraphicsUnknown* value);
IUnknown* resident_descriptors(Device* device, IGraphicsUnknown* value);
HRESULT residency_operation(Device* device, UINT count, ID3D12Pageable* const* objects,
                            bool resident, const D3D12_RESIDENCY_PRIORITY* priorities,
                            host::Fence* fence = nullptr, UINT flags = 0, UINT64 value = 0) {
    if (!count || !objects) return E_INVALIDARG;
    try {
        std::vector<host::ResidentAllocation> native;
        native.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            const UINT priority = priorities ? static_cast<UINT>(priorities[i]) : 0;
            if (auto* heap = checked_heap(device, objects[i])) {
                native.push_back({nullptr, heap->native, priority});
                continue;
            }
            if (auto* descriptors = resident_descriptors(device, objects[i])) {
                native.push_back({nullptr, nullptr, priority, descriptors});
                continue;
            }
            if (!is_resource(objects[i])) return E_INVALIDARG;
            auto* object = static_cast<Resource*>(objects[i]);
            if (object->device != device || object->heap != D3D12_HEAP_TYPE_DEFAULT) return E_INVALIDARG;
            if (object->sparse) return E_NOTIMPL; // Residency belongs to its queue-owned physical heap.
            native.push_back({object->native, nullptr, priority});
        }
        if (fence) return host::enqueue_residency(device->native, flags, count, native.data(), fence, value);
        return priorities ? host::set_residency_priority(device->native, count, native.data()) :
            host::change_residency(device->native, count, native.data(), resident);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

template<bool Resident> HRESULT D3DAPI residency(ID3D12Device* value, UINT count, ID3D12Pageable* const* objects) {
    return residency_operation(static_cast<Device*>(value), count, objects, Resident, nullptr);
}

HRESULT D3DAPI set_residency_priority(ID3D12Device1* value, UINT count, ID3D12Pageable* const* objects,
                                    const D3D12_RESIDENCY_PRIORITY* priorities) {
    if (!priorities) return E_INVALIDARG;
    return residency_operation(static_cast<Device*>(value), count, objects, false, priorities);
}

HRESULT D3DAPI enqueue_residency(ID3D12Device3* value, D3D12_RESIDENCY_FLAGS flags, UINT count,
                                 ID3D12Pageable* const* objects, ID3D12Fence* fence, UINT64 signal) {
    if (flags != D3D12_RESIDENCY_FLAG_NONE && flags != D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET) return E_NOTIMPL;
    auto* native = revenge::scarlett::native_fence(fence);
    if (!native) return E_INVALIDARG;
    return residency_operation(static_cast<Device*>(value), count, objects, true, nullptr, native, flags, signal);
}

template<class T>
HRESULT D3DAPI open_existing_heap(ID3D12Device3*, T, REFIID, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    return E_NOTIMPL;
}

HRESULT D3DAPI set_interval(ID3D12Device* device, IDXGIOutput* output, UINT length, UINT period,
                            D3D12XBOX_FRAME_INTERVAL_FLAGS flags) {
    if (output || length != D3D12XBOX_FRAME_INTERVAL_60_HZ || period != 1 ||
        flags != D3D12XBOX_FRAME_INTERVAL_FLAG_NONE) return E_NOTIMPL;
    auto* state = static_cast<Device*>(device);
    std::lock_guard lock(state->lock);
    if (!state->swap) return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
    if (!state->origin_timer) {
        constexpr DWORD access = TIMER_MODIFY_STATE | SYNCHRONIZE;
        state->origin_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, access);
        if (!state->origin_timer && GetLastError() == ERROR_INVALID_PARAMETER) {
            state->origin_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, access);
        }
        if (!state->origin_timer) return HRESULT_FROM_WIN32(GetLastError());
    }
    state->interval_set = true;
    return S_OK;
}

HRESULT D3DAPI schedule_origin(ID3D12Device* device, D3D12XBOX_FRAME_EVENT_TYPE type, UINT offset,
    D3D12XBOX_SCHEDULE_FRAME_OBJECT_LIST* events, D3D12XBOX_SCHEDULE_FRAME_EVENT_FLAGS flags) {
    if (type != D3D12XBOX_FRAME_EVENT_ORIGIN || offset != 0 || events ||
        flags != D3D12XBOX_SCHEDULE_FRAME_EVENT_FLAG_NONE) return E_NOTIMPL;
    auto* state = static_cast<Device*>(device);
    std::lock_guard lock(state->lock);
    if (!state->interval_set) return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
    state->origin_scheduled = true;
    return S_OK;
}

HRESULT D3DAPI wait_origin(ID3D12Device* device, D3D12XBOX_FRAME_EVENT_TYPE type, UINT timeout,
    D3D12XBOX_WAIT_FRAME_OBJECT_LIST* events, D3D12XBOX_WAIT_FRAME_EVENT_FLAGS flags, UINT64* token) {
    if (!token) return E_POINTER;
    *token = D3D12XBOX_FRAME_PIPELINE_TOKEN_NULL;
    if (type != D3D12XBOX_FRAME_EVENT_ORIGIN || events || flags != D3D12XBOX_WAIT_FRAME_EVENT_FLAG_NONE) return E_NOTIMPL;
    auto* state = static_cast<Device*>(device);
    std::lock_guard single_wait(state->origin_wait);
    ComPtr<IUnknown> swap;
    using Clock = std::chrono::steady_clock;
    using TimerTick = std::chrono::duration<LONGLONG, std::ratio<1, 10000000>>;
    constexpr auto interval = std::chrono::microseconds(D3D12XBOX_FRAME_INTERVAL_60_HZ);
    const auto start = Clock::now();
    Clock::time_point earliest;
    HANDLE timer;
    {
        std::lock_guard lock(state->lock);
        if (!state->origin_scheduled) return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
        swap = state->swap;
        earliest = state->next_origin;
        timer = state->origin_timer;
    }
    for (auto now = start; now < earliest; now = Clock::now()) {
        if (timeout != INFINITE && earliest - start > std::chrono::milliseconds(timeout)) {
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        LARGE_INTEGER due{};
        due.QuadPart = -std::chrono::ceil<TimerTick>(earliest - now).count();
        if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) return HRESULT_FROM_WIN32(GetLastError());
        const auto elapsed = std::chrono::ceil<std::chrono::milliseconds>(now - start).count();
        const DWORD remaining = timeout == INFINITE ? INFINITE : elapsed >= timeout ? 0 : timeout - static_cast<DWORD>(elapsed);
        const DWORD result = WaitForSingleObject(timer, remaining);
        if (result == WAIT_TIMEOUT) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        if (result != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(GetLastError());
    }
    if (timeout != INFINITE) {
        const auto elapsed = std::chrono::ceil<std::chrono::milliseconds>(Clock::now() - start).count();
        timeout = elapsed >= timeout ? 0 : timeout - static_cast<DWORD>(elapsed);
    }
    const HRESULT status = RevengeInteropWaitDevelopmentFrame(swap.Get(), timeout, token);
    if (status == S_OK) {
        std::lock_guard lock(state->lock);
        const auto now = Clock::now();
        const auto scheduled = earliest + interval;
        state->next_origin = scheduled > now ? scheduled : now + interval;
    }
    return status;
}

template<class Child> void D3DAPI child_device(ID3D12DeviceChild* value, REFIID iid, void** out) {
    static_cast<Child*>(value)->device->QueryInterface(iid, out);
}
void D3DAPI queue_desc(ID3D12CommandQueue* value, D3D12_COMMAND_QUEUE_DESC* out) {
    *out = static_cast<Queue*>(value)->desc;
}
HRESULT D3DAPI queue_signal(ID3D12CommandQueue* value, ID3D12Fence* fence, UINT64 count) {
    auto* queue = static_cast<Queue*>(value);
    RetiredLists retired;
    std::lock_guard lock(queue->submit_lock);
    queue->reap(retired);
    return revenge::scarlett::queue_signal(queue->native, fence, count);
}
HRESULT D3DAPI queue_wait(ID3D12CommandQueue* value, ID3D12Fence* fence, UINT64 count) {
    auto* queue = static_cast<Queue*>(value);
    RetiredLists retired;
    std::lock_guard lock(queue->submit_lock);
    queue->reap(retired);
    return revenge::scarlett::queue_wait(queue->native, fence, count);
}
HRESULT D3DAPI timestamp(ID3D12CommandQueue* value, UINT64* frequency) {
    return host::timestamp_frequency(static_cast<Queue*>(value)->native, frequency);
}
HRESULT D3DAPI calibration(ID3D12CommandQueue* value, UINT64* gpu, UINT64* cpu) {
    return host::clock_calibration(static_cast<Queue*>(value)->native, gpu, cpu);
}

HRESULT present_placement(Queue& queue, Resource* resource, IUnknown* swap, UINT64 token, const RECT* crop) {
    auto& placement = *resource->placement;
    ComPtr<IUnknown> native;
    HRESULT status = host::native_resource(resource->native, native.GetAddressOf());
    if (FAILED(status)) return status;
    std::unique_lock lock(queue.device->resource_submit_lock);
    const bool ordered = placement.aliased;
    if (ordered && (resource->placement_owner != placement.submitted_owner ||
        (placement.needs_initialization && !placement.submitted_initialized))) return E_INVALIDARG;
    status = queue.ensure_completion();
    if (FAILED(status)) return status;
    if (host::completed_value(queue.completion.get()) == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (queue.next_value == UINT64_MAX) return E_UNEXPECTED;
    try {
        auto batch = std::make_unique<PendingLists>();
        batch->value = queue.next_value;
        batch->first = resource;
        prepare_placement_use(placement, queue, *batch, ordered);
        queue.pending.push_back(std::move(batch));
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    status = wait_resource_producers(queue, *queue.pending.back());
    if (FAILED(status)) {
        queue.pending.pop_back();
        return status;
    }
    const ResourceUse submitted{queue.completion, queue.next_value++};
    const bool initialized = resource->placement_owner == placement.submitted_owner && placement.submitted_initialized;
    stamp_placement_use(placement, submitted, resource->placement_owner, initialized, ordered);
    // Publish the fence before Present so other queues can enqueue their waits without blocking on DXGI.
    lock.unlock();
    const HRESULT presented = RevengeInteropPresentDevelopmentResource(swap, native.Get(), token, crop);
    status = host::signal(queue.native, queue.completion.get(), submitted.value);
    if (FAILED(status) && SUCCEEDED(host::removed_reason(queue.device->native))) invalid_void_call();
    if (FAILED(presented)) return presented;
    return FAILED(status) ? status : presented;
}

HRESULT D3DAPI present_x(ID3D12CommandQueue* value, UINT count, const D3D12XBOX_PRESENT_PLANE_PARAMETERS* planes,
                        const D3D12XBOX_PRESENT_PARAMETERS* options) {
    auto* queue = static_cast<Queue*>(value);
    if (queue->desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || count != 1) return E_NOTIMPL;
    if (!planes || !planes->Token || planes->ResourceCount != 1 || !planes->ppResources || !*planes->ppResources) {
        return E_INVALIDARG;
    }
    if (planes->pDestPlacementBase || planes->ExtendedDescCount || planes->pExtendedDescs ||
        planes->ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ||
        planes->Flags != D3D12XBOX_PRESENT_PLANE_FLAG_NONE ||
        planes->ScaleFilter != D3D12XBOX_PRESENT_PLANE_SCALE_FILTER_DEFAULT) return E_NOTIMPL;
    if (options && (options->ImmediateThresholdPercent != 0 || options->ViewCount > 1 || options->ExtendedDescCount ||
        options->pExtendedDescs || options->Flags != D3D12XBOX_PRESENT_FLAG_NONE)) return E_NOTIMPL;
    auto* plane = *planes->ppResources;
    Resource* resource = nullptr;
    if (plane->m_pFunction == &plane_key) {
        if (planes->pSrcViewRects) return E_NOTIMPL;
    } else {
        if (!is_resource(plane)) return E_NOTIMPL;
        resource = static_cast<Resource*>(plane);
        if (resource->device != queue->device || resource->heap != D3D12_HEAP_TYPE_DEFAULT) return E_INVALIDARG;
        const auto& desc = resource->desc;
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
            desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality != 0) return E_NOTIMPL;
        if (const auto* crop = planes->pSrcViewRects; crop &&
            (crop->left < 0 || crop->top < 0 || crop->right <= crop->left || crop->bottom <= crop->top ||
             static_cast<UINT64>(crop->right) > desc.Width || static_cast<UINT>(crop->bottom) > desc.Height)) return E_INVALIDARG;
    }

    ComPtr<IUnknown> native;
    HRESULT status = host::queue_interface(queue->native, IID_PPV_ARGS(&native));
    if (FAILED(status)) return status;
    ComPtr<IUnknown> swap;
    {
        std::lock_guard lock(queue->device->lock);
        if (!queue->device->origin_scheduled || queue->device->surface_queue.Get() != native.Get()) {
            return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
        }
        swap = queue->device->swap;
    }
    RetiredLists retired;
    std::lock_guard submission_lock(queue->submit_lock);
    queue->reap(retired);
    if (resource) {
        if (resource->placement) {
            return present_placement(*queue, resource, swap.Get(), planes->Token, planes->pSrcViewRects);
        }
        ComPtr<IUnknown> native_resource;
        status = host::native_resource(resource->native, native_resource.GetAddressOf());
        if (FAILED(status)) return status;
        return RevengeInteropPresentDevelopmentResource(swap.Get(), native_resource.Get(), planes->Token, planes->pSrcViewRects);
    }
    auto* frame = static_cast<FramePlane*>(plane);
    return RevengeInteropSubmitDevelopmentFrame(swap.Get(), frame->plane, frame->commands, frame->allocator, planes->Token);
}

#include "scarlett_guarded_tables.inc"
#include "scarlett_pipeline.inc"
#include "scarlett_heap.inc"
#include "scarlett_commands.inc"

D3D12Resource_Function_Table resource_functions = [] {
    D3D12Resource_Function_Table table{};
    guard_resource(table);
    auto& child = table.PageableFunction.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<Resource, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12Resource>,
        retain<Resource>, release<Resource>};
    child.GetDevice = child_device<Resource>;
    table.Map = resource_map;
    table.Unmap = resource_unmap;
    table.GetDesc = resource_desc;
    table.GetGPUVirtualAddress = resource_address;
    return table;
}();

bool is_resource(IGraphicsUnknown* value) {
    return value && value->m_pFunction == &resource_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
}

D3D12Device_Function_Table base_device_functions() {
    D3D12Device_Function_Table table{};
    guard_device(table);
    guard_object(table.ObjectFunction);
    table.ObjectFunction.UnknownFunction = {
        query<Device, IGraphicsUnknown, ID3D12Object, ID3D12Device, ID3D12Device1, ID3D12Device2, ID3D12Device3>,
        retain<Device>, release<Device>};
    table.GetNodeCount = get_node_count;
    table.CheckFeatureSupport = check_graphics_feature;
    table.CreateCommandQueue = create_queue;
    table.CreateFence = create_fence;
    table.CreateCommandAllocator = create_allocator;
    table.CreateCommandList = create_commands;
    table.CreateCommandListX = create_commands_x;
    table.CreateDescriptorHeap = create_descriptor_heap;
    table.GetDescriptorHandleIncrementSize = descriptor_stride;
    table.CreateRenderTargetView = create_rtv;
    table.CreateDepthStencilView = create_dsv;
    table.CreateUnorderedAccessView = create_uav;
    table.CreateConstantBufferView = create_cbv;
    table.CopyDescriptors = copy_descriptors;
    table.CopyDescriptorsSimple = copy_descriptors_simple;
    table.CreateShaderResourceView = create_srv;
    table.CreateCommandSignature = create_command_signature;
    table.CreateSampler = create_sampler;
    table.CreateRootSignature = create_root_signature;
    table.CreateGraphicsPipelineState = create_graphics_pso;
    table.CreateComputePipelineState = create_compute_pso;
    table.CreateGraphicsPipelineStateX = create_graphics_pso_x;
    table.CreateComputePipelineStateX = create_compute_pso_x;
    table.CreateCommittedResource = create_resource;
    table.GetCopyableFootprints = copyable_footprints;
    table.CreateHeap = create_heap;
    table.CreatePlacedResource = create_placed_resource;
    table.GetResourceAllocationInfo = allocation_info;
    table.MakeResident = residency<true>;
    table.Evict = residency<false>;
    table.GetDeviceRemovedReason = removed_reason;
    table.SetFrameIntervalX = set_interval;
    table.ScheduleFrameEventX = schedule_origin;
    table.WaitFrameEventX = wait_origin;
    return table;
}

D3D12Device3_Function_Table device3_functions = [] {
    D3D12Device3_Function_Table table{};
    auto& version2 = table.DeviceFunction;
    auto& version1 = version2.DeviceFunction;
    version1.DeviceFunction = base_device_functions();
    version1.CreatePipelineLibrary = Unsupported<decltype(version1.CreatePipelineLibrary)>::call;
    version1.SetEventOnMultipleFenceCompletion = multiple_fence_event;
    version1.SetResidencyPriority = set_residency_priority;
    version2.CreatePipelineState = create_mesh_pipeline;
    table.OpenExistingHeapFromAddress = open_existing_heap<const void*>;
    table.OpenExistingHeapFromFileMapping = open_existing_heap<HANDLE>;
    table.EnqueueMakeResident = enqueue_residency;
    return table;
}();
auto& device_functions = device3_functions.DeviceFunction.DeviceFunction.DeviceFunction;

D3D12CommandQueue_Function_Table queue_functions = [] {
    D3D12CommandQueue_Function_Table table{};
    guard_queue(table);
    auto& child = table.PageableFunction.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<Queue, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12CommandQueue>,
        retain<Queue>, release<Queue>};
    child.GetDevice = child_device<Queue>;
    table.GetDesc = queue_desc;
    table.Signal = queue_signal;
    table.Wait = queue_wait;
    table.GetTimestampFrequency = timestamp;
    table.GetClockCalibration = calibration;
    table.ExecuteCommandLists = execute_commands;
    table.PresentX = present_x;
    return table;
}();

Device::Device(host::Device* native) : ID3D12Device3{}, native(native) {
    m_pFunction = &device_functions.ObjectFunction.UnknownFunction;
    m_DisableCollectiveRefCount = 1;
    // SDK CBV creation and descriptor copies must dispatch through the host table.
    m_OutOfLineFlags = OutOfLineFlags_Common;
    address_limits_status = host::gpu_virtual_address_limits(native, address_limits.MaxGPUVirtualAddressBitsPerResource,
        address_limits.MaxGPUVirtualAddressBitsPerProcess);
}
Resource::Resource(Device* device, host::Resource* native, const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE heap)
    : ID3D12Resource{}, device(device), native(native), desc(desc), heap(heap) {
    m_pFunction = &resource_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    m_DisableCollectiveRefCount = 1;
    device->AddRef();
}
Queue::Queue(Device* device, host::DirectQueue* native, const D3D12_COMMAND_QUEUE_DESC& desc)
    : ID3D12CommandQueue{}, device(device), native(native), desc(desc) {
    m_pFunction = &queue_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    m_DisableCollectiveRefCount = 1;
    device->AddRef();
}
}

#include "scarlett_texture_upload.inc"

HRESULT D3DAPI D3D12XboxCreateDevice(IGraphicsUnknown* adapter, const D3D12XBOX_CREATE_DEVICE_PARAMETERS* params,
                                    REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!params || params->Version != D3D12_SDK_VERSION) return E_INVALIDARG;
    if (iid != __uuidof(ID3D12Device)) return E_NOINTERFACE;
    // Native Windows D3D12 already provides promotion and decay from COMMON.
    constexpr UINT common_state = D3D12XBOX_PROCESS_DEBUG_FLAG_ENABLE_COMMON_STATE_PROMOTION;
    if (adapter || (params->ProcessDebugFlags & ~common_state) || params->CreateDeviceFlags || params->pOffchipTessellationBuffer ||
        params->pDXRStackBuffer || params->DXRStackBufferOverrideSizeBytes || params->AutoHDRPaperWhiteLevelNits ||
        params->DisableAutomaticDPBBBreakBatchEvents || params->DisableAutomaticCommandSegmentChaining ||
        params->DisableGeometryShaderAllocations || params->DisableTessellationShaderAllocations || params->DisableDXR ||
        params->GraphicsCommandQueueRingSizeBytes != D3D12XBOX_DEFAULT_SIZE_BYTES ||
        params->GraphicsScratchMemorySizeBytes != D3D12XBOX_DEFAULT_SIZE_BYTES ||
        params->ComputeScratchMemorySizeBytes != D3D12XBOX_DEFAULT_SIZE_BYTES ||
        params->AmplificationShaderIndirectArgsBufferSize != D3D12XBOX_DEFAULT_SIZE_BYTES ||
        params->AmplificationShaderPayloadBufferSize != D3D12XBOX_DEFAULT_SIZE_BYTES) return E_NOTIMPL;
    host::Device* native = nullptr;
    HRESULT status = host::create_device(&native);
    if (FAILED(status)) return status;
    auto* wrapped = new (std::nothrow) Device(native);
    if (!wrapped) { host::destroy_device(native); return E_OUTOFMEMORY; }
    *out = static_cast<ID3D12Device*>(wrapped);
    return S_OK;
}

HRESULT WINAPI RevengeGetScarlettNativeDevice(ID3D12Device* device, IUnknown** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!device || device->m_pFunction != &device_functions.ObjectFunction.UnknownFunction) return E_INVALIDARG;
    return host::device_interface(static_cast<Device*>(device)->native, IID_PPV_ARGS(out));
}
HRESULT WINAPI RevengeGetScarlettNativeQueue(ID3D12CommandQueue* queue, IUnknown** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!queue || queue->m_pFunction != &queue_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction) {
        return E_INVALIDARG;
    }
    return host::queue_interface(static_cast<Queue*>(queue)->native, IID_PPV_ARGS(out));
}
HRESULT WINAPI RevengeGetScarlettNativeResource(ID3D12Resource* resource, IUnknown** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!is_resource(resource)) return E_INVALIDARG;
    return export_resource(static_cast<Resource*>(resource), out);
}

HRESULT WINAPI RevengeQueryScarlettInlineRayQuery(ID3D12Device* device, BOOL* supported) {
    if (!supported) return E_POINTER;
    *supported = FALSE;
    if (!device || device->m_pFunction != &device_functions.ObjectFunction.UnknownFunction) return E_INVALIDARG;
    *supported = host::inline_ray_query_supported(static_cast<Device*>(device)->native);
    return S_OK;
}

static HRESULT record_triangle_scene(ID3D12GraphicsCommandList* value, ID3D12Resource* previous, UINT64 first_vertex,
    UINT vertices, UINT stride, UINT64 first_index, UINT index_count, UINT index_size,
    const host::RayInstance* transforms, UINT instance_count, bool updatable, ID3D12Resource** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!is_commands(value)) return E_INVALIDARG;
    if (first_vertex ? (vertices < 3 || (!first_index && vertices % 3) || vertices > 3 * 65535 ||
        stride < 12 || stride > 2048 || stride % 4 || first_vertex % 4) : (!previous || vertices || stride)) return E_INVALIDARG;
    auto* list = static_cast<Commands*>(value);
    if (list->closed || list->type == D3D12_COMMAND_LIST_TYPE_COPY) return E_INVALIDARG;
    if (FAILED(list->recorded)) return list->recorded;
    if (!host::inline_ray_query_supported(list->device->native)) return E_NOTIMPL;
    Resource* source = nullptr;
    if (previous) {
        if (!is_resource(previous)) return E_INVALIDARG;
        source = static_cast<Resource*>(previous);
        if (!source->ray_scene || source->device != list->device) return E_INVALIDARG;
    }
    if (first_vertex) {
        const auto input = buffer_at_address(list->device, first_vertex, (vertices - 1) * stride + 12, list);
        if (!input || !list->keep(input.Get())) return input ? list->recorded : E_INVALIDARG;
    }
    if (first_index) {
        const auto input = buffer_at_address(list->device, first_index, index_count * index_size, list);
        if (!input || !list->keep(input.Get())) return input ? list->recorded : E_INVALIDARG;
    }
    if (source && !list->keep(source)) return list->recorded;
    ComPtr<IUnknown> scratch, instances;
    host::Resource* native = nullptr;
    UINT64 bytes = 0;
    HRESULT status = host::build_triangle_scene(list->device->native, list->native.Get(), source ? source->native : nullptr,
        first_vertex, vertices, stride, first_index, index_count, index_size, transforms, instance_count,
        updatable, list->ray_scratch.Get(), &native, bytes,
        scratch.GetAddressOf(), instances.GetAddressOf());
    if (FAILED(status)) return status;
    D3D12_RESOURCE_DESC shape{};
    shape.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    shape.Width = bytes;
    shape.Height = shape.DepthOrArraySize = shape.MipLevels = shape.SampleDesc.Count = 1;
    shape.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    shape.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* wrapped = nullptr;
    status = wrap_resource(list->device, native, shape, D3D12_HEAP_TYPE_DEFAULT, &wrapped, true);
    if (FAILED(status)) return list->recorded = status;
    ComPtr<Resource> scene;
    scene.Attach(static_cast<Resource*>(wrapped));
    try {
        if (list->ray_scratch && list->ray_scratch.Get() != scratch.Get()) {
            list->host_scratch.push_back(std::move(list->ray_scratch));
        }
        list->ray_scratch = std::move(scratch);
        list->host_scratch.push_back(std::move(instances));
    } catch (const std::bad_alloc&) { return list->recorded = E_OUTOFMEMORY; }
    if (!list->keep(scene.Get())) return list->recorded;
    *out = scene.Detach();
    return S_OK;
}

static constexpr host::RayInstance identity_ray_instance{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}, 0, 0xff};

HRESULT WINAPI RevengeRecordScarlettTriangleScene(ID3D12GraphicsCommandList* list, UINT64 first_vertex,
    UINT vertices, UINT stride, ID3D12Resource** out) {
    return record_triangle_scene(list, nullptr, first_vertex, vertices, stride, 0, 0, 0, &identity_ray_instance, 1, false, out);
}

HRESULT WINAPI RevengeRecordScarlettIndexedTriangleScene(ID3D12GraphicsCommandList* list, UINT64 first_vertex,
    UINT vertices, UINT stride, UINT64 first_index, UINT indices, UINT index_size, ID3D12Resource** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!first_index || !indices || indices % 3 || indices > 3 * 65535 ||
        (index_size != 2 && index_size != 4) || first_index % index_size) return E_INVALIDARG;
    return record_triangle_scene(list, nullptr, first_vertex, vertices, stride,
        first_index, indices, index_size, &identity_ray_instance, 1, false, out);
}

HRESULT WINAPI RevengeRecordScarlettDynamicTriangleScene(ID3D12GraphicsCommandList* list, ID3D12Resource* previous,
    UINT64 first_vertex, UINT vertices, UINT stride, const RevengeRayInstance* instances, UINT count, ID3D12Resource** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    std::array<host::RayInstance, 32> native{};
    if (!instances || !count || count > native.size()) return E_INVALIDARG;
    for (UINT i = 0; i < count; ++i) {
        const auto& entry = instances[i];
        if (entry.id > 0xffffff || entry.mask > 0xff) return E_INVALIDARG;
        for (const auto& row : entry.transform) {
            for (float value : row) if (!std::isfinite(value)) return E_INVALIDARG;
        }
        const auto& m = entry.transform;
        const double a = m[0][0], b = m[0][1], c = m[0][2];
        const double d = m[1][0], e = m[1][1], f = m[1][2];
        const double g = m[2][0], h = m[2][1], k = m[2][2];
        if (a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g) == 0) return E_INVALIDARG;
        std::memcpy(native[i].transform, entry.transform, sizeof entry.transform);
        native[i].id = entry.id;
        native[i].mask = entry.mask;
    }
    return record_triangle_scene(list, previous, first_vertex, vertices, stride, 0, 0, 0, native.data(), count, true, out);
}

HRESULT WINAPI RevengeCreateScarlettRaySceneSrv(ID3D12Device* value, ID3D12Resource* scene, SIZE_T descriptor) {
    if (!value || value->m_pFunction != &device_functions.ObjectFunction.UnknownFunction || !is_resource(scene))
        return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    auto* resource = static_cast<Resource*>(scene);
    if (!resource->ray_scene || resource->device != device) return E_INVALIDARG;
    SIZE_T slot = 0;
    const auto heap = find_descriptor(device, descriptor, slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!heap) return E_INVALIDARG;
    std::unique_lock lock(heap->slots_lock);
    if (heap->readers) return E_FAIL;
    host::create_ray_scene_srv(device->native, resource->native, descriptor);
    heap->slots[slot] = {ComPtr<Resource>(resource), DescriptorKind::RaySceneSrv};
    return S_OK;
}

HRESULT WINAPI RevengeQueryScarlettMinMipFeedback(ID3D12Device* value, BOOL* supported) {
    if (!supported) return E_POINTER;
    *supported = FALSE;
    if (!value || value->m_pFunction != &device_functions.ObjectFunction.UnknownFunction) return E_INVALIDARG;
    *supported = host::min_mip_feedback_supported(static_cast<Device*>(value)->native);
    return S_OK;
}

HRESULT WINAPI RevengeCreateScarlettMinMipFeedback(ID3D12Device* value, ID3D12Resource* texture, UINT region,
    ID3D12Resource** out, UINT64* decoded_bytes) {
    if (!out || !decoded_bytes) return E_POINTER;
    *out = nullptr;
    *decoded_bytes = 0;
    if (!value || value->m_pFunction != &device_functions.ObjectFunction.UnknownFunction || !is_resource(texture))
        return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    auto* paired = static_cast<Resource*>(texture);
    auto shape = paired->desc;
    if (paired->device != device || !shader_texture_layout(*paired) || shape.DepthOrArraySize != 1 ||
        shape.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE || region < 4 || (region & (region - 1)) ||
        region > shape.Width / 2 || region > shape.Height / 2) return E_INVALIDARG;
    if (!host::min_mip_feedback_supported(device->native)) return E_NOTIMPL;
    host::Resource* native = nullptr;
    HRESULT status = host::create_min_mip_feedback(device->native, paired->native, region, &native);
    if (FAILED(status)) return status;
    shape.Alignment = 0;
    shape.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    shape.Format = DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
    shape.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* wrapped = nullptr;
    status = wrap_resource(device, native, shape, D3D12_HEAP_TYPE_DEFAULT, &wrapped);
    if (FAILED(status)) return status;
    auto* map = static_cast<Resource*>(wrapped);
    map->feedback_pair = paired;
    map->feedback_bytes = ((shape.Width + region - 1) / region) * ((shape.Height + region - 1) / region);
    *decoded_bytes = map->feedback_bytes;
    *out = map;
    return S_OK;
}

HRESULT WINAPI RevengeCreateScarlettFeedbackUav(ID3D12Device* value, ID3D12Resource* map, SIZE_T descriptor) {
    if (!value || value->m_pFunction != &device_functions.ObjectFunction.UnknownFunction || !is_resource(map))
        return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    auto* feedback = static_cast<Resource*>(map);
    if (feedback->device != device || !feedback->feedback_pair) return E_INVALIDARG;
    SIZE_T slot = 0;
    const auto heap = find_descriptor(device, descriptor, slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!heap) return E_INVALIDARG;
    std::unique_lock lock(heap->slots_lock);
    if (heap->readers) return E_FAIL;
    const HRESULT status = host::create_feedback_uav(device->native, feedback->feedback_pair->native, feedback->native, descriptor);
    if (SUCCEEDED(status)) heap->slots[slot] = {ComPtr<Resource>(feedback), DescriptorKind::FeedbackUav};
    return status;
}

HRESULT WINAPI RevengeClearScarlettFeedback(ID3D12GraphicsCommandList* value, SIZE_T descriptor) {
    if (!is_commands(value)) return E_INVALIDARG;
    auto* list = static_cast<Commands*>(value);
    if (list->closed || list->type == D3D12_COMMAND_LIST_TYPE_COPY || !list->active_heap) return E_INVALIDARG;
    if (FAILED(list->recorded)) return list->recorded;
    const auto* heap = list->active_heap;
    if (descriptor < heap->start) return E_INVALIDARG;
    const SIZE_T offset = descriptor - heap->start;
    const SIZE_T slot = offset / heap->stride;
    if (offset % heap->stride || slot >= heap->slots.size() || heap->slots[slot].kind != DescriptorKind::FeedbackUav)
        return E_INVALIDARG;
    auto* feedback = heap->slots[slot].resource.Get();
    if (!list->keep(feedback)) return list->recorded;
    ComPtr<IUnknown> cpu;
    const HRESULT status = host::clear_feedback(list->device->native, list->native.Get(), feedback->feedback_pair->native,
        feedback->native, heap->gpu_start + offset, cpu.GetAddressOf());
    if (FAILED(status)) return status;
    try { list->host_scratch.push_back(std::move(cpu)); }
    catch (const std::bad_alloc&) { return list->recorded = E_OUTOFMEMORY; }
    return S_OK;
}

HRESULT WINAPI RevengeDecodeScarlettMinMipFeedback(ID3D12GraphicsCommandList* value, ID3D12Resource* map,
    ID3D12Resource* output) {
    if (!is_commands(value) || !is_resource(map) || !is_resource(output)) return E_INVALIDARG;
    auto* list = static_cast<Commands*>(value);
    auto* feedback = static_cast<Resource*>(map);
    auto* destination = static_cast<Resource*>(output);
    if (list->closed || list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || !feedback->feedback_pair ||
        feedback->device != list->device || destination->device != list->device || destination->ray_scene ||
        destination->heap != D3D12_HEAP_TYPE_DEFAULT || destination->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        destination->desc.Width < feedback->feedback_bytes) return E_INVALIDARG;
    if (FAILED(list->recorded) || !list->keep(feedback) || !list->keep(destination)) return list->recorded;
    return host::decode_min_mip_feedback(list->native.Get(), feedback->native, destination->native);
}

HRESULT WINAPI RevengeQueryScarlettSparseTexture(ID3D12Device* value, BOOL* supported) {
    if (!supported) return E_POINTER;
    *supported = FALSE;
    if (!value || value->m_pFunction != &device_functions.ObjectFunction.UnknownFunction) return E_INVALIDARG;
    *supported = host::sparse_texture_supported(static_cast<Device*>(value)->native);
    return S_OK;
}

static Queue* sparse_owner(ID3D12CommandQueue* value) {
    if (!value || value->m_pFunction != &queue_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction)
        return nullptr;
    auto* queue = static_cast<Queue*>(value);
    return queue->desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT ? queue : nullptr;
}

HRESULT WINAPI RevengeCreateScarlettSparseTexture(ID3D12CommandQueue* value, UINT width, UINT height, UINT16 mips,
    UINT format, UINT capacity, RevengeSparseLayout* layout, ID3D12Resource** out) {
    if (!layout || !out) return E_POINTER;
    *layout = {};
    *out = nullptr;
    auto* queue = sparse_owner(value);
    if (!queue || !capacity || capacity > 128 || (format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM))
        return E_INVALIDARG;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = mips;
    desc.DepthOrArraySize = desc.SampleDesc.Count = 1;
    desc.Format = static_cast<DXGI_FORMAT>(format);
    if (!portable_texture_layout(desc)) return E_INVALIDARG;
    desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    try {
        auto sparse = std::make_unique<SparseTiles>();
        sparse->slots.resize(capacity);
        {
            std::lock_guard lock(queue->submit_lock);
            const HRESULT status = queue->ensure_completion();
            if (FAILED(status)) return status;
            sparse->queue_fence = queue->completion;
        }
        host::SparseLayout actual{};
        host::Resource* native = nullptr;
        HRESULT status = host::create_sparse_texture(queue->device->native, texture_format(desc.Format).kind,
            width, height, mips, capacity, actual, &native);
        if (FAILED(status)) return status;
        void* wrapped = nullptr;
        status = wrap_resource(queue->device, native, desc, D3D12_HEAP_TYPE_DEFAULT, &wrapped);
        if (FAILED(status)) return status;
        auto* resource = static_cast<Resource*>(wrapped);
        sparse->standard_mips = actual.standard_mips;
        sparse->packed_tiles = actual.packed_tiles;
        resource->sparse = std::move(sparse);
        *layout = {actual.width, actual.height, actual.standard_mips, actual.packed_tiles};
        *out = resource;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

static HRESULT set_sparse_mapping(ID3D12CommandQueue* value, ID3D12Resource* texture, host::TileCoordinate tile,
    bool packed, BOOL mapped, UINT* physical_slot) {
    if (!physical_slot) return E_POINTER;
    *physical_slot = UINT_MAX;
    auto* queue = sparse_owner(value);
    if (!queue || !is_resource(texture)) return E_INVALIDARG;
    auto* resource = static_cast<Resource*>(texture);
    auto* sparse = resource->sparse.get();
    if (!sparse || resource->device != queue->device) return E_INVALIDARG;
    UINT count = 1;
    if (packed) {
        count = sparse->packed_tiles;
        if (!count) return E_NOTIMPL;
        tile = {sparse->standard_mips, 0, 0};
    } else if (!host::valid_sparse_tile(resource->native, tile)) {
        return E_INVALIDARG;
    }
    RetiredLists retired;
    std::lock_guard lock(queue->submit_lock);
    if (sparse->queue_fence != queue->completion) return E_INVALIDARG;
    std::lock_guard sparse_lock(queue->device->resource_submit_lock);
    const UINT64 completed = host::completed_value(queue->completion.get());
    if (completed == UINT64_MAX) {
        const HRESULT removed = host::removed_reason(queue->device->native);
        return FAILED(removed) ? removed : E_FAIL;
    }
    queue->reap(retired);
    auto slot = sparse->find(tile);
    if (mapped && slot != sparse->slots.end()) {
        *physical_slot = static_cast<UINT>(slot - sparse->slots.begin());
        return S_FALSE;
    }
    if (!mapped && slot == sparse->slots.end()) return S_FALSE;
    if (mapped) {
        const auto free_range = [&](UINT64 retired_through) {
            return std::search_n(sparse->slots.begin(), sparse->slots.end(), count, retired_through,
                [](const auto& candidate, UINT64 fence) { return !candidate.mapped && candidate.reusable_after <= fence; });
        };
        slot = free_range(completed);
        if (slot == sparse->slots.end()) {
            const bool pending = free_range(UINT64_MAX) != sparse->slots.end();
            return pending ? HRESULT_FROM_WIN32(ERROR_BUSY) : E_OUTOFMEMORY;
        }
    }
    if (queue->next_value == UINT64_MAX) return E_FAIL;
    if (mapped) {
        const HRESULT status = host::ensure_sparse_backing(queue->device->native, resource->native);
        if (FAILED(status)) return status;
    }
    try {
        auto batch = std::make_unique<PendingLists>();
        batch->value = queue->next_value;
        batch->first = resource;
        track_resource_wait(*batch, *queue, sparse->last_use);
        queue->pending.push_back(std::move(batch));
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    HRESULT status = wait_resource_producers(*queue, *queue->pending.back());
    if (FAILED(status)) {
        queue->pending.pop_back();
        return status;
    }
    const UINT index = static_cast<UINT>(slot - sparse->slots.begin());
    const UINT64 fence = queue->next_value++;
    host::update_sparse_mapping(queue->native, resource->native, tile, count, index, mapped != FALSE);
    std::fill_n(slot, count, SparseTiles::Slot{tile, mapped ? 0 : fence, mapped != FALSE});
    sparse->last_use = {queue->completion, fence};
    status = host::signal(queue->native, queue->completion.get(), fence);
    if (SUCCEEDED(status)) *physical_slot = index;
    return status;
}

HRESULT WINAPI RevengeSetScarlettSparseTile(ID3D12CommandQueue* value, ID3D12Resource* texture, UINT mip, UINT x, UINT y,
    BOOL mapped, UINT* physical_slot) {
    return set_sparse_mapping(value, texture, {mip, x, y}, false, mapped, physical_slot);
}

HRESULT WINAPI RevengeSetScarlettSparseMipTail(ID3D12CommandQueue* value, ID3D12Resource* texture, BOOL mapped,
    UINT* first_physical_slot) {
    return set_sparse_mapping(value, texture, {}, true, mapped, first_physical_slot);
}

HRESULT WINAPI RevengeTrimScarlettSparseBacking(ID3D12CommandQueue* value, ID3D12Resource* texture) {
    auto* queue = sparse_owner(value);
    if (!queue || !is_resource(texture)) return E_INVALIDARG;
    auto* resource = static_cast<Resource*>(texture);
    auto* sparse = resource->sparse.get();
    if (!sparse || resource->device != queue->device) return E_INVALIDARG;
    RetiredLists retired;
    ComPtr<IUnknown> backing;
    {
        std::lock_guard lock(queue->submit_lock);
        if (sparse->queue_fence != queue->completion) return E_INVALIDARG;
        std::lock_guard sparse_lock(queue->device->resource_submit_lock);
        const UINT64 completed = host::completed_value(queue->completion.get());
        if (completed == UINT64_MAX) return E_FAIL;
        queue->reap(retired);
        for (const auto& slot : sparse->slots) {
            if (slot.mapped) return S_FALSE;
            if (slot.reusable_after > completed) return HRESULT_FROM_WIN32(ERROR_BUSY);
        }
        backing.Attach(host::detach_sparse_backing(resource->native));
    }
    return backing ? S_OK : S_FALSE;
}

HRESULT WINAPI RevengeCopyScarlettSparseTile(ID3D12GraphicsCommandList* value, ID3D12Resource* texture, UINT mip,
    UINT x, UINT y, ID3D12Resource* linear, UINT64 offset, BOOL upload) {
    if (!is_commands(value) || !is_resource(texture) || !is_resource(linear)) return E_INVALIDARG;
    auto* list = static_cast<Commands*>(value);
    auto* resource = static_cast<Resource*>(texture);
    auto* buffer = static_cast<Resource*>(linear);
    const host::TileCoordinate tile{mip, x, y};
    constexpr UINT64 bytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (list->closed || list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || !resource->sparse ||
        resource->device != list->device || buffer->device != list->device ||
        buffer->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || buffer->heap !=
        (upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK) || offset % bytes || offset > buffer->desc.Width ||
        bytes > buffer->desc.Width - offset || !host::valid_sparse_tile(resource->native, tile)) return E_INVALIDARG;
    if (FAILED(list->recorded) || !list->keep(buffer)) return list->recorded;
    if (upload ? !list->require_sparse_mapping(resource, tile) : !list->keep(resource)) return list->recorded;
    return list->recorded = host::copy_sparse_tile(list->native.Get(), resource->native, tile, buffer->native, offset, upload != FALSE);
}
HRESULT WINAPI RevengeCreateScarlettDynamicUpload(ID3D12Device* value, UINT64 bytes,
    ID3D12Resource** out, BOOL* gpu_upload) {
    if (!out || !gpu_upload) return E_POINTER;
    *out = nullptr;
    *gpu_upload = FALSE;
    if (!value || !bytes || value->m_pFunction != &device_functions.ObjectFunction.UnknownFunction) {
        return E_INVALIDARG;
    }
    auto* device = static_cast<Device*>(value);
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    host::Resource* native = nullptr;
    BOOL used_local = FALSE;
    HRESULT status = host::create_resource(device->native, host::ResourceKind::Upload, bytes, 1,
        host::ResourceState::GenericRead, false, &native, nullptr, &used_local);
    if (FAILED(status)) return status;
    void* wrapped = nullptr;
    status = wrap_resource(device, native, desc, D3D12_HEAP_TYPE_UPLOAD, &wrapped);
    if (SUCCEEDED(status)) {
        *out = static_cast<ID3D12Resource*>(wrapped);
        *gpu_upload = used_local;
    }
    return status;
}
HRESULT WINAPI RevengeCreateScarlettTransientTextureHeap(ID3D12Device* value, const D3D12_HEAP_DESC* desc,
    ID3D12Heap** out, BOOL* reused) {
    if (desc && desc->Flags == D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES) {
        return RevengeCreateScarlettTransientHeap(value, desc, out, reused);
    }
    if (!out || !reused) return E_POINTER;
    *out = nullptr;
    *reused = FALSE;
    return E_INVALIDARG;
}
HRESULT WINAPI RevengeCreateScarlettTransientHeap(ID3D12Device* value, const D3D12_HEAP_DESC* desc,
    ID3D12Heap** out, BOOL* reused) {
    if (!out || !reused) return E_POINTER;
    *out = nullptr;
    *reused = FALSE;
    if (!value || value->m_pFunction != &device_functions.ObjectFunction.UnknownFunction) return E_INVALIDARG;
    return create_heap_internal(value, desc, __uuidof(ID3D12Heap), reinterpret_cast<void**>(out), reused);
}
HRESULT WINAPI RevengeGetScarlettPipelineCacheStats(ID3D12Device* value, RevengePipelineCacheStats* out) {
    if (!out) return E_POINTER;
    *out = {};
    if (!value || value->m_pFunction != &device_functions.ObjectFunction.UnknownFunction) return E_INVALIDARG;
    const auto stats = host::pipeline_cache_stats(static_cast<Device*>(value)->native);
    *out = {stats.hits, stats.misses, stats.writes, stats.native_rejections};
    return S_OK;
}
HRESULT WINAPI RevengeGetScarlettMemory(ID3D12CommandQueue* value, RevengeGraphicsMemorySnapshot* out) {
    if (!out) return E_POINTER;
    *out = {};
    if (!value || value->m_pFunction != &queue_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction) {
        return E_INVALIDARG;
    }
    auto* queue = static_cast<Queue*>(value);
    UINT64 queued_batches = 0;
    {
        RetiredLists retired;
        std::lock_guard guard(queue->submit_lock);
        queue->reap(retired);
        queued_batches = queue->pending.size();
    }
    host::memory_snapshot(queue->device->native, *out);
    out->queued_batches = queued_batches;
    return S_OK;
}
HRESULT WINAPI RevengeTrimScarlettMemory(ID3D12CommandQueue* value) {
    if (!value || value->m_pFunction != &queue_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction) {
        return E_INVALIDARG;
    }
    auto* queue = static_cast<Queue*>(value);
    host::trim_memory(queue->device->native);
    return S_OK;
}
HRESULT WINAPI RevengeSetScarlettIdleMemoryLimit(ID3D12CommandQueue* value, UINT64 bytes) {
    if (!value || value->m_pFunction != &queue_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction) {
        return E_INVALIDARG;
    }
    host::set_idle_memory_limit(static_cast<Queue*>(value)->device->native, bytes);
    return S_OK;
}
HRESULT WINAPI RevengeAttachScarlettDevelopmentSurface(ID3D12CommandQueue* value, IUnknown* swap) {
    ComPtr<IUnknown> native;
    HRESULT status = RevengeGetScarlettNativeQueue(value, &native);
    if (FAILED(status)) return status;
    status = RevengeOwnsDevelopmentSurface(swap, native.Get());
    if (FAILED(status)) return status;
    auto* device = static_cast<Queue*>(value)->device;
    std::lock_guard lock(device->lock);
    if (device->swap) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    device->swap = swap;
    device->surface_queue = std::move(native);
    return S_OK;
}
HRESULT WINAPI RevengeSubmitScarlettDevelopmentFrame(ID3D12CommandQueue* value, IUnknown* plane,
    IUnknown* commands, IUnknown* allocator, UINT64 token) {
    if (!value || value->m_pFunction != &queue_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction ||
        !plane || !commands || !allocator || !token) return E_INVALIDARG;
    FramePlane view(plane, commands, allocator);
    ID3D12Resource* resource = &view;
    D3D12XBOX_PRESENT_PLANE_PARAMETERS params{};
    params.Token = token;
    params.ResourceCount = 1;
    params.ppResources = &resource;
    return value->PresentX(1, &params, nullptr);
}
