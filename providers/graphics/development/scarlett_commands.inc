// The SDK-facing command objects share Device and Resource ownership with the
// factory. Only the host translation unit dereferences Windows D3D12 objects.
struct WorkStamp {
    std::shared_ptr<host::Fence> fence;
    UINT64 value = 0;
    bool complete() const { return !fence || host::completed_value(fence.get()) >= value; }
};

struct Allocator : ID3D12CommandAllocator {
    Allocator(Device* owner, D3D12_COMMAND_LIST_TYPE type);
    ~Allocator() { device->Release(); }
    Device* device;
    D3D12_COMMAND_LIST_TYPE type;
    ComPtr<IUnknown> native;
    std::atomic<ULONG> references{1};
    UINT64 generation = 0;
    bool recording = false;
    WorkStamp work;
};

struct Commands : ID3D12GraphicsCommandList7 {
    enum class PlacementAccess { Data, State, Initialize };
    struct PlacementUse {
        ResourcePlacement* placement;
        Resource* active = nullptr;
        UINT64 required_owner = 0;
        bool requires_initialized_owner = false;
        bool initialized = false;
        bool used_before_initialization = false;
    };

    explicit Commands(Allocator* source);
    ~Commands();
    void discard_bindings();

    bool outside_render_pass() {
        if (!render_pass) return true;
        recorded = E_INVALIDARG;
        return false;
    }

    bool render_pass = false;
    std::array<Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1> pass_attachments{};
    Resource* graphics_shader_resource = nullptr;

    bool pass_has_attachment(const Resource* resource) const {
        return render_pass && resource &&
            std::find(pass_attachments.begin(), pass_attachments.end(), resource) != pass_attachments.end();
    }

    bool pass_reads_attachment() const {
        return graphics_table_set && pass_has_attachment(graphics_shader_resource);
    }

    bool keep(IGraphicsUnknown* object) {
        if (!objects.empty() && objects.back().Get() == object) return true;
        try { objects.emplace_back(object); }
        catch (const std::bad_alloc&) { recorded = E_OUTOFMEMORY; return false; }
        return true;
    }

    Resource* active_placement(const ResourcePlacement* placement) const {
        const auto use = std::find_if(placement_uses.begin(), placement_uses.end(),
            [placement](const auto& entry) { return entry.placement == placement; });
        return use == placement_uses.end() ? nullptr : use->active;
    }

    PlacementUse* placement_use(ResourcePlacement* placement) {
        const auto use = std::find_if(placement_uses.begin(), placement_uses.end(),
            [placement](const auto& entry) { return entry.placement == placement; });
        if (use != placement_uses.end()) return &*use;
        try { return &placement_uses.emplace_back(PlacementUse{placement}); }
        catch (const std::bad_alloc&) {
            recorded = E_OUTOFMEMORY;
            return nullptr;
        }
    }

    bool track_placement(Resource* resource, PlacementAccess access) {
        if (!resource->placement) return true;
        auto* use = placement_use(resource->placement.get());
        if (!use) return false;
        if ((use->active && use->active != resource) ||
            (!use->active && use->required_owner && use->required_owner != resource->placement_owner)) {
            recorded = E_INVALIDARG;
            return false;
        }
        if (!use->active) use->required_owner = resource->placement_owner;
        if (!resource->placement->needs_initialization) return true;
        if (access == PlacementAccess::Initialize) use->initialized = true;
        if (access == PlacementAccess::Data && !use->initialized) {
            if (!use->active) {
                use->requires_initialized_owner = true;
            } else {
                use->used_before_initialization = true;
                if (resource->placement->aliased) {
                    recorded = E_INVALIDARG;
                    return false;
                }
            }
        }
        return true;
    }

    bool activate_placement(Resource* resource, Resource* before) {
        const auto& placement = resource->placement;
        if (before && (before == resource || before->placement != placement)) {
            recorded = E_INVALIDARG;
            return false;
        }
        if (before && !keep(before, PlacementAccess::State)) return false;
        auto* use = placement_use(placement.get());
        if (!use) return false;
        use->active = resource;
        use->initialized = false;
        if (placement->aliased) {
            // Tables may still refer to the outgoing resource.
            compute_table_set = graphics_table_set = false;
            if (resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) rtv_formats = {};
            if (resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) dsv_format = DXGI_FORMAT_UNKNOWN;
            if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                graphics_cbv_remaining = compute_cbv_remaining = 0;
                vertex_size[0] = vertex_size[1] = vertex_stride[0] = vertex_stride[1] = index_count = 0;
            }
        }
        return keep(static_cast<IGraphicsUnknown*>(resource));
    }

    bool keep(Resource* resource, PlacementAccess access = PlacementAccess::Data) {
        if (!track_placement(resource, access)) return false;
        auto* sparse = resource->feedback_pair ? resource->feedback_pair->sparse.get() : resource->sparse.get();
        if (sparse && std::find(sparse_resources.begin(), sparse_resources.end(), sparse) == sparse_resources.end()) {
            if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
                recorded = E_INVALIDARG;
                return false;
            }
            try { sparse_resources.push_back(sparse); }
            catch (const std::bad_alloc&) { recorded = E_OUTOFMEMORY; return false; }
        }
        return keep(static_cast<IGraphicsUnknown*>(resource));
    }

    bool require_sparse_mapping(Resource* resource, host::TileCoordinate tile) {
        if (!keep(resource)) return false;
        try { sparse_mappings.push_back({resource, tile}); }
        catch (const std::bad_alloc&) { recorded = E_OUTOFMEMORY; return false; }
        return true;
    }

    Device* device;
    D3D12_COMMAND_LIST_TYPE type;
    ComPtr<Allocator> allocator;
    ComPtr<IUnknown> native;
    ComPtr<IUnknown> enhanced;
    std::vector<ComPtr<IGraphicsUnknown>> objects;
    std::vector<ComPtr<IUnknown>> host_scratch;
    // Each build returns this buffer to COMMON. Reset waits for the last submitted recording.
    ComPtr<IUnknown> ray_scratch;
    std::vector<SparseTiles*> sparse_resources;
    struct SparseMapping { Resource* texture; host::TileCoordinate tile; };
    std::vector<SparseMapping> sparse_mappings;
    std::vector<PlacementUse> placement_uses;
    std::vector<DescriptorHeap*> shader_heaps;
    Pipeline* pipeline = nullptr;
    RootSignature* graphics_root = nullptr;
    RootSignature* compute_root = nullptr;
    UINT64 graphics_cbv_remaining = 0, compute_cbv_remaining = 0;
    DescriptorHeap* active_heap = nullptr;
    DescriptorHeap* active_samplers = nullptr;
    decltype(Pipeline::formats) rtv_formats{};
    DXGI_FORMAT dsv_format = DXGI_FORMAT_UNKNOWN;
    UINT vertex_size[2]{}, vertex_stride[2]{}, index_count = 0;
    bool viewport_set = false, scissor_set = false, topology_set = false;
    bool compute_table_set = false, graphics_table_set = false;
    bool compute_constant_set = false;
    bool sampler_table_set = false;
    std::atomic<ULONG> references{1};
    WorkStamp work;
    UINT64 generation;
    HRESULT recorded = S_OK;
    bool closed = false;
};

enum class DescriptorKind { Empty, RenderTarget, DepthStencil, StructuredUav, StructuredSrv, TextureSrv, TextureUav, Sampler,
    RaySceneSrv, FeedbackUav, ConstantBuffer };
struct DescriptorSlot {
    ComPtr<Resource> resource;
    DescriptorKind kind = DescriptorKind::Empty;
    bool full_texture_srv = false;
    UINT cbv_bytes = 0;
};

struct DescriptorHeap : ID3D12DescriptorHeap {
    DescriptorHeap(Device* owner, const D3D12_DESCRIPTOR_HEAP_DESC& desc);
    ~DescriptorHeap() { device->Release(); }
    void unregister_address() {
        if (!registered) return;
        std::lock_guard lock(device->descriptors_lock);
        device->descriptor_heaps.erase(start);
    }
    Device* device;
    D3D12_DESCRIPTOR_HEAP_DESC desc;
    ComPtr<IUnknown> native;
    SIZE_T start = 0;
    UINT64 gpu_start = 0;
    UINT stride = 0;
    std::shared_mutex slots_lock;
    std::vector<DescriptorSlot> slots;
    std::atomic<ULONG> references{1};
    std::atomic<UINT> readers{0};
    bool registered = false;
};

Commands::~Commands() {
    if (!closed) allocator->recording = false;
    discard_bindings();
}

void Commands::discard_bindings() {
    placement_uses.clear();
    for (auto* heap : shader_heaps) --heap->readers;
    shader_heaps.clear();
    active_heap = nullptr;
    active_samplers = nullptr;
    pipeline = nullptr;
    graphics_root = compute_root = nullptr;
    graphics_shader_resource = nullptr;
    pass_attachments = {};
    graphics_cbv_remaining = compute_cbv_remaining = 0;
    rtv_formats = {};
    dsv_format = DXGI_FORMAT_UNKNOWN;
    vertex_size[0] = vertex_size[1] = vertex_stride[0] = vertex_stride[1] = index_count = 0;
    viewport_set = scissor_set = topology_set = compute_table_set = graphics_table_set = false;
    compute_constant_set = false;
    sampler_table_set = false;
}

bool is_allocator(IGraphicsUnknown* value);
bool is_commands(IGraphicsUnknown* value);

bool command_type(D3D12_COMMAND_LIST_TYPE type) {
    return type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE ||
           type == D3D12_COMMAND_LIST_TYPE_COPY;
}

HRESULT D3DAPI create_allocator(ID3D12Device* value, D3D12_COMMAND_LIST_TYPE type, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12CommandAllocator)) return E_NOINTERFACE;
    if (!command_type(type)) return E_NOTIMPL;
    ComPtr<Allocator> object;
    object.Attach(new (std::nothrow) Allocator(static_cast<Device*>(value), type));
    if (!object) return E_OUTOFMEMORY;
    HRESULT status = host::create_allocator(object->device->native, type, &object->native);
    if (FAILED(status)) return status;
    *out = static_cast<ID3D12CommandAllocator*>(object.Detach());
    return S_OK;
}

HRESULT D3DAPI allocator_reset(ID3D12CommandAllocator* value) {
    auto* allocator = static_cast<Allocator*>(value);
    if (allocator->recording || !allocator->work.complete()) return E_FAIL;
    HRESULT status = host::reset_allocator(allocator->native.Get());
    if (SUCCEEDED(status)) ++allocator->generation;
    return status;
}

HRESULT D3DAPI create_commands(ID3D12Device* value, UINT node, D3D12_COMMAND_LIST_TYPE type,
    ID3D12CommandAllocator* source, ID3D12PipelineState* pso, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12GraphicsCommandList) && iid != __uuidof(ID3D12GraphicsCommandList4) &&
        iid != __uuidof(ID3D12GraphicsCommandList6) &&
        iid != __uuidof(ID3D12GraphicsCommandList7)) return E_NOINTERFACE;
    if (node > 1 || pso || !command_type(type)) return E_NOTIMPL;
    if (!is_allocator(source)) return E_INVALIDARG;
    auto* allocator = static_cast<Allocator*>(source);
    if (allocator->device != value || allocator->type != type || allocator->recording) return E_INVALIDARG;
    ComPtr<IUnknown> native;
    HRESULT status = host::create_commands(allocator->device->native, type, allocator->native.Get(), &native);
    if (FAILED(status)) return status;
    ComPtr<IUnknown> enhanced;
    if (host::enhanced_barriers_supported(allocator->device->native)) {
        status = host::get_enhanced_list(native.Get(), enhanced.GetAddressOf());
        if (FAILED(status) && status != E_NOINTERFACE) return status;
    }
    auto* commands = new (std::nothrow) Commands(allocator);
    if (!commands) return E_OUTOFMEMORY;
    commands->native = std::move(native);
    commands->enhanced = std::move(enhanced);
    allocator->recording = true;
    if (iid == __uuidof(ID3D12GraphicsCommandList7)) *out = static_cast<ID3D12GraphicsCommandList7*>(commands);
    else if (iid == __uuidof(ID3D12GraphicsCommandList6)) *out = static_cast<ID3D12GraphicsCommandList6*>(commands);
    else if (iid == __uuidof(ID3D12GraphicsCommandList4)) *out = static_cast<ID3D12GraphicsCommandList4*>(commands);
    else *out = static_cast<ID3D12GraphicsCommandList*>(commands);
    return S_OK;
}

HRESULT D3DAPI create_commands_x(ID3D12Device* value, const D3D12XBOX_COMMAND_LIST_DESC* desc,
    ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_INVALIDARG;
    if (desc->ResourceBarrierBatchSize || desc->Flags != D3D12XBOX_COMMAND_LIST_FLAG_NONE) return E_NOTIMPL;
    return create_commands(value, desc->NodeMask, desc->Type, allocator, pso, iid, out);
}

HRESULT D3DAPI command_close(ID3D12GraphicsCommandList* value) {
    auto* commands = static_cast<Commands*>(value);
    if (commands->closed) return E_FAIL;
    if (commands->render_pass) {
        if (SUCCEEDED(commands->recorded)) commands->recorded = E_INVALIDARG;
        host::end_render_pass(commands->native.Get());
        commands->render_pass = false;
    }
    HRESULT status = host::close_commands(commands->native.Get());
    commands->closed = true;
    commands->allocator->recording = false;
    if (FAILED(status) && SUCCEEDED(commands->recorded)) commands->recorded = status;
    return commands->recorded;
}

HRESULT D3DAPI command_reset(ID3D12GraphicsCommandList* value, ID3D12CommandAllocator* source, ID3D12PipelineState* pso) {
    if (pso) return E_NOTIMPL;
    if (!is_allocator(source)) return E_INVALIDARG;
    auto* commands = static_cast<Commands*>(value);
    auto* allocator = static_cast<Allocator*>(source);
    if (commands->device != allocator->device || commands->type != allocator->type || allocator->recording) return E_INVALIDARG;
    if (!commands->closed || !commands->work.complete()) return E_FAIL;
    HRESULT status = host::reset_commands(commands->native.Get(), allocator->native.Get());
    if (FAILED(status)) return status;
    commands->closed = false;
    commands->recorded = S_OK;
    commands->allocator = allocator;
    commands->generation = allocator->generation;
    commands->discard_bindings();
    commands->objects.clear();
    commands->host_scratch.clear();
    commands->sparse_resources.clear();
    commands->sparse_mappings.clear();
    allocator->recording = true;
    return S_OK;
}

D3D12_COMMAND_LIST_TYPE D3DAPI list_type(ID3D12CommandList* value) { return static_cast<Commands*>(value)->type; }

bool portable_state(D3D12_RESOURCE_STATES state, host::ResourceState& out) {
    switch (state) {
    case D3D12_RESOURCE_STATE_COMMON: out = host::ResourceState::Common; return true;
    case D3D12_RESOURCE_STATE_COPY_SOURCE: out = host::ResourceState::CopySource; return true;
    case D3D12_RESOURCE_STATE_COPY_DEST: out = host::ResourceState::CopyDest; return true;
    case D3D12_RESOURCE_STATE_RENDER_TARGET: out = host::ResourceState::RenderTarget; return true;
    case D3D12_RESOURCE_STATE_DEPTH_WRITE: out = host::ResourceState::DepthWrite; return true;
    case D3D12_RESOURCE_STATE_UNORDERED_ACCESS: out = host::ResourceState::UnorderedAccess; return true;
    case D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE: out = host::ResourceState::ComputeRead; return true;
    case D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE: out = host::ResourceState::PixelRead; return true;
    case D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT: out = host::ResourceState::IndirectArgument; return true;
    case D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER:
        out = host::ResourceState::IndirectVertex; return true;
    case D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE:
        out = host::ResourceState::IndirectVertexAndComputeRead; return true;
    default: return false;
    }
}

D3D12XBOX_RESOURCE_BARRIER_ACTIONS D3DAPI barriers(ID3D12GraphicsCommandList* value, UINT count,
                                                const D3D12_RESOURCE_BARRIER* entries) {
    auto* commands = static_cast<Commands*>(value);
    if (commands->closed) invalid_void_call();
    if (FAILED(commands->recorded)) return D3D12XBOX_RESOURCE_BARRIER_ACTION_NONE;
    if (count && !entries) commands->recorded = E_INVALIDARG;
    for (UINT i = 0; i < count && SUCCEEDED(commands->recorded); ++i) {
        const auto& entry = entries[i];
        if (entry.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && !commands->outside_render_pass()) break;
        if (entry.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            if (commands->type == D3D12_COMMAND_LIST_TYPE_COPY || entry.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE) {
                commands->recorded = E_NOTIMPL;
                break;
            }
            auto* target = entry.UAV.pResource;
            if (!target) {
                commands->recorded = host::uav_barrier(commands->native.Get(), nullptr);
                continue;
            }
            if (!is_resource(target)) { commands->recorded = E_INVALIDARG; break; }
            auto* resource = static_cast<Resource*>(target);
            if (resource->device != commands->device || resource->heap != D3D12_HEAP_TYPE_DEFAULT ||
                resource->desc.Flags != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
                commands->recorded = E_INVALIDARG;
                break;
            }
            if (commands->keep(resource)) commands->recorded = host::uav_barrier(commands->native.Get(), resource->native);
            continue;
        }
        if (entry.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            if (entry.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE || !is_resource(entry.Aliasing.pResourceAfter)) {
                commands->recorded = E_NOTIMPL;
                break;
            }
            auto* resource = static_cast<Resource*>(entry.Aliasing.pResourceAfter);
            auto* original = entry.Aliasing.pResourceBefore;
            if (resource->device != commands->device || (original && !is_resource(original))) {
                commands->recorded = E_INVALIDARG;
                break;
            }
            auto* before = static_cast<Resource*>(original);
            if ((!resource->placement && before) ||
                ((!resource->placement || resource->placement->needs_initialization) &&
                 commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT)) {
                commands->recorded = E_NOTIMPL;
                break;
            }
            const bool kept = resource->placement ? commands->activate_placement(resource, before) : commands->keep(resource);
            if (kept) commands->recorded = host::activate_resource(commands->native.Get(), resource->native,
                                                                 before ? before->native : nullptr);
            continue;
        }
        host::ResourceState before{}, after{};
        if (entry.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || entry.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE ||
            !portable_state(entry.Transition.StateBefore, before) || !portable_state(entry.Transition.StateAfter, after)) {
            commands->recorded = E_NOTIMPL;
            break;
        }
        if (!is_resource(entry.Transition.pResource)) { commands->recorded = E_INVALIDARG; break; }
        auto* resource = static_cast<Resource*>(entry.Transition.pResource);
        if (commands->render_pass && (commands->pass_has_attachment(resource) ||
            (before != host::ResourceState::RenderTarget && before != host::ResourceState::CopyDest) ||
            (after != host::ResourceState::PixelRead && after != host::ResourceState::ShaderRead))) {
            commands->recorded = E_INVALIDARG;
            break;
        }
        if (commands->type == D3D12_COMMAND_LIST_TYPE_COPY) {
            const auto copy_state = [](host::ResourceState state) {
                return state == host::ResourceState::Common || state == host::ResourceState::CopySource ||
                    state == host::ResourceState::CopyDest;
            };
            if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                !resource->placement || !resource->placement->aliased || !copy_state(before) || !copy_state(after)) {
                commands->recorded = E_NOTIMPL;
                break;
            }
        }
        const auto subresource = entry.Transition.Subresource;
        const bool touches_depth = before == host::ResourceState::DepthWrite || after == host::ResourceState::DepthWrite;
        const bool depth_texture = portable_depth_target(resource->desc);
        const auto depth_state = [](host::ResourceState state) {
            return state == host::ResourceState::Common || state == host::ResourceState::DepthWrite ||
                state == host::ResourceState::CopySource || state == host::ResourceState::CopyDest;
        };
        const auto indirect = [](host::ResourceState state) {
            return state == host::ResourceState::IndirectArgument || state == host::ResourceState::IndirectVertex ||
                state == host::ResourceState::IndirectVertexAndComputeRead;
        };
        if (resource->ray_scene || resource->feedback_pair || resource->device != commands->device ||
            resource->heap != D3D12_HEAP_TYPE_DEFAULT || before == after ||
            (subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && subresource >= subresource_count(resource->desc)) ||
            (touches_depth && !depth_texture) ||
            (depth_texture && (commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
                !depth_state(before) || !depth_state(after))) ||
            ((before == host::ResourceState::PixelRead || after == host::ResourceState::PixelRead) &&
             commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT) ||
            ((indirect(before) || indirect(after)) &&
             resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) ||
            ((before == host::ResourceState::IndirectVertexAndComputeRead ||
              after == host::ResourceState::IndirectVertexAndComputeRead) &&
             (resource->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) ||
            ((before == host::ResourceState::RenderTarget || after == host::ResourceState::RenderTarget) &&
             (commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT || resource->desc.Flags != D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) ||
            ((before == host::ResourceState::UnorderedAccess || after == host::ResourceState::UnorderedAccess) &&
             resource->desc.Flags != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
            commands->recorded = E_INVALIDARG;
            break;
        }
        if (commands->keep(resource, Commands::PlacementAccess::State)) commands->recorded = host::transition(
            commands->native.Get(), resource->native, before, after, subresource);
    }
    // The host transition records its own synchronization. No extra Xbox flush is required.
    return D3D12XBOX_RESOURCE_BARRIER_ACTION_NONE;
}

#include "scarlett_barriers.inc"

Commands* open_commands(ID3D12GraphicsCommandList* value) {
    auto* list = static_cast<Commands*>(value);
    if (list->closed) invalid_void_call();
    return SUCCEEDED(list->recorded) ? list : nullptr;
}

void D3DAPI copy_buffer(ID3D12GraphicsCommandList* value, ID3D12Resource* target, UINT64 target_offset,
                        ID3D12Resource* source, UINT64 source_offset, UINT64 bytes) {
    auto* commands = open_commands(value);
    if (!commands || !commands->outside_render_pass()) return;
    if (!is_resource(target) || !is_resource(source)) { commands->recorded = E_INVALIDARG; return; }
    auto* dst = static_cast<Resource*>(target);
    auto* src = static_cast<Resource*>(source);
    if (dst == src || dst->ray_scene || src->ray_scene || dst->device != commands->device || src->device != commands->device || !bytes ||
        dst->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || src->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        dst->heap == D3D12_HEAP_TYPE_UPLOAD || src->heap == D3D12_HEAP_TYPE_READBACK ||
        target_offset > dst->desc.Width || bytes > dst->desc.Width - target_offset ||
        source_offset > src->desc.Width || bytes > src->desc.Width - source_offset) {
        commands->recorded = E_INVALIDARG;
        return;
    }
    if (commands->keep(dst) && commands->keep(src)) {
        commands->recorded = host::copy_buffer(commands->native.Get(), dst->native, target_offset, src->native, source_offset, bytes);
    }
}

void D3DAPI copy_resource_x(ID3D12GraphicsCommandList* value, ID3D12Resource* target,
                           ID3D12Resource* source, D3D12XBOX_COPY_FLAGS flags) {
    auto* commands = open_commands(value);
    if (!commands || !commands->outside_render_pass()) return;
    if (flags != D3D12XBOX_COPY_FLAG_NONE) { commands->recorded = E_NOTIMPL; return; }
    if (!is_resource(target) || !is_resource(source)) { commands->recorded = E_INVALIDARG; return; }
    auto* dst = static_cast<Resource*>(target);
    auto* src = static_cast<Resource*>(source);
    if (dst == src || dst->device != commands->device || src->device != commands->device ||
        (dst->placement && dst->placement == src->placement)) {
        commands->recorded = E_INVALIDARG;
        return;
    }
    const auto& a = dst->desc;
    const auto& b = src->desc;
    const bool dst_depth = portable_depth_target(a), src_depth = portable_depth_target(b);
    if (dst->heap != D3D12_HEAP_TYPE_DEFAULT || src->heap != D3D12_HEAP_TYPE_DEFAULT ||
        dst->ray_scene || src->ray_scene || dst->feedback_pair || src->feedback_pair || dst->sparse || src->sparse ||
        (a.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && a.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
        ((dst_depth || src_depth) && (!dst_depth || !src_depth || commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT))) {
        commands->recorded = E_NOTIMPL;
        return;
    }
    if (a.Dimension != b.Dimension || a.Width != b.Width || a.Height != b.Height ||
        a.DepthOrArraySize != b.DepthOrArraySize || a.MipLevels != b.MipLevels || a.Format != b.Format ||
        a.SampleDesc.Count != b.SampleDesc.Count || a.SampleDesc.Quality != b.SampleDesc.Quality) {
        commands->recorded = E_INVALIDARG;
        return;
    }
    if (commands->keep(src) && commands->keep(dst, Commands::PlacementAccess::Initialize)) {
        commands->recorded = host::copy_resource(commands->native.Get(), dst->native, src->native);
    }
}

void D3DAPI copy_resource(ID3D12GraphicsCommandList* value, ID3D12Resource* target, ID3D12Resource* source) {
    copy_resource_x(value, target, source, D3D12XBOX_COPY_FLAG_NONE);
}

bool texture_region(UINT x, UINT y, const D3D12_BOX* box, std::pair<UINT, UINT> source,
                    std::pair<UINT, UINT> target, UINT block, host::TextureRegion& out) {
    const auto [source_width, source_height] = source;
    const auto [target_width, target_height] = target;
    const D3D12_BOX area = box ? *box : D3D12_BOX{0, 0, 0, source_width, source_height, 1};
    if (!block || area.front != 0 || area.back != 1 || area.left >= area.right || area.top >= area.bottom ||
        area.right > source_width || area.bottom > source_height || x > target_width || y > target_height ||
        area.right - area.left > target_width - x || area.bottom - area.top > target_height - y ||
        (x | y | area.left | area.top | area.right | area.bottom) % block) return false;
    out = {x, y, area.left, area.top, area.right, area.bottom};
    return true;
}

bool whole_texture_region(UINT x, UINT y, const D3D12_BOX* box,
                          std::pair<UINT, UINT> source, std::pair<UINT, UINT> target) {
    return !x && !y && source == target && (!box ||
        (!box->left && !box->top && !box->front && box->right == source.first &&
         box->bottom == source.second && box->back == 1));
}

bool covers_texture(const host::TextureRegion& bounds, std::pair<UINT, UINT> extent) {
    return !bounds.x && !bounds.y && bounds.right - bounds.left == extent.first &&
        bounds.bottom - bounds.top == extent.second;
}

void D3DAPI copy_texture_x(ID3D12GraphicsCommandList* value, const D3D12_TEXTURE_COPY_LOCATION* target,
    UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* box, D3D12XBOX_COPY_FLAGS flags) {
    auto* commands = open_commands(value);
    if (!commands || !commands->outside_render_pass()) return;
    if (z || flags != D3D12XBOX_COPY_FLAG_NONE) { commands->recorded = E_NOTIMPL; return; }
    if (!target || !source || !is_resource(target->pResource) || !is_resource(source->pResource)) {
        commands->recorded = E_INVALIDARG;
        return;
    }
    auto* dst = static_cast<Resource*>(target->pResource);
    auto* src = static_cast<Resource*>(source->pResource);
    if (dst->device != commands->device || src->device != commands->device) { commands->recorded = E_INVALIDARG; return; }
    const bool dst_depth = portable_depth_target(dst->desc), src_depth = portable_depth_target(src->desc);
    const bool depth_copy = dst_depth || src_depth;
    if (dst->feedback_pair || src->feedback_pair || (depth_copy && (!dst_depth || !src_depth ||
        commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT))) {
        commands->recorded = E_NOTIMPL;
        return;
    }
    if (source->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX && target->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        if (dst->sparse || src->sparse) { commands->recorded = E_NOTIMPL; return; }
        const UINT to = target->SubresourceIndex, from = source->SubresourceIndex;
        if (dst->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            src->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            dst->desc.Format != src->desc.Format || to >= subresource_count(dst->desc) ||
            from >= subresource_count(src->desc) || (dst == src && to == from)) {
            commands->recorded = E_INVALIDARG;
            return;
        }
        const auto source_extent = texture_extent(src->desc, from);
        const auto target_extent = texture_extent(dst->desc, to);
        const bool whole = whole_texture_region(x, y, box, source_extent, target_extent);
        if (depth_copy && (!whole || box)) { commands->recorded = E_INVALIDARG; return; }
        host::TextureRegion bounds{};
        if (!whole && !texture_region(x, y, box, source_extent, target_extent, texture_format(src->desc.Format).block, bounds)) {
            commands->recorded = E_INVALIDARG;
            return;
        }
        const bool full_destination = whole || covers_texture(bounds, target_extent);
        const auto destination_access = full_destination && subresource_count(dst->desc) == 1 ?
            Commands::PlacementAccess::Initialize : Commands::PlacementAccess::Data;
        if (commands->keep(src) && commands->keep(dst, destination_access)) {
            ComPtr<IUnknown> scratch;
            commands->recorded = host::copy_texture(commands->device->native, commands->native.Get(),
                dst->native, nullptr, to, src->native, nullptr, from, scratch.GetAddressOf(), whole ? nullptr : &bounds);
        }
        return;
    }
    const bool upload = source->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && target->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const bool readback = target->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT && source->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    if (depth_copy || (!upload && !readback)) { commands->recorded = E_NOTIMPL; return; }
    auto* image = upload ? dst : src;
    const auto* buffer = upload ? src : dst;
    const auto& placed = upload ? source->PlacedFootprint : target->PlacedFootprint;
    const auto& layout = placed.Footprint;
    const UINT subresource = upload ? target->SubresourceIndex : source->SubresourceIndex;
    const auto cpu_heap = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
    if (image->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || image->heap != D3D12_HEAP_TYPE_DEFAULT ||
        buffer->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || buffer->ray_scene ||
        (buffer->heap != cpu_heap && buffer->heap != D3D12_HEAP_TYPE_DEFAULT) ||
        layout.Format != image->desc.Format || layout.Depth != 1) { commands->recorded = E_NOTIMPL; return; }
    if (subresource >= subresource_count(image->desc)) { commands->recorded = E_INVALIDARG; return; }
    const auto format = texture_format(layout.Format);
    if (!format.block || !layout.Width || !layout.Height || layout.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        layout.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || layout.Width % format.block ||
        layout.Height % format.block) {
        commands->recorded = E_INVALIDARG;
        return;
    }
    const auto level = texture_level(image->desc, subresource);
    const auto image_extent = texture_extent(image->desc, subresource);
    const auto buffer_extent = std::pair{layout.Width, layout.Height};
    const auto footprint_extent = std::pair{level.Width, level.Height};
    const bool whole = whole_texture_region(x, y, box, buffer_extent, box ? image_extent : footprint_extent);
    host::TextureRegion bounds{};
    if (!whole && !texture_region(x, y, box, upload ? buffer_extent : image_extent,
                                  upload ? image_extent : buffer_extent, format.block, bounds)) {
        commands->recorded = E_INVALIDARG;
        return;
    }
    const UINT row_bytes = (layout.Width / format.block) * format.bytes;
    const UINT rows = layout.Height / format.block;
    const UINT64 used_bytes = UINT64{rows - 1} * layout.RowPitch + row_bytes;
    if (placed.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || layout.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ||
        layout.RowPitch < row_bytes || placed.Offset > buffer->desc.Width || used_bytes > buffer->desc.Width - placed.Offset) {
        commands->recorded = E_INVALIDARG;
        return;
    }
    if (image->sparse) {
        if (!whole || !image->sparse->packed_tiles || subresource < image->sparse->standard_mips) {
            commands->recorded = E_NOTIMPL;
            return;
        }
        if (!commands->require_sparse_mapping(image, {image->sparse->standard_mips, 0, 0})) return;
    }
    const host::TextureFootprint translated{placed.Offset, layout.Width, layout.Height, layout.RowPitch,
        row_bytes, rows, format.kind};
    const bool full_destination = upload && (whole || covers_texture(bounds, image_extent));
    const auto destination_access = full_destination && subresource_count(dst->desc) == 1 ?
        Commands::PlacementAccess::Initialize : Commands::PlacementAccess::Data;
    if (commands->keep(src) && commands->keep(dst, destination_access)) {
        ComPtr<IUnknown> scratch;
        commands->recorded = host::copy_texture(commands->device->native, commands->native.Get(), dst->native,
            readback ? &translated : nullptr, upload ? subresource : 0, src->native,
            upload ? &translated : nullptr, readback ? subresource : 0, scratch.GetAddressOf(), whole ? nullptr : &bounds);
        if (scratch) {
            try { commands->host_scratch.push_back(std::move(scratch)); }
            catch (const std::bad_alloc&) { commands->recorded = E_OUTOFMEMORY; }
        }
    }
}

void D3DAPI discard_target(ID3D12GraphicsCommandList* value, ID3D12Resource* target, const D3D12_DISCARD_REGION* region) {
    auto* commands = open_commands(value);
    if (!commands || !commands->outside_render_pass()) return;
    if (!is_resource(target)) { commands->recorded = E_INVALIDARG; return; }
    auto* resource = static_cast<Resource*>(target);
    if (resource->device != commands->device) { commands->recorded = E_INVALIDARG; return; }
    const auto& desc = resource->desc;
    if (region || commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        (desc.Flags != D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET && !portable_depth_target(desc))) {
        commands->recorded = E_NOTIMPL;
        return;
    }
    if (commands->keep(resource, Commands::PlacementAccess::Initialize)) {
        commands->recorded = host::discard_target(commands->native.Get(), resource->native);
    }
}

bool descriptor_type(D3D12_DESCRIPTOR_HEAP_TYPE type, host::DescriptorType& native) {
    switch (type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV: native = host::DescriptorType::RenderTarget; return true;
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: native = host::DescriptorType::DepthStencil; return true;
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: native = host::DescriptorType::ShaderResource; return true;
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: native = host::DescriptorType::Sampler; return true;
    default: return false;
    }
}

HRESULT D3DAPI create_descriptor_heap(ID3D12Device* value, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !desc->NumDescriptors) return E_INVALIDARG;
    if (iid != __uuidof(ID3D12DescriptorHeap)) return E_NOINTERFACE;
    host::DescriptorType native{};
    const bool sampler = desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    const bool shader_resource = desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    const auto flags = shader_resource || sampler ?
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    const bool cpu_staging = shader_resource && desc->Flags == D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (sampler && desc->NumDescriptors > 2048) return E_INVALIDARG;
    if (!descriptor_type(desc->Type, native) || (!cpu_staging && desc->Flags != flags) || desc->NodeMask > 1)
        return E_NOTIMPL;
    auto* device = static_cast<Device*>(value);
    try {
        ComPtr<DescriptorHeap> heap;
        heap.Attach(new DescriptorHeap(device, *desc));
        HRESULT status = host::create_descriptor_heap(device->native, native, desc->NumDescriptors,
            desc->Flags == D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, &heap->native, &heap->start, &heap->gpu_start);
        if (FAILED(status)) return status;
        heap->stride = host::descriptor_stride(device->native, native);
        heap->slots.resize(desc->NumDescriptors);
        {
            std::lock_guard lock(device->descriptors_lock);
            heap->registered = device->descriptor_heaps.emplace(heap->start, heap.Get()).second;
        }
        if (!heap->registered) return E_UNEXPECTED;
        *out = static_cast<ID3D12DescriptorHeap*>(heap.Detach());
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

UINT D3DAPI descriptor_stride(ID3D12Device* value, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    host::DescriptorType native{};
    if (!descriptor_type(type, native)) invalid_void_call();
    return host::descriptor_stride(static_cast<Device*>(value)->native, native);
}

ComPtr<DescriptorHeap> find_descriptor(Device* device, SIZE_T address, SIZE_T& slot, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    std::shared_lock lock(device->descriptors_lock);
    const auto after = device->descriptor_heaps.upper_bound(address);
    if (after == device->descriptor_heaps.begin()) return {};
    auto* heap = std::prev(after)->second;
    const auto offset = address - heap->start;
    slot = offset / heap->stride;
    if (offset % heap->stride || slot >= heap->slots.size() || heap->desc.Type != type) return {};
    ULONG refs = heap->references.load();
    while (refs && !heap->references.compare_exchange_weak(refs, refs + 1)) {}
    ComPtr<DescriptorHeap> result;
    if (refs) result.Attach(heap);
    return result;
}

void D3DAPI create_sampler(ID3D12Device* value, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    const auto supported_address = [](D3D12_TEXTURE_ADDRESS_MODE mode) {
        return mode == D3D12_TEXTURE_ADDRESS_MODE_CLAMP || mode == D3D12_TEXTURE_ADDRESS_MODE_WRAP ||
            mode == D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    };
    if (!desc || (desc->Filter != D3D12_FILTER_MIN_MAG_MIP_POINT && desc->Filter != D3D12_FILTER_MIN_MAG_MIP_LINEAR &&
                  desc->Filter != D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT) ||
        !supported_address(desc->AddressU) || !supported_address(desc->AddressV) || !supported_address(desc->AddressW) ||
        !(desc->MipLODBias >= -16.f && desc->MipLODBias <= 15.99f) ||
        !(desc->MinLOD >= 0 && desc->MaxLOD >= desc->MinLOD) || !std::isfinite(desc->MaxLOD)) invalid_void_call();
    auto* device = static_cast<Device*>(value);
    SIZE_T slot = 0;
    const auto heap = find_descriptor(device, handle.ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    if (!heap) invalid_void_call();
    std::unique_lock lock(heap->slots_lock);
    if (heap->readers) invalid_void_call();
    host::create_sampler(device->native, {static_cast<UINT>(desc->Filter), static_cast<UINT>(desc->AddressU),
        static_cast<UINT>(desc->AddressV), static_cast<UINT>(desc->AddressW),
        desc->MipLODBias, desc->MinLOD, desc->MaxLOD}, handle.ptr);
    heap->slots[slot].kind = DescriptorKind::Sampler;
}

void D3DAPI create_rtv(ID3D12Device* value, ID3D12Resource* target, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                      D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    if (!is_resource(target)) invalid_void_call();
    auto* resource = static_cast<Resource*>(target);
    auto* device = static_cast<Device*>(value);
    if (resource->device != device || resource->desc.Flags != D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) invalid_void_call();
    UINT mip = 0, first = 0, slices = resource->desc.DepthOrArraySize;
    if (desc) {
        if (desc->Format != DXGI_FORMAT_UNKNOWN && desc->Format != resource->desc.Format) invalid_void_call();
        if (slices == 1 && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && !desc->Texture2D.PlaneSlice) {
            mip = desc->Texture2D.MipSlice;
        } else if (slices > 1 && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY && !desc->Texture2DArray.PlaneSlice) {
            mip = desc->Texture2DArray.MipSlice;
            first = desc->Texture2DArray.FirstArraySlice;
            slices = desc->Texture2DArray.ArraySize;
        } else invalid_void_call();
        if (mip >= resource->desc.MipLevels || first >= resource->desc.DepthOrArraySize ||
            !slices || slices > resource->desc.DepthOrArraySize - first) invalid_void_call();
    }
    SIZE_T slot = 0;
    const auto heap = find_descriptor(device, handle.ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (!heap) invalid_void_call();
    std::unique_lock lock(heap->slots_lock);
    host::create_rtv(device->native, resource->native, handle.ptr, mip, first, slices);
    heap->slots[slot] = {ComPtr<Resource>(resource), DescriptorKind::RenderTarget};
}

void D3DAPI create_dsv(ID3D12Device* value, ID3D12Resource* target, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                      D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    if (!is_resource(target)) invalid_void_call();
    auto* resource = static_cast<Resource*>(target);
    auto* device = static_cast<Device*>(value);
    if (resource->device != device || !portable_depth_target(resource->desc) ||
        (desc && ((desc->Format != DXGI_FORMAT_UNKNOWN && desc->Format != resource->desc.Format) ||
            desc->ViewDimension != D3D12_DSV_DIMENSION_TEXTURE2D || desc->Flags != D3D12_DSV_FLAG_NONE ||
            desc->Texture2D.MipSlice))) invalid_void_call();
    SIZE_T slot = 0;
    const auto heap = find_descriptor(device, handle.ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    if (!heap) invalid_void_call();
    std::unique_lock lock(heap->slots_lock);
    host::create_dsv(device->native, resource->native, handle.ptr);
    heap->slots[slot] = {ComPtr<Resource>(resource), DescriptorKind::DepthStencil};
}

void write_texture_uav(Device* device, DescriptorHeap* heap, SIZE_T slot, Resource* resource,
                       const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, SIZE_T address) {
    const auto& image = resource->desc;
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) invalid_void_call();
    UINT mip = 0, first = 0, slices = 1;
    if (image.DepthOrArraySize == 1 && desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D &&
        !desc.Texture2D.PlaneSlice) {
        mip = desc.Texture2D.MipSlice;
    } else if (image.DepthOrArraySize > 1 && desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
               !desc.Texture2DArray.PlaneSlice) {
        mip = desc.Texture2DArray.MipSlice;
        first = desc.Texture2DArray.FirstArraySlice;
        slices = desc.Texture2DArray.ArraySize;
    } else invalid_void_call();
    if (mip >= image.MipLevels || first >= image.DepthOrArraySize || !slices ||
        slices > image.DepthOrArraySize - first) invalid_void_call();
    host::create_texture_uav(device->native, resource->native, address, mip, first, slices);
    heap->slots[slot] = {ComPtr<Resource>(resource), DescriptorKind::TextureUav};
}

void D3DAPI create_uav(ID3D12Device* value, ID3D12Resource* target, ID3D12Resource* counter,
                      const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    if (!desc || counter || !is_resource(target)) invalid_void_call();
    auto* resource = static_cast<Resource*>(target);
    auto* device = static_cast<Device*>(value);
    if (resource->device != device) invalid_void_call();
    SIZE_T slot = 0;
    const auto heap = find_descriptor(device, handle.ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!heap) invalid_void_call();
    std::unique_lock lock(heap->slots_lock);
    if (heap->readers) invalid_void_call();
    if (is_storage_texture(resource->desc)) {
        write_texture_uav(device, heap.Get(), slot, resource, *desc, handle.ptr);
        return;
    }
    if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        resource->desc.Flags != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS || desc->Format != DXGI_FORMAT_UNKNOWN ||
        desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) invalid_void_call();
    const auto& view = desc->Buffer;
    if (!view.StructureByteStride || view.StructureByteStride % 4 || view.StructureByteStride > 2048 ||
        !view.NumElements || view.Flags != D3D12_BUFFER_UAV_FLAG_NONE || view.CounterOffsetInBytes) invalid_void_call();
    const UINT64 elements = resource->desc.Width / view.StructureByteStride;
    if (view.FirstElement > elements || view.NumElements > elements - view.FirstElement) invalid_void_call();
    host::create_structured_uav(device->native, resource->native, handle.ptr, view.FirstElement, view.NumElements, view.StructureByteStride);
    heap->slots[slot] = {ComPtr<Resource>(resource), DescriptorKind::StructuredUav};
}

void D3DAPI create_srv(ID3D12Device* value, ID3D12Resource* target, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                      D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    if (!desc || !is_resource(target)) invalid_void_call();
    auto* resource = static_cast<Resource*>(target);
    auto* device = static_cast<Device*>(value);
    const auto& image = resource->desc;
    if (resource->device != device ||
        desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) invalid_void_call();
    SIZE_T slot = 0;
    const auto heap = find_descriptor(device, handle.ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!heap) invalid_void_call();
    std::unique_lock lock(heap->slots_lock);
    if (heap->readers) invalid_void_call();
    if (desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const auto& view = desc->Buffer;
        if (image.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || resource->ray_scene ||
            resource->heap == D3D12_HEAP_TYPE_READBACK || (image.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
            desc->Format != DXGI_FORMAT_UNKNOWN || view.Flags != D3D12_BUFFER_SRV_FLAG_NONE ||
            !view.StructureByteStride || view.StructureByteStride % 4 || view.StructureByteStride > 2048 ||
            !view.NumElements) invalid_void_call();
        const UINT64 elements = image.Width / view.StructureByteStride;
        if (view.FirstElement > elements || view.NumElements > elements - view.FirstElement) invalid_void_call();
        host::create_structured_srv(device->native, resource->native, handle.ptr, view.FirstElement,
            view.NumElements, view.StructureByteStride);
        heap->slots[slot] = {ComPtr<Resource>(resource), DescriptorKind::StructuredSrv};
        return;
    }
    if (!shader_texture_layout(*resource) ||
        (desc->Format != DXGI_FORMAT_UNKNOWN && desc->Format != image.Format)) invalid_void_call();
    UINT first_mip = 0, mips = 0, first_slice = 0, slices = 1;
    if (image.DepthOrArraySize == 1 && desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
        !desc->Texture2D.PlaneSlice && !desc->Texture2D.ResourceMinLODClamp) {
        first_mip = desc->Texture2D.MostDetailedMip;
        mips = desc->Texture2D.MipLevels;
    } else if (image.DepthOrArraySize > 1 && desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
               !desc->Texture2DArray.PlaneSlice && !desc->Texture2DArray.ResourceMinLODClamp) {
        first_mip = desc->Texture2DArray.MostDetailedMip;
        mips = desc->Texture2DArray.MipLevels;
        first_slice = desc->Texture2DArray.FirstArraySlice;
        slices = desc->Texture2DArray.ArraySize;
    } else invalid_void_call();
    if (first_mip >= image.MipLevels || first_slice >= image.DepthOrArraySize) invalid_void_call();
    if (mips == UINT_MAX) mips = image.MipLevels - first_mip;
    if (!mips || mips > image.MipLevels - first_mip || !slices || slices > image.DepthOrArraySize - first_slice)
        invalid_void_call();
    host::create_texture_srv(device->native, resource->native, handle.ptr, first_mip, mips, first_slice, slices);
    heap->slots[slot] = {ComPtr<Resource>(resource), DescriptorKind::TextureSrv,
        image.DepthOrArraySize == 1 && first_mip == 0 && mips == image.MipLevels};
}

void D3DAPI clear_rtv(ID3D12GraphicsCommandList* value, D3D12_CPU_DESCRIPTOR_HANDLE handle,
                     const FLOAT* color, UINT count, const D3D12_RECT* rects) {
    auto* commands = static_cast<Commands*>(value);
    if (commands->closed) invalid_void_call();
    if (FAILED(commands->recorded)) return;
    if (!commands->outside_render_pass()) return;
    if (commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT) { commands->recorded = E_NOTIMPL; return; }
    SIZE_T slot = 0;
    const auto heap = find_descriptor(commands->device, handle.ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (!heap || !color || (count && !rects)) { commands->recorded = E_INVALIDARG; return; }
    std::shared_lock lock(heap->slots_lock);
    auto* resource = heap->slots[slot].resource.Get();
    if (!resource) { commands->recorded = E_INVALIDARG; return; }
    for (UINT i = 0; i < count; ++i) {
        const auto& rect = rects[i];
        if (rect.left < 0 || rect.top < 0 || rect.right <= rect.left || rect.bottom <= rect.top ||
            static_cast<UINT64>(rect.right) > resource->desc.Width || static_cast<UINT>(rect.bottom) > resource->desc.Height) {
            commands->recorded = E_INVALIDARG;
            return;
        }
    }
    const auto access = count ? Commands::PlacementAccess::Data : Commands::PlacementAccess::Initialize;
    if (commands->keep(heap.Get()) && commands->keep(resource, access)) {
        commands->recorded = host::clear_rtv(commands->native.Get(), handle.ptr, color, count, rects);
    }
}

void D3DAPI clear_depth(ID3D12GraphicsCommandList* value, D3D12_CPU_DESCRIPTOR_HANDLE handle, D3D12_CLEAR_FLAGS flags,
                       FLOAT depth, UINT8, UINT count, const D3D12_RECT* rects) {
    auto* commands = static_cast<Commands*>(value);
    if (commands->closed) invalid_void_call();
    if (FAILED(commands->recorded)) return;
    if (!commands->outside_render_pass()) return;
    if (commands->type != D3D12_COMMAND_LIST_TYPE_DIRECT || flags != D3D12_CLEAR_FLAG_DEPTH) {
        commands->recorded = E_NOTIMPL;
        return;
    }
    SIZE_T slot = 0;
    const auto heap = find_descriptor(commands->device, handle.ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    if (!heap || (count && !rects) || !(depth >= 0 && depth <= 1)) {
        commands->recorded = E_INVALIDARG;
        return;
    }
    std::shared_lock lock(heap->slots_lock);
    auto* resource = heap->slots[slot].resource.Get();
    if (!resource) { commands->recorded = E_INVALIDARG; return; }
    for (UINT i = 0; i < count; ++i) {
        const auto& rect = rects[i];
        if (rect.left < 0 || rect.top < 0 || rect.right <= rect.left || rect.bottom <= rect.top ||
            static_cast<UINT64>(rect.right) > resource->desc.Width || static_cast<UINT>(rect.bottom) > resource->desc.Height) {
            commands->recorded = E_INVALIDARG;
            return;
        }
    }
    const auto access = count ? Commands::PlacementAccess::Data : Commands::PlacementAccess::Initialize;
    if (commands->keep(heap.Get()) && commands->keep(resource, access)) {
        commands->recorded = host::clear_depth(commands->native.Get(), handle.ptr, depth, count, rects);
    }
}

void D3DAPI heap_desc(ID3D12DescriptorHeap* value, D3D12_DESCRIPTOR_HEAP_DESC* out) {
    *out = static_cast<DescriptorHeap*>(value)->desc;
}
D3D12_CPU_DESCRIPTOR_HANDLE D3DAPI heap_start(ID3D12DescriptorHeap* value) { return {static_cast<DescriptorHeap*>(value)->start}; }
D3D12_GPU_DESCRIPTOR_HANDLE D3DAPI heap_gpu_start(ID3D12DescriptorHeap* value) { return {static_cast<DescriptorHeap*>(value)->gpu_start}; }
bool is_descriptor_heap(IGraphicsUnknown* value);

#include "scarlett_draw.inc"

void D3DAPI create_cbv(ID3D12Device* value, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                     D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    constexpr UINT alignment = revenge::development::root_cbv_alignment;
    constexpr UINT max_bytes = 4096 * 16;
    if (!desc || !desc->SizeInBytes || desc->SizeInBytes > max_bytes ||
        desc->SizeInBytes % alignment || desc->BufferLocation % alignment) invalid_void_call();
    auto* device = static_cast<Device*>(value);
    auto owner = buffer_at_address(device, desc->BufferLocation, desc->SizeInBytes);
    SIZE_T slot = 0;
    const auto heap = find_descriptor(device, handle.ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!owner || !heap) invalid_void_call();
    std::unique_lock lock(heap->slots_lock);
    if (heap->readers) invalid_void_call();
    host::create_cbv(device->native, handle.ptr, desc->BufferLocation, desc->SizeInBytes);
    heap->slots[slot] = {std::move(owner), DescriptorKind::ConstantBuffer, false, desc->SizeInBytes};
}

struct DescriptorCopyRange {
    ComPtr<DescriptorHeap> heap;
    SIZE_T first;
    UINT count;
};

DescriptorCopyRange descriptor_copy_range(Device* device, D3D12_CPU_DESCRIPTOR_HANDLE handle, UINT count) {
    SIZE_T first = 0;
    auto heap = find_descriptor(device, handle.ptr, first, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!heap || count > heap->slots.size() - first) invalid_void_call();
    return {std::move(heap), first, count};
}

bool defined_descriptors(const DescriptorCopyRange& range) {
    const auto first = range.heap->slots.begin() + range.first;
    return std::none_of(first, first + range.count, [](const DescriptorSlot& slot) {
        return slot.kind == DescriptorKind::Empty;
    });
}

void copy_descriptor_range(Device* device, const DescriptorCopyRange& target, UINT dest_offset,
                           const DescriptorCopyRange& origin, UINT source_offset, UINT count) {
    const auto dest = target.first + dest_offset, source = origin.first + source_offset;
    host::copy_shader_descriptors(device->native, count, target.heap->start + dest * target.heap->stride,
        origin.heap->start + source * origin.heap->stride);
    std::copy_n(origin.heap->slots.begin() + source, count, target.heap->slots.begin() + dest);
}

void D3DAPI copy_descriptors_simple(ID3D12Device* value, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                   D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (!count) return;
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) invalid_void_call();
    auto* device = static_cast<Device*>(value);
    const auto target = descriptor_copy_range(device, dest, count);
    const auto origin = descriptor_copy_range(device, source, count);
    if (origin.heap->gpu_start) invalid_void_call();
    const auto copy = [&] {
        if (target.heap->readers || !defined_descriptors(origin)) invalid_void_call();
        copy_descriptor_range(device, target, 0, origin, 0, count);
    };
    if (target.heap.Get() == origin.heap.Get()) {
        if (target.first < origin.first + count && origin.first < target.first + count) invalid_void_call();
        std::unique_lock lock(target.heap->slots_lock);
        copy();
    } else {
        std::scoped_lock lock(target.heap->slots_lock, origin.heap->slots_lock);
        copy();
    }
}

void D3DAPI copy_descriptors(ID3D12Device* value,
    UINT dest_count, const D3D12_CPU_DESCRIPTOR_HANDLE* dest, const UINT* dest_sizes,
    UINT source_count, const D3D12_CPU_DESCRIPTOR_HANDLE* source, const UINT* source_sizes,
    D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
        (dest_count && !dest) || (source_count && !source)) invalid_void_call();
    auto* device = static_cast<Device*>(value);
    try {
        using Ranges = std::vector<DescriptorCopyRange>;
        Ranges targets, origins;
        const auto read_ranges = [&](Ranges& ranges, UINT count,
                                     const D3D12_CPU_DESCRIPTOR_HANDLE* handles, const UINT* sizes) {
            UINT64 total = 0;
            for (UINT i = 0; i < count; ++i) {
                const UINT size = sizes ? sizes[i] : 1;
                if (!size) continue;
                ranges.push_back(descriptor_copy_range(device, handles[i], size));
                total += size;
            }
            return total;
        };
        const UINT64 total = read_ranges(targets, dest_count, dest, dest_sizes);
        if (total != read_ranges(origins, source_count, source, source_sizes)) invalid_void_call();

        struct Access {
            const DescriptorCopyRange* range;
            bool writes;
        };
        std::vector<Access> accesses;
        accesses.reserve(targets.size() + origins.size());
        for (const auto& target : targets) accesses.push_back({&target, true});
        for (const auto& origin : origins) accesses.push_back({&origin, false});
        std::sort(accesses.begin(), accesses.end(), [](const Access& left, const Access& right) {
            const auto a = left.range->heap.Get(), b = right.range->heap.Get();
            return a == b ? left.range->first < right.range->first : std::less<DescriptorHeap*>{}(a, b);
        });
        // Lock each heap once and validate all ranges before modifying a descriptor.
        std::vector<std::unique_lock<std::shared_mutex>> locks;
        DescriptorHeap* heap = nullptr;
        SIZE_T read_end = 0, write_end = 0;
        for (const auto& access : accesses) {
            const auto& range = *access.range;
            if (heap != range.heap.Get()) {
                heap = range.heap.Get();
                locks.emplace_back(heap->slots_lock);
                read_end = write_end = 0;
            }
            const auto end = range.first + range.count;
            if (range.first < write_end) invalid_void_call();
            if (access.writes) {
                if (range.first < read_end || heap->readers) invalid_void_call();
                write_end = end;
            } else {
                if (heap->gpu_start || !defined_descriptors(range)) invalid_void_call();
                read_end = (std::max)(read_end, end);
            }
        }

        size_t dest_range = 0, source_range = 0;
        UINT dest_offset = 0, source_offset = 0;
        while (dest_range < targets.size()) {
            const auto& target = targets[dest_range];
            const auto& origin = origins[source_range];
            const UINT count = (std::min)(target.count - dest_offset, origin.count - source_offset);
            copy_descriptor_range(device, target, dest_offset, origin, source_offset, count);
            dest_offset += count;
            source_offset += count;
            if (dest_offset == target.count) { ++dest_range; dest_offset = 0; }
            if (source_offset == origin.count) { ++source_range; source_offset = 0; }
        }
    } catch (const std::bad_alloc&) {
        invalid_void_call();
    }
}

HRESULT Queue::ensure_completion() {
    if (completion) return S_OK;
    host::Fence* fence = nullptr;
    const HRESULT status = host::create_fence(device->native, 0, &fence);
    if (FAILED(status)) return status;
    try { completion = {fence, host::destroy_fence}; }
    catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    return S_OK;
}

HRESULT submit_commands(Queue* queue, UINT count, ID3D12CommandList* const* lists, ResourceUse* completion = nullptr) {
    if (!count) return S_OK;
    if (!lists) return E_INVALIDARG;
    RetiredLists retired;
    std::lock_guard lock(queue->submit_lock);
    try {
        HRESULT status = queue->ensure_completion();
        if (FAILED(status)) return status;
        const UINT64 completed = host::completed_value(queue->completion.get());
        if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if (queue->next_value == UINT64_MAX) return E_UNEXPECTED;
        queue->reap(retired);
        auto batch = std::make_unique<PendingLists>();
        batch->value = queue->next_value;
        std::array<IUnknown*, 4> inline_lists{};
        std::vector<IUnknown*> overflow;
        if (count > inline_lists.size()) overflow.resize(count);
        auto** native = overflow.empty() ? inline_lists.data() : overflow.data();
        if (count > 1) batch->lists.reserve(count - 1);
        std::unique_lock resource_lock(queue->device->resource_submit_lock, std::defer_lock);
        struct PlacementSubmission { ResourcePlacement* placement; UINT64 owner; bool initialized, ordered; };
        std::vector<PlacementSubmission> placements;
        for (UINT i = 0; i < count; ++i) {
            if (!is_commands(lists[i])) return E_INVALIDARG;
            auto* list = static_cast<Commands*>(lists[i]);
            if (list->device != queue->device || list->type != queue->desc.Type || !list->closed || FAILED(list->recorded) ||
                list->allocator->generation != list->generation || !list->work.complete() ||
                (!list->allocator->work.complete() && list->allocator->work.fence != queue->completion) ||
                std::find(native, native + i, list->native.Get()) != native + i) return E_INVALIDARG;
            if ((!list->sparse_resources.empty() || !list->placement_uses.empty()) && !resource_lock.owns_lock()) {
                resource_lock.lock();
            }
            for (auto* sparse : list->sparse_resources) track_resource_wait(*batch, *queue, sparse->last_use);
            for (const auto& use : list->placement_uses) {
                auto* placement = use.placement;
                const auto submitted = std::find_if(placements.begin(), placements.end(),
                    [placement](const auto& entry) { return entry.placement == placement; });
                const bool first = submitted == placements.end();
                const auto current = first ? placement->submitted_owner : submitted->owner;
                const bool current_initialized = first ? placement->submitted_initialized : submitted->initialized;
                const bool ordered = first ? placement->aliased.load() : submitted->ordered;
                if (ordered && (use.used_before_initialization || (use.requires_initialized_owner && !current_initialized) ||
                    (use.required_owner && use.required_owner != current))) return E_INVALIDARG;
                const auto owner = use.active ? use.active->placement_owner : use.required_owner;
                const bool initialized = use.initialized || (!use.active && owner == current && current_initialized);
                if (!first) {
                    submitted->owner = owner;
                    submitted->initialized = initialized;
                    continue;
                }
                prepare_placement_use(*placement, *queue, *batch, ordered);
                placements.push_back({placement, owner, initialized, ordered});
            }
            for (const auto& mapping : list->sparse_mappings) {
                const auto& sparse = mapping.texture->sparse;
                if (sparse->find(mapping.tile) == sparse->slots.end()) return E_INVALIDARG;
            }
            if (i == 0) batch->first = list;
            else batch->lists.emplace_back(list);
            native[i] = list->native.Get();
        }
        queue->pending.push_back(std::move(batch));
        status = wait_resource_producers(*queue, *queue->pending.back());
        if (SUCCEEDED(status)) status = host::execute_lists(queue->native, count, native);
        if (FAILED(status)) {
            queue->pending.pop_back();
            return status;
        }
        const ResourceUse submitted{queue->completion, queue->next_value++};
        // Once the GPU has accepted the lists, retain them and publish their
        // retirement even if the following fence signal fails.
        if (completion) *completion = submitted;
        for (UINT i = 0; i < count; ++i) {
            auto* list = static_cast<Commands*>(lists[i]);
            list->work = {submitted.fence, submitted.value};
            list->allocator->work = list->work;
            for (auto* sparse : list->sparse_resources) sparse->last_use = submitted;
        }
        for (const auto& use : placements) {
            stamp_placement_use(*use.placement, submitted, use.owner, use.initialized, use.ordered);
        }
        return host::signal(queue->native, queue->completion.get(), submitted.value);
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

void D3DAPI execute_commands(ID3D12CommandQueue* value, UINT count, ID3D12CommandList* const* lists) {
    if (FAILED(submit_commands(static_cast<Queue*>(value), count, lists))) invalid_void_call();
}

void Queue::reap(RetiredLists& retired) {
    if (pending.empty()) return;
    const UINT64 completed = host::completed_value(completion.get());
    while (!pending.empty() && pending.front()->value <= completed) {
        auto batch = std::move(pending.front());
        pending.pop_front();
        batch->next = std::move(retired.head);
        retired.head = std::move(batch);
    }
}

Queue::~Queue() {
    if (!pending.empty() && host::completed_value(completion.get()) < pending.back()->value) {
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool retired = event && SUCCEEDED(host::event_on_completion(completion.get(), pending.back()->value, event)) &&
            WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
        if (event) CloseHandle(event);
        if (!retired && SUCCEEDED(host::removed_reason(device->native))) {
            // Preserve live GPU objects if teardown cannot establish fence completion.
            for (auto& batch : pending) (void)batch.release();
        }
    }
    host::destroy_queue(native);
    device->Release();
}

D3D12CommandAllocator_Function_Table allocator_functions = [] {
    D3D12CommandAllocator_Function_Table table{};
    guard_allocator(table);
    auto& child = table.PageableFunction.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<Allocator, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12CommandAllocator>,
        retain<Allocator>, release<Allocator>};
    child.GetDevice = child_device<Allocator>;
    table.Reset = allocator_reset;
    return table;
}();

D3D12GraphicsCommandList_Function_Table base_list_functions() {
    D3D12GraphicsCommandList_Function_Table table{};
    guard_graphics_list(table);
    guard_list(table.CommandListFunction);
    auto& child = table.CommandListFunction.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<Commands, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12CommandList, ID3D12GraphicsCommandList,
              ID3D12GraphicsCommandList1, ID3D12GraphicsCommandList2, ID3D12GraphicsCommandList3,
              ID3D12GraphicsCommandList4, ID3D12GraphicsCommandList5, ID3D12GraphicsCommandList6, ID3D12GraphicsCommandList7>,
        retain<Commands>, release<Commands>};
    child.GetDevice = child_device<Commands>;
    table.CommandListFunction.GetType = list_type;
    table.Close = command_close;
    table.Reset = command_reset;
    table.ResourceBarrier = barriers;
    table.CopyBufferRegion = copy_buffer;
    table.CopyResource = copy_resource;
    table.CopyResourceX = copy_resource_x;
    table.CopyTextureRegionX = copy_texture_x;
    table.ClearRenderTargetView = clear_rtv;
    table.ClearDepthStencilView = clear_depth;
    table.DiscardResource = discard_target;
    table.SetPipelineState = set_pipeline;
    table.SetGraphicsRootSignature = set_graphics_root;
    table.SetComputeRootSignature = set_compute_root;
    table.SetDescriptorHeaps = set_heaps;
    table.SetComputeRootDescriptorTable = set_compute_table;
    table.SetComputeRoot32BitConstant = set_compute_constant;
    table.SetComputeRoot32BitConstants = set_compute_constants;
    table.SetComputeRootConstantBufferView = set_compute_cbv;
    table.SetGraphicsRootConstantBufferView = set_graphics_cbv;
    table.SetGraphicsRootDescriptorTable = set_graphics_table;
    table.OMSetRenderTargets = set_render_target;
    table.RSSetViewports = set_viewport;
    table.RSSetScissorRects = set_scissor;
    table.IASetPrimitiveTopology = set_topology;
    table.IASetVertexBuffers = set_vertices;
    table.IASetIndexBuffer = set_indices;
    table.DrawInstanced = draw_instanced;
    table.DrawIndexedInstanced = draw_indexed;
    table.Dispatch = dispatch_compute;
    table.ExecuteIndirect = execute_indirect;
    return table;
}

D3D12GraphicsCommandList7_Function_Table graphics_list_functions = [] {
    D3D12GraphicsCommandList7_Function_Table table{};
    auto& v6 = table.ParentFunction;
    auto& v5 = v6.CommandListFunction;
    auto& v4 = v5.CommandListFunction;
    auto& v3 = v4.CommandListFunction;
    auto& v2 = v3.CommandListFunction;
    auto& v1 = v2.CommandListFunction;
    v1.CommandListFunction = base_list_functions();
#define REVENGE_GUARD(version, member) version.member = Unsupported<decltype(version.member)>::call
    REVENGE_GUARD(v1, AtomicCopyBufferUINT);
    REVENGE_GUARD(v1, AtomicCopyBufferUINT64);
    REVENGE_GUARD(v1, OMSetDepthBounds);
    REVENGE_GUARD(v1, SetSamplePositions);
    REVENGE_GUARD(v1, ResolveSubresourceRegion);
    REVENGE_GUARD(v1, SetViewInstanceMask);
    REVENGE_GUARD(v2, WriteBufferImmediate);
    REVENGE_GUARD(v3, SetProtectedResourceSession);
    v4.BeginRenderPass = begin_render_pass;
    v4.EndRenderPass = end_render_pass;
    REVENGE_GUARD(v4, InitializeMetaCommand);
    REVENGE_GUARD(v4, ExecuteMetaCommand);
    REVENGE_GUARD(v4, BuildRaytracingAccelerationStructure);
    REVENGE_GUARD(v4, EmitRaytracingAccelerationStructurePostbuildInfo);
    REVENGE_GUARD(v4, CopyRaytracingAccelerationStructure);
    REVENGE_GUARD(v4, SetPipelineState1);
    REVENGE_GUARD(v4, DispatchRays);
    REVENGE_GUARD(v4, CpuValidateResultX);
    REVENGE_GUARD(v4, BuildRaytracingAccelerationStructureFromCanonicalBVH);
    v5.RSSetShadingRate = set_shading_rate;
    REVENGE_GUARD(v5, RSSetShadingRateImage);
    REVENGE_GUARD(v5, RSSetShadingRateX);
    v6.DispatchMesh = dispatch_mesh;
    REVENGE_GUARD(v6, BuildRaytracingAccelerationStructureBatchedX);
    REVENGE_GUARD(v6, SyncTopOfPipeX);
    REVENGE_GUARD(v6, SyncBottomOfPipeX);
    REVENGE_GUARD(v6, BuildRaytracingAccelerationStructureBatched2X);
    REVENGE_GUARD(v6, DispatchRaysX);
    REVENGE_GUARD(v6, PrefetchMemoryX);
    REVENGE_GUARD(v6, PrefetchPipelineStateX);
    REVENGE_GUARD(v6, Write32BitValueBottomOfPipe2X);
    REVENGE_GUARD(v6, Write64BitValueBottomOfPipe2X);
    REVENGE_GUARD(v6, ResetX);
    REVENGE_GUARD(v6, ResourceBarrierX);
    REVENGE_GUARD(v6, SetShaderScratchSpaceX);
    REVENGE_GUARD(v6, OMSetSampleMaskX);
    REVENGE_GUARD(v6, WritePRTLODStatisticsX);
    REVENGE_GUARD(v6, EnableLiveDebuggingX);
#undef REVENGE_GUARD
    table.Barrier = record_enhanced_barriers;
    return table;
}();

auto* graphics_list_identity() {
    auto& version5 = graphics_list_functions.ParentFunction.CommandListFunction;
    auto& version2 = version5.CommandListFunction.CommandListFunction.CommandListFunction;
    return &version2.CommandListFunction.CommandListFunction.CommandListFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
}

D3D12DescriptorHeap_Function_Table descriptor_heap_functions = [] {
    D3D12DescriptorHeap_Function_Table table{};
    guard_descriptor_heap(table);
    auto& child = table.PageableFunction.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<DescriptorHeap, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12DescriptorHeap>,
        retain<DescriptorHeap>, release<DescriptorHeap>};
    child.GetDevice = child_device<DescriptorHeap>;
    table.GetDesc = heap_desc;
    table.GetCPUDescriptorHandleForHeapStart = heap_start;
    table.GetGPUDescriptorHandleForHeapStart = heap_gpu_start;
    return table;
}();

Allocator::Allocator(Device* owner, D3D12_COMMAND_LIST_TYPE type) : ID3D12CommandAllocator{}, device(owner), type(type) {
    m_pFunction = &allocator_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    m_DisableCollectiveRefCount = 1;
    device->AddRef();
}
Commands::Commands(Allocator* source) : ID3D12GraphicsCommandList7{}, device(source->device), type(source->type),
    allocator(source), generation(source->generation) {
    m_pFunction = graphics_list_identity();
    m_DisableCollectiveRefCount = 1;
}
DescriptorHeap::DescriptorHeap(Device* owner, const D3D12_DESCRIPTOR_HEAP_DESC& desc)
    : ID3D12DescriptorHeap{}, device(owner), desc(desc) {
    m_pFunction = &descriptor_heap_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    m_DisableCollectiveRefCount = 1;
    device->AddRef();
}
bool is_allocator(IGraphicsUnknown* value) {
    return value && value->m_pFunction == &allocator_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
}
bool is_commands(IGraphicsUnknown* value) {
    return value && value->m_pFunction == graphics_list_identity();
}
bool is_descriptor_heap(IGraphicsUnknown* value) {
    return value && value->m_pFunction == &descriptor_heap_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
}

IUnknown* resident_descriptors(Device* device, IGraphicsUnknown* value) {
    if (!is_descriptor_heap(value)) return nullptr;
    auto* heap = static_cast<DescriptorHeap*>(value);
    return heap->device == device && heap->desc.Flags == D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE ? heap->native.Get() : nullptr;
}
