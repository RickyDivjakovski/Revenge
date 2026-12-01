void D3DAPI set_shading_rate(ID3D12GraphicsCommandList5* value, D3D12_SHADING_RATE rate,
    const D3D12_SHADING_RATE_COMBINER* combiners) {
    auto* list = open_commands(value);
    if (!list) return;
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || !host::per_draw_shading_rate_supported(list->device->native) ||
        (combiners && (combiners[0] != D3D12_SHADING_RATE_COMBINER_PASSTHROUGH ||
                       combiners[1] != D3D12_SHADING_RATE_COMBINER_PASSTHROUGH))) {
        list->recorded = E_NOTIMPL;
        return;
    }
    switch (rate) {
    case D3D12_SHADING_RATE_1X1:
    case D3D12_SHADING_RATE_1X2:
    case D3D12_SHADING_RATE_2X1:
    case D3D12_SHADING_RATE_2X2:
        list->recorded = host::set_shading_rate(list->native.Get(), static_cast<UINT>(rate));
        break;
    default: list->recorded = E_NOTIMPL; break;
    }
}

void D3DAPI set_pipeline(ID3D12GraphicsCommandList* value, ID3D12PipelineState* state) {
    auto* list = open_commands(value);
    if (!list) return;
    auto* pipeline = checked_pipeline(list->device, state);
    if (!pipeline || list->type == D3D12_COMMAND_LIST_TYPE_COPY ||
        (!pipeline->compute && list->type != D3D12_COMMAND_LIST_TYPE_DIRECT)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    if (!list->keep(pipeline)) return;
    list->recorded = host::bind_pipeline(list->native.Get(), pipeline->native.Get());
    if (SUCCEEDED(list->recorded)) list->pipeline = pipeline;
}

void set_root(ID3D12GraphicsCommandList* value, ID3D12RootSignature* signature, bool compute) {
    auto* list = open_commands(value);
    if (!list) return;
    auto* root = checked_root(list->device, signature);
    if (!root || (compute ? !is_compute_root(root->layout) :
        (!is_graphics_root(root->layout) && root->layout != host::RootLayout::Empty && root->layout != host::RootLayout::MeshTexture)) ||
        list->type == D3D12_COMMAND_LIST_TYPE_COPY ||
        (!compute && list->type != D3D12_COMMAND_LIST_TYPE_DIRECT)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    if (!list->keep(root)) return;
    list->recorded = host::bind_root(list->native.Get(), root->native.Get(), compute);
    if (FAILED(list->recorded)) return;
    if (compute) {
        if (list->compute_root != root) {
            list->compute_table_set = list->compute_constant_set = false;
            list->compute_cbv_remaining = 0;
        }
        list->compute_root = root;
    } else {
        if (list->graphics_root != root) {
            list->graphics_table_set = false;
            list->sampler_table_set = false;
            list->graphics_cbv_remaining = 0;
        }
        list->graphics_root = root;
    }
}

void D3DAPI set_graphics_root(ID3D12GraphicsCommandList* value, ID3D12RootSignature* root) { set_root(value, root, false); }
void D3DAPI set_compute_root(ID3D12GraphicsCommandList* value, ID3D12RootSignature* root) { set_root(value, root, true); }

void D3DAPI set_heaps(ID3D12GraphicsCommandList* value, UINT count, ID3D12DescriptorHeap* const* heaps) {
    auto* list = open_commands(value);
    if (!list) return;
    if (list->type == D3D12_COMMAND_LIST_TYPE_COPY || count > 2 || (count && !heaps)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    DescriptorHeap* resources = nullptr;
    DescriptorHeap* samplers = nullptr;
    for (UINT i = 0; i < count; ++i) {
        if (!is_descriptor_heap(heaps[i])) { list->recorded = E_INVALIDARG; return; }
        auto* heap = static_cast<DescriptorHeap*>(heaps[i]);
        auto*& slot = heap->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? samplers : resources;
        if (slot || heap->device != list->device || !heap->gpu_start) { list->recorded = E_INVALIDARG; return; }
        slot = heap;
    }
    if (resources == list->active_heap && samplers == list->active_samplers) return;
    for (auto* heap : {resources, samplers}) {
        if (!heap || std::find(list->shader_heaps.begin(), list->shader_heaps.end(), heap) != list->shader_heaps.end()) continue;
        std::shared_lock guard(heap->slots_lock);
        if (!list->keep(heap)) return;
        try { list->shader_heaps.push_back(heap); }
        catch (const std::bad_alloc&) { list->recorded = E_OUTOFMEMORY; return; }
        ++heap->readers;
    }
    list->recorded = host::bind_heaps(list->native.Get(), resources ? resources->native.Get() : nullptr,
        samplers ? samplers->native.Get() : nullptr);
    if (SUCCEEDED(list->recorded)) {
        list->active_heap = resources;
        list->active_samplers = samplers;
        list->compute_table_set = false;
        list->graphics_table_set = false;
        list->sampler_table_set = false;
    }
}

void set_table(ID3D12GraphicsCommandList* value, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE address, bool compute) {
    auto* list = open_commands(value);
    if (!list) return;
    const auto* root = compute ? list->compute_root : list->graphics_root;
    const bool sampler = !compute && index == 1 && root && root->layout == host::RootLayout::VertexTextureSampler;
    auto* heap = sampler ? list->active_samplers : list->active_heap;
    if (!heap || !root || (!compute && root->layout != host::RootLayout::VertexTexture &&
                          root->layout != host::RootLayout::VertexTextureSampler && root->layout != host::RootLayout::MeshTexture) ||
        (index && !sampler) || address.ptr < heap->gpu_start) {
        list->recorded = E_INVALIDARG;
        return;
    }
    // The heap is protected from writes until the recorded list releases it.
    const UINT64 offset = address.ptr - heap->gpu_start;
    const UINT64 slot = offset / heap->stride;
    if (offset % heap->stride || slot >= heap->slots.size()) { list->recorded = E_INVALIDARG; return; }
    const auto kind = heap->slots[slot].kind;
    const auto available = heap->slots.size() - slot;
    const bool feedback = root->layout == host::RootLayout::ComputeMinMipFeedback;
    const bool cbv_table = root->layout == host::RootLayout::ComputeUavCbvTable;
    const bool matching_feedback = available >= 2 && kind == DescriptorKind::FeedbackUav &&
        heap->slots[slot + 1].full_texture_srv &&
        heap->slots[slot].resource->feedback_pair.Get() == heap->slots[slot + 1].resource.Get();
    const auto srv = available >= 2 ? heap->slots[slot + 1].kind : DescriptorKind::Empty;
    const bool reads_buffer_or_scene = root->layout == host::RootLayout::ComputeUavSrv &&
        (srv == DescriptorKind::StructuredSrv || srv == DescriptorKind::RaySceneSrv);
    if ((compute ? (feedback ? !matching_feedback : kind != DescriptorKind::StructuredUav && kind != DescriptorKind::TextureUav)
                 : kind != (sampler ? DescriptorKind::Sampler : DescriptorKind::TextureSrv)) ||
        (cbv_table && (available < 2 || kind != DescriptorKind::StructuredUav ||
                       heap->slots[slot + 1].kind != DescriptorKind::ConstantBuffer)) ||
        ((root->layout == host::RootLayout::ComputeUavSrv || root->layout == host::RootLayout::ComputeTextureOutput) &&
         (srv != DescriptorKind::TextureSrv && !reads_buffer_or_scene)) ||
        (root->layout == host::RootLayout::ComputeTextureOutput &&
         (available < 3 || heap->slots[slot + 2].kind != DescriptorKind::TextureUav))) {
        list->recorded = E_INVALIDARG;
        return;
    }
    const UINT used = root->layout == host::RootLayout::ComputeTextureOutput ? 3 :
        (feedback || cbv_table || root->layout == host::RootLayout::ComputeUavSrv ? 2 : 1);
    for (UINT i = 0; i < used; ++i) {
        auto* resource = heap->slots[slot + i].resource.Get();
        if (resource && (resource->sparse || resource->feedback_pair || resource->placement) && !list->keep(resource)) return;
    }
    list->recorded = host::bind_descriptor_table(list->native.Get(), index, address.ptr, compute);
    auto& bound = sampler ? list->sampler_table_set : (compute ? list->compute_table_set : list->graphics_table_set);
    bound = SUCCEEDED(list->recorded);
    if (!compute && !sampler && bound) list->graphics_shader_resource = heap->slots[slot].resource.Get();
    if (cbv_table && bound) list->compute_cbv_remaining = heap->slots[slot + 1].cbv_bytes;
}

void D3DAPI set_compute_table(ID3D12GraphicsCommandList* value, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE address) {
    set_table(value, index, address, true);
}
void D3DAPI set_graphics_table(ID3D12GraphicsCommandList* value, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE address) {
    set_table(value, index, address, false);
}

void D3DAPI set_compute_constant(ID3D12GraphicsCommandList* value, UINT index, UINT source, UINT offset) {
    auto* list = open_commands(value);
    if (!list) return;
    if (index != 1 || offset || !list->compute_root ||
        list->compute_root->layout != host::RootLayout::ComputeUavConstants) {
        list->recorded = E_INVALIDARG;
        return;
    }
    list->recorded = host::bind_compute_constant(list->native.Get(), index, source);
    list->compute_constant_set = SUCCEEDED(list->recorded);
}

void D3DAPI set_compute_constants(ID3D12GraphicsCommandList* value, UINT index, UINT count, const void* source, UINT offset) {
    auto* list = open_commands(value);
    if (!list) return;
    if (count != 1 || !source) { list->recorded = E_INVALIDARG; return; }
    UINT constant = 0;
    std::memcpy(&constant, source, sizeof constant);
    set_compute_constant(value, index, constant, offset);
}

void D3DAPI set_render_target(ID3D12GraphicsCommandList* value, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles,
                             BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) {
    auto* list = open_commands(value);
    if (!list || !list->outside_render_pass()) return;
    constexpr auto limit = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || count > limit) { list->recorded = E_NOTIMPL; return; }
    if (count && !handles) { list->recorded = E_INVALIDARG; return; }
    decltype(list->rtv_formats) formats{};
    SIZE_T addresses[limit]{};
    ComPtr<DescriptorHeap> heaps[limit];
    std::shared_lock<std::shared_mutex> guards[limit];
    SIZE_T slot = 0;
    for (UINT i = 0; i < count; ++i) {
        auto& heap = heaps[i];
        if (contiguous && i) {
            heap = heaps[0];
            ++slot;
        } else {
            heap = find_descriptor(list->device, handles[i].ptr, slot, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        }
        if (!heap || slot >= heap->slots.size()) { list->recorded = E_INVALIDARG; return; }
        // A descriptor array can repeat a heap. Hold each shared lock once.
        if (std::none_of(heaps, heaps + i, [&](const auto& prior) { return prior.Get() == heap.Get(); })) {
            guards[i] = std::shared_lock(heap->slots_lock);
            if (!list->keep(heap.Get())) return;
        }
        auto* resource = heap->slots[slot].resource.Get();
        if (!resource) { list->recorded = E_INVALIDARG; return; }
        if (!list->keep(resource)) return;
        addresses[i] = heap->start + slot * heap->stride;
        formats[i] = resource->desc.Format;
    }
    SIZE_T depth_slot = 0;
    const auto depth_heap = depth ? find_descriptor(list->device, depth->ptr, depth_slot, D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
                                  : ComPtr<DescriptorHeap>{};
    DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
    std::shared_lock<std::shared_mutex> depth_guard;
    if (depth) {
        if (!depth_heap) { list->recorded = E_INVALIDARG; return; }
        depth_guard = std::shared_lock(depth_heap->slots_lock);
        auto* depth_resource = depth_heap->slots[depth_slot].resource.Get();
        if (!depth_resource) { list->recorded = E_INVALIDARG; return; }
        if (!list->keep(depth_heap.Get()) || !list->keep(depth_resource)) return;
        depth_format = depth_resource->desc.Format;
    }
    list->recorded = host::render_targets(list->native.Get(), count, addresses, depth ? depth->ptr : 0);
    if (SUCCEEDED(list->recorded)) {
        list->rtv_formats = formats;
        list->dsv_format = depth_format;
    }
}

void D3DAPI begin_render_pass(ID3D12GraphicsCommandList4* value, UINT count,
    const D3D12_RENDER_PASS_RENDER_TARGET_DESC* colors, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth,
    D3D12_RENDER_PASS_FLAGS flags) {
    auto* list = open_commands(value);
    if (!list || !list->outside_render_pass()) return;
    constexpr UINT limit = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || flags != D3D12_RENDER_PASS_FLAG_NONE) {
        list->recorded = E_NOTIMPL;
        return;
    }
    if (count > limit || (count && !colors) || (!count && !depth)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    struct DescriptorGuard {
        ComPtr<DescriptorHeap> heap;
        std::shared_lock<std::shared_mutex> lock;
    };
    DescriptorGuard guards[limit + 1];
    Resource* bound[limit + 1]{};
    UINT guarded = 0, bound_count = 0;
    const auto attach = [&](D3D12_CPU_DESCRIPTOR_HANDLE handle, bool is_depth,
        const D3D12_RENDER_PASS_BEGINNING_ACCESS& begin, const D3D12_RENDER_PASS_ENDING_ACCESS& end,
        host::PassAttachment& out) -> HRESULT {
        if (end.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE) return E_NOTIMPL;
        switch (begin.Type) {
        case D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE: out.load = host::AttachmentLoad::Preserve; break;
        case D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR: out.load = host::AttachmentLoad::Clear; break;
        default: return E_NOTIMPL;
        }
        SIZE_T slot = 0;
        const auto heap = find_descriptor(list->device, handle.ptr, slot,
            is_depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (!heap) return E_INVALIDARG;
        if (std::none_of(guards, guards + guarded, [&](const auto& guard) { return guard.heap.Get() == heap.Get(); })) {
            auto& guard = guards[guarded++];
            guard.heap = heap;
            guard.lock = std::shared_lock(heap->slots_lock);
            if (!list->keep(heap.Get())) return list->recorded;
        }
        auto* resource = heap->slots[slot].resource.Get();
        if (!resource || std::find(bound, bound + bound_count, resource) != bound + bound_count) return E_INVALIDARG;
        const auto& desc = resource->desc;
        if (subresource_count(desc) != 1 || (is_depth && !portable_depth_target(desc))) return E_NOTIMPL;
        out.descriptor = handle.ptr;
        out.format = desc.Format;
        if (out.load == host::AttachmentLoad::Clear) {
            const auto& clear = begin.Clear.ClearValue;
            if (clear.Format != desc.Format) return E_INVALIDARG;
            if (is_depth) {
                out.clear[0] = clear.DepthStencil.Depth;
                if (!(out.clear[0] >= 0 && out.clear[0] <= 1)) return E_INVALIDARG;
            } else {
                std::copy_n(clear.Color, 4, out.clear);
            }
        }
        const auto access = out.load == host::AttachmentLoad::Preserve ? Commands::PlacementAccess::Data :
            Commands::PlacementAccess::Initialize;
        if (!list->keep(resource, access)) return list->recorded;
        bound[bound_count++] = resource;
        return S_OK;
    };
    host::PassAttachment targets[limit]{};
    decltype(list->rtv_formats) formats{};
    for (UINT i = 0; i < count; ++i) {
        list->recorded = attach(colors[i].cpuDescriptor, false, colors[i].BeginningAccess, colors[i].EndingAccess, targets[i]);
        if (FAILED(list->recorded)) return;
        formats[i] = static_cast<DXGI_FORMAT>(targets[i].format);
    }
    host::PassAttachment depth_attachment{};
    if (depth) {
        if (depth->StencilBeginningAccess.Type != D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS ||
            depth->StencilEndingAccess.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS) {
            list->recorded = E_NOTIMPL;
            return;
        }
        list->recorded = attach(depth->cpuDescriptor, true, depth->DepthBeginningAccess, depth->DepthEndingAccess, depth_attachment);
        if (FAILED(list->recorded)) return;
    }
    list->recorded = host::begin_render_pass(list->native.Get(), count, targets, depth ? &depth_attachment : nullptr);
    if (SUCCEEDED(list->recorded)) {
        list->render_pass = true;
        std::copy_n(bound, bound_count, list->pass_attachments.begin());
        list->rtv_formats = formats;
        list->dsv_format = static_cast<DXGI_FORMAT>(depth_attachment.format);
    }
}

void D3DAPI end_render_pass(ID3D12GraphicsCommandList4* value) {
    auto* list = open_commands(value);
    if (!list) return;
    if (!list->render_pass) { list->recorded = E_INVALIDARG; return; }
    list->recorded = host::end_render_pass(list->native.Get());
    list->render_pass = false;
    list->pass_attachments = {};
    list->rtv_formats = {};
    list->dsv_format = DXGI_FORMAT_UNKNOWN;
}

void D3DAPI set_viewport(ID3D12GraphicsCommandList* value, UINT count, const D3D12_VIEWPORT* views) {
    auto* list = open_commands(value);
    if (!list) return;
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || count != 1) { list->recorded = E_NOTIMPL; return; }
    if (!views) { list->recorded = E_INVALIDARG; return; }
    const auto& v = views[0];
    if (!(v.TopLeftX >= -32768 && v.TopLeftY >= -32768 && v.Width > 0 && v.Height > 0 &&
        v.TopLeftX + v.Width <= 32767 && v.TopLeftY + v.Height <= 32767 &&
        v.MinDepth >= 0 && v.MinDepth <= v.MaxDepth && v.MaxDepth <= 1)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    list->recorded = host::viewport(list->native.Get(), {v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth});
    list->viewport_set = SUCCEEDED(list->recorded);
}

void D3DAPI set_scissor(ID3D12GraphicsCommandList* value, UINT count, const D3D12_RECT* rects) {
    auto* list = open_commands(value);
    if (!list) return;
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || count != 1) { list->recorded = E_NOTIMPL; return; }
    if (!rects || rects[0].left < 0 || rects[0].top < 0 ||
        rects[0].right <= rects[0].left || rects[0].bottom <= rects[0].top) { list->recorded = E_INVALIDARG; return; }
    list->recorded = host::scissor(list->native.Get(), rects[0]);
    list->scissor_set = SUCCEEDED(list->recorded);
}

void D3DAPI set_topology(ID3D12GraphicsCommandList* value, D3D12_PRIMITIVE_TOPOLOGY topology) {
    auto* list = open_commands(value);
    if (!list) return;
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || topology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
        list->recorded = E_NOTIMPL;
        return;
    }
    list->recorded = host::triangle_list(list->native.Get());
    list->topology_set = SUCCEEDED(list->recorded);
}

ComPtr<Resource> buffer_at_address(Device* device, UINT64 address, UINT bytes, const Commands* list = nullptr) {
    ComPtr<Resource> owner;
    if (!address || !bytes) return owner;
    std::shared_lock guard(device->resources_lock);
    const auto after = device->buffers.upper_bound(address);
    if (after == device->buffers.begin()) return owner;
    const auto& [base, indexed] = *std::prev(after);
    auto* resource = indexed;
    if (indexed->placement && indexed->placement->aliased) {
        resource = list ? list->active_placement(indexed->placement.get()) : nullptr;
        if (!resource || resource->registered_address != base) return owner;
    }
    const auto offset = address - base;
    if (offset >= resource->desc.Width || bytes > resource->desc.Width - offset) return owner;
    ULONG refs = resource->references.load();
    // A final Release may have started and be waiting for this lock to erase the address.
    while (refs && !resource->references.compare_exchange_weak(refs, refs + 1)) {}
    if (refs) owner.Attach(resource);
    return owner;
}

void set_root_cbv(ID3D12GraphicsCommandList* value, UINT index, UINT64 address, bool compute) {
    auto* list = open_commands(value);
    if (!list) return;
    const auto* root = compute ? list->compute_root : list->graphics_root;
    const auto layout = compute ? host::RootLayout::ComputeUavCbv : host::RootLayout::VertexInputCbv;
    if (!root || root->layout != layout || index != (compute ? 1u : 0u) ||
        address % revenge::development::root_cbv_alignment) {
        list->recorded = E_INVALIDARG;
        return;
    }
    const auto owner = buffer_at_address(list->device, address, 1, list);
    if (!owner) { list->recorded = E_INVALIDARG; return; }
    if (!list->keep(owner.Get())) return;
    list->recorded = host::bind_root_cbv(list->native.Get(), index, address, compute);
    if (SUCCEEDED(list->recorded)) {
        auto& remaining = compute ? list->compute_cbv_remaining : list->graphics_cbv_remaining;
        remaining = owner->desc.Width - (address - owner->registered_address);
    }
}

void D3DAPI set_compute_cbv(ID3D12GraphicsCommandList* value, UINT index, UINT64 address) {
    set_root_cbv(value, index, address, true);
}

void D3DAPI set_graphics_cbv(ID3D12GraphicsCommandList* value, UINT index, UINT64 address) {
    set_root_cbv(value, index, address, false);
}

void D3DAPI set_vertices(ID3D12GraphicsCommandList* value, UINT slot, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) {
    auto* list = open_commands(value);
    if (!list) return;
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || slot >= 2 || count > 2 - slot) { list->recorded = E_NOTIMPL; return; }
    if (count && !views) { list->recorded = E_INVALIDARG; return; }
    for (UINT i = 0; i < count; ++i) {
        const auto& view = views[i];
        if (!view.StrideInBytes || view.StrideInBytes > 2048) { list->recorded = E_INVALIDARG; return; }
        const auto owner = buffer_at_address(list->device, view.BufferLocation, view.SizeInBytes, list);
        if (!owner) { list->recorded = E_INVALIDARG; return; }
        if (!list->keep(owner.Get())) return;
        list->recorded = host::vertex_buffer(list->native.Get(), slot + i, view.BufferLocation, view.SizeInBytes, view.StrideInBytes);
        if (FAILED(list->recorded)) return;
        list->vertex_size[slot + i] = view.SizeInBytes;
        list->vertex_stride[slot + i] = view.StrideInBytes;
    }
}

void D3DAPI set_indices(ID3D12GraphicsCommandList* value, const D3D12_INDEX_BUFFER_VIEW* view) {
    auto* list = open_commands(value);
    if (!list) return;
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || !view ||
        (view->Format != DXGI_FORMAT_R16_UINT && view->Format != DXGI_FORMAT_R32_UINT)) {
        list->recorded = E_NOTIMPL;
        return;
    }
    const bool wide = view->Format == DXGI_FORMAT_R32_UINT;
    const UINT stride = wide ? 4 : 2;
    if (view->BufferLocation % stride || view->SizeInBytes % stride) { list->recorded = E_INVALIDARG; return; }
    const auto owner = buffer_at_address(list->device, view->BufferLocation, view->SizeInBytes, list);
    if (!owner) { list->recorded = E_INVALIDARG; return; }
    if (!list->keep(owner.Get())) return;
    list->recorded = host::index_buffer(list->native.Get(), view->BufferLocation, view->SizeInBytes, wide);
    list->index_count = view->SizeInBytes / stride;
}

bool can_draw(Commands* list) {
    if (list->type != D3D12_COMMAND_LIST_TYPE_DIRECT || !list->pipeline || list->pipeline->compute || list->pipeline->mesh ||
        list->pass_reads_attachment() ||
        list->graphics_root != list->pipeline->root.Get() || list->rtv_formats != list->pipeline->formats ||
        (list->pipeline->depth_format != DXGI_FORMAT_UNKNOWN && list->dsv_format != list->pipeline->depth_format) ||
        ((list->graphics_root->layout == host::RootLayout::VertexTexture ||
          list->graphics_root->layout == host::RootLayout::VertexTextureSampler) && !list->graphics_table_set) ||
        list->graphics_cbv_remaining < list->pipeline->root_cbv_bytes ||
        (list->graphics_root->layout == host::RootLayout::VertexTextureSampler && !list->sampler_table_set) ||
        !list->viewport_set || !list->scissor_set || !list->topology_set ||
        list->vertex_size[0] < list->pipeline->vertex_extent || list->vertex_stride[0] < list->pipeline->vertex_extent ||
        list->vertex_size[1] < list->pipeline->instance_extent || list->vertex_stride[1] < list->pipeline->instance_extent) {
        list->recorded = E_INVALIDARG;
        return false;
    }
    return true;
}

bool mesh_bound(Commands* list) {
    const auto* pipeline = list->pipeline;
    return list->type == D3D12_COMMAND_LIST_TYPE_DIRECT && pipeline && pipeline->mesh &&
        !list->pass_reads_attachment() &&
        list->graphics_root == pipeline->root.Get() && list->rtv_formats == pipeline->formats &&
        (list->graphics_root->layout != host::RootLayout::MeshTexture || list->graphics_table_set) &&
        list->viewport_set && list->scissor_set;
}

void D3DAPI dispatch_mesh(ID3D12GraphicsCommandList6* value, UINT x, UINT y, UINT z) {
    auto* list = open_commands(value);
    if (!list || !x || !y || !z) return;
    if (!host::mesh_shader_tier(list->device->native)) { list->recorded = E_NOTIMPL; return; }
    constexpr UINT dimension_limit = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    if (!mesh_bound(list) ||
        x > dimension_limit || y > dimension_limit ||
        z > dimension_limit || static_cast<UINT64>(x) * y * z > (1ULL << 22)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    list->recorded = host::dispatch_mesh(list->native.Get(), x, y, z);
}
bool instances_fit(const Commands* list, UINT start, UINT count) {
    const UINT extent = list->pipeline->instance_extent;
    if (!extent) return true;
    const UINT capacity = 1 + (list->vertex_size[1] - extent) / list->vertex_stride[1];
    return start < capacity && count <= capacity - start;
}
void D3DAPI draw_instanced(ID3D12GraphicsCommandList* value, UINT count, UINT instances, UINT start, UINT first) {
    auto* list = open_commands(value);
    if (!list || !count || !instances || !can_draw(list)) return;
    const UINT capacity = 1 + (list->vertex_size[0] - list->pipeline->vertex_extent) / list->vertex_stride[0];
    if (start >= capacity || count > capacity - start || !instances_fit(list, first, instances)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    list->recorded = host::draw(list->native.Get(), count, instances, start, first);
}
void D3DAPI draw_indexed(ID3D12GraphicsCommandList* value, UINT count, UINT instances, UINT start, INT base, UINT first) {
    auto* list = open_commands(value);
    if (!list || !count || !instances || !can_draw(list)) return;
    if (start >= list->index_count || count > list->index_count - start || !instances_fit(list, first, instances)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    list->recorded = host::draw_indexed(list->native.Get(), count, instances, start, base, first);
}
bool compute_bound(const Commands* list) {
    return list->type != D3D12_COMMAND_LIST_TYPE_COPY && list->pipeline && list->pipeline->compute &&
        list->compute_root == list->pipeline->root.Get() && list->compute_table_set &&
        (list->compute_root->layout != host::RootLayout::ComputeUavConstants || list->compute_constant_set) &&
        list->compute_cbv_remaining >= list->pipeline->root_cbv_bytes;
}

void D3DAPI dispatch_compute(ID3D12GraphicsCommandList* value, UINT x, UINT y, UINT z) {
    auto* list = open_commands(value);
    if (!list || !list->outside_render_pass() || !x || !y || !z) return;
    if (!compute_bound(list) || x > 65535 || y > 65535 || z > 65535) {
        list->recorded = E_INVALIDARG;
        return;
    }
    list->recorded = host::dispatch(list->native.Get(), x, y, z);
}

void D3DAPI execute_indirect(ID3D12GraphicsCommandList* value, ID3D12CommandSignature* object, UINT count,
                             ID3D12Resource* arguments, UINT64 offset, ID3D12Resource* count_buffer, UINT64 count_offset) {
    auto* list = open_commands(value);
    if (!list) return;
    if (!object || object->m_pFunction != &command_signature_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction ||
        !is_resource(arguments) || (count_buffer && !is_resource(count_buffer))) {
        list->recorded = E_INVALIDARG;
        return;
    }
    auto* signature = static_cast<CommandSignature*>(object);
    bool bound = false;
    switch (signature->operation) {
    case host::IndirectOperation::Dispatch: bound = !list->render_pass && compute_bound(list); break;
    case host::IndirectOperation::DispatchMesh: bound = mesh_bound(list); break;
    case host::IndirectOperation::Draw: bound = can_draw(list); break;
    case host::IndirectOperation::DrawIndexed: bound = can_draw(list) && list->index_count != 0; break;
    }
    if (!bound) {
        list->recorded = E_INVALIDARG;
        return;
    }
    auto* buffer = static_cast<Resource*>(arguments);
    auto* counter = count_buffer ? static_cast<Resource*>(count_buffer) : nullptr;
    const auto fits = [&](const Resource* resource, UINT64 start, UINT64 bytes) {
        return !resource->ray_scene && resource->device == list->device && resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            resource->heap != D3D12_HEAP_TYPE_READBACK && start % 4 == 0 && start <= resource->desc.Width &&
            bytes <= resource->desc.Width - start;
    };
    if (signature->device != list->device || !fits(buffer, offset, UINT64{count} * signature->stride) ||
        (counter ? !fits(counter, count_offset, sizeof(UINT32)) : count_offset != 0)) {
        list->recorded = E_INVALIDARG;
        return;
    }
    if (count && list->keep(signature) && list->keep(buffer) && (!counter || counter == buffer || list->keep(counter))) {
        list->recorded = host::execute_indirect(list->native.Get(), signature->native.Get(), count, buffer->native, offset,
            counter ? counter->native : nullptr, count_offset);
    }
}
