// The SDK object keeps resources alive while this translation uses native command-list interfaces.
bool barrier_scope(D3D12_COMMAND_LIST_TYPE queue, D3D12_BARRIER_SYNC sync, D3D12_BARRIER_ACCESS access) {
    constexpr UINT copy_sync = D3D12_BARRIER_SYNC_ALL | D3D12_BARRIER_SYNC_COPY;
    constexpr UINT compute_sync = D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_EXECUTE_INDIRECT |
        D3D12_BARRIER_SYNC_NON_PIXEL_SHADING | D3D12_BARRIER_SYNC_ALL_SHADING |
        D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW;
    constexpr UINT draw_sync = D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_INDEX_INPUT |
        D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING |
        D3D12_BARRIER_SYNC_DEPTH_STENCIL | D3D12_BARRIER_SYNC_RENDER_TARGET;
    const bool direct = queue == D3D12_COMMAND_LIST_TYPE_DIRECT;
    const bool copy = queue == D3D12_COMMAND_LIST_TYPE_COPY;
    const UINT allowed = copy_sync | (copy ? 0u : compute_sync) | (direct ? draw_sync : 0u);
    if (sync & ~allowed) return false;
    if (sync == D3D12_BARRIER_SYNC_NONE) return access == D3D12_BARRIER_ACCESS_NO_ACCESS;
    const auto matches = [sync](UINT bits) { return (sync & (bits | D3D12_BARRIER_SYNC_ALL)) != 0; };
    constexpr UINT shading = D3D12_BARRIER_SYNC_ALL_SHADING | D3D12_BARRIER_SYNC_NON_PIXEL_SHADING |
        D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_COMPUTE_SHADING |
        D3D12_BARRIER_SYNC_DRAW;
    switch (access) {
    case D3D12_BARRIER_ACCESS_COMMON: return true;
    case D3D12_BARRIER_ACCESS_COPY_SOURCE:
    case D3D12_BARRIER_ACCESS_COPY_DEST: return matches(D3D12_BARRIER_SYNC_COPY);
    case D3D12_BARRIER_ACCESS_VERTEX_BUFFER: return direct && matches(D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_DRAW);
    case D3D12_BARRIER_ACCESS_INDEX_BUFFER: return direct && matches(D3D12_BARRIER_SYNC_INDEX_INPUT | D3D12_BARRIER_SYNC_DRAW);
    case D3D12_BARRIER_ACCESS_SHADER_RESOURCE: return !copy && matches(shading);
    case D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT: return !copy && matches(D3D12_BARRIER_SYNC_EXECUTE_INDIRECT);
    case D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT:
        return barrier_scope(queue, sync, D3D12_BARRIER_ACCESS_VERTEX_BUFFER) &&
            barrier_scope(queue, sync, D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT);
    case D3D12_BARRIER_ACCESS_UNORDERED_ACCESS: return !copy && matches(shading | D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW);
    case D3D12_BARRIER_ACCESS_RENDER_TARGET: return direct && matches(D3D12_BARRIER_SYNC_RENDER_TARGET | D3D12_BARRIER_SYNC_DRAW);
    case D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE: return direct && matches(D3D12_BARRIER_SYNC_DEPTH_STENCIL | D3D12_BARRIER_SYNC_DRAW);
    default: return false;
    }
}

host::ResourceState legacy_layout(host::BarrierLayout layout, D3D12_COMMAND_LIST_TYPE list_type) {
    using State = host::ResourceState;
    using Layout = host::BarrierLayout;
    switch (layout) {
    case Layout::CopySource: return State::CopySource;
    case Layout::CopyDest: return State::CopyDest;
    case Layout::RenderTarget: return State::RenderTarget;
    case Layout::UnorderedAccess: return State::UnorderedAccess;
    case Layout::DepthWrite: return State::DepthWrite;
    case Layout::ShaderResource: return list_type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? State::ComputeRead : State::ShaderRead;
    case Layout::Common: default: return State::Common;
    }
}

std::optional<host::BarrierLayout> barrier_layout(const Resource& resource, D3D12_COMMAND_LIST_TYPE queue,
    D3D12_BARRIER_LAYOUT layout, D3D12_BARRIER_ACCESS access) {
    using Layout = host::BarrierLayout;
    if (queue == D3D12_COMMAND_LIST_TYPE_COPY && layout != D3D12_BARRIER_LAYOUT_COMMON) return std::nullopt;
    switch (layout) {
    case D3D12_BARRIER_LAYOUT_COMMON:
        if (access == D3D12_BARRIER_ACCESS_COMMON || access == D3D12_BARRIER_ACCESS_NO_ACCESS ||
            (queue == D3D12_COMMAND_LIST_TYPE_COPY &&
                (access == D3D12_BARRIER_ACCESS_COPY_SOURCE || access == D3D12_BARRIER_ACCESS_COPY_DEST))) return Layout::Common;
        break;
    case D3D12_BARRIER_LAYOUT_COPY_SOURCE:
        if (access == D3D12_BARRIER_ACCESS_COPY_SOURCE) return Layout::CopySource;
        break;
    case D3D12_BARRIER_LAYOUT_COPY_DEST:
        if (access == D3D12_BARRIER_ACCESS_COPY_DEST) return Layout::CopyDest;
        break;
    case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
        if (access == D3D12_BARRIER_ACCESS_SHADER_RESOURCE &&
            !(resource.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return Layout::ShaderResource;
        break;
    case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
        if (access == D3D12_BARRIER_ACCESS_RENDER_TARGET &&
            (resource.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) return Layout::RenderTarget;
        break;
    case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
        if (access == D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE && portable_depth_target(resource.desc)) return Layout::DepthWrite;
        break;
    case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
        if (access == D3D12_BARRIER_ACCESS_UNORDERED_ACCESS &&
            (resource.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return Layout::UnorderedAccess;
        break;
    default: break;
    }
    return std::nullopt;
}

bool barrier_subresources(const Resource& resource, const D3D12_BARRIER_SUBRESOURCE_RANGE& range) {
    const UINT mips = resource.desc.MipLevels;
    const UINT slices = resource.desc.DepthOrArraySize;
    if (!range.NumMipLevels) return range.IndexOrFirstMipLevel == UINT_MAX || range.IndexOrFirstMipLevel < mips * slices;
    // The staged device creates only single-plane formats.
    return range.FirstPlane == 0 && range.NumPlanes == 1 &&
        range.IndexOrFirstMipLevel < mips && range.NumMipLevels <= mips - range.IndexOrFirstMipLevel &&
        range.FirstArraySlice < slices && range.NumArraySlices && range.NumArraySlices <= slices - range.FirstArraySlice;
}

HRESULT legacy_texture_barrier(Commands& list, Resource& resource, const D3D12_TEXTURE_BARRIER& entry,
    host::BarrierLayout from, host::BarrierLayout to) {
    using State = host::ResourceState;
    if (list.type == D3D12_COMMAND_LIST_TYPE_COPY) return E_NOTIMPL;
    const auto before = legacy_layout(from, list.type);
    const auto after = legacy_layout(to, list.type);
    if (before == after) {
        if (before == State::UnorderedAccess) return host::uav_barrier(list.native.Get(), resource.native);
        // Legacy transitions cannot express same-state write or general execution dependencies.
        return E_NOTIMPL;
    }
    const auto& range = entry.Subresources;
    if (!range.NumMipLevels) return host::transition(list.native.Get(), resource.native, before, after, range.IndexOrFirstMipLevel);
    const UINT mips = resource.desc.MipLevels;
    if (range.NumMipLevels == mips && range.NumArraySlices == resource.desc.DepthOrArraySize) {
        return host::transition(list.native.Get(), resource.native, before, after, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    }
    for (UINT slice = 0; slice < range.NumArraySlices; ++slice) {
        for (UINT mip = 0; mip < range.NumMipLevels; ++mip) {
            const UINT index = (range.FirstArraySlice + slice) * mips + range.IndexOrFirstMipLevel + mip;
            const HRESULT status = host::transition(list.native.Get(), resource.native, before, after, index);
            if (FAILED(status)) return status;
        }
    }
    return S_OK;
}

Resource* barrier_resource(Commands& list, ID3D12Resource* resource, D3D12_RESOURCE_DIMENSION dimension) {
    if (!is_resource(resource)) return nullptr;
    auto* result = static_cast<Resource*>(resource);
    return !result->ray_scene && result->device == list.device && result->heap == D3D12_HEAP_TYPE_DEFAULT &&
        result->desc.Dimension == dimension ? result : nullptr;
}

template<class Entry> host::BarrierScopes barrier_scopes(const Entry& entry) {
    return {static_cast<UINT>(entry.SyncBefore), static_cast<UINT>(entry.SyncAfter),
            static_cast<UINT>(entry.AccessBefore), static_cast<UINT>(entry.AccessAfter)};
}

template<class Entry> bool barrier_uav_order(const Entry& entry) {
    return entry.AccessBefore == D3D12_BARRIER_ACCESS_UNORDERED_ACCESS &&
        entry.AccessAfter == D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
}

template<class Entry> bool valid_barrier_scopes(const Commands& list, const Entry& entry) {
    return barrier_scope(list.type, entry.SyncBefore, entry.AccessBefore) &&
        barrier_scope(list.type, entry.SyncAfter, entry.AccessAfter);
}

HRESULT translate_global_barrier(Commands& list, const D3D12_GLOBAL_BARRIER& entry, host::EnhancedBarrier* native) {
    if (!valid_barrier_scopes(list, entry)) return E_INVALIDARG;
    if (native) { *native = {barrier_scopes(entry), nullptr, {}}; return S_OK; }
    return barrier_uav_order(entry) ? host::uav_barrier(list.native.Get(), nullptr) : E_NOTIMPL;
}

HRESULT translate_buffer_barrier(Commands& list, const D3D12_BUFFER_BARRIER& entry, host::EnhancedBarrier* native) {
    auto* buffer = barrier_resource(list, entry.pResource, D3D12_RESOURCE_DIMENSION_BUFFER);
    if (!buffer || entry.Offset || (entry.Size != UINT64_MAX && entry.Size != buffer->desc.Width) ||
        !valid_barrier_scopes(list, entry)) return E_INVALIDARG;
    constexpr UINT texture_access = D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
    const UINT access = entry.AccessBefore | entry.AccessAfter;
    if ((access & texture_access) || ((access & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) &&
        !(buffer->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) return E_INVALIDARG;
    if (!list.keep(buffer)) return list.recorded;
    if (native) { *native = {barrier_scopes(entry), buffer->native, {}}; return S_OK; }
    // A legacy buffer transition has a required prior resource state. An access
    // scope doesn't establish that state, so emulate only UAV ordering here.
    return barrier_uav_order(entry) ? host::uav_barrier(list.native.Get(), buffer->native) : E_NOTIMPL;
}

HRESULT translate_texture_barrier(Commands& list, const D3D12_TEXTURE_BARRIER& entry, host::EnhancedBarrier* native) {
    auto* texture = barrier_resource(list, entry.pResource, D3D12_RESOURCE_DIMENSION_TEXTURE2D);
    if (!texture || texture->feedback_pair || !valid_barrier_scopes(list, entry) ||
        !barrier_subresources(*texture, entry.Subresources)) return E_INVALIDARG;
    const auto before = barrier_layout(*texture, list.type, entry.LayoutBefore, entry.AccessBefore);
    const auto after = barrier_layout(*texture, list.type, entry.LayoutAfter, entry.AccessAfter);
    if (!before || !after || entry.Flags != D3D12_TEXTURE_BARRIER_FLAG_NONE) return E_NOTIMPL;
    if (list.render_pass && (list.pass_has_attachment(texture) ||
        (*before != host::BarrierLayout::RenderTarget && *before != host::BarrierLayout::CopyDest) ||
        *after != host::BarrierLayout::ShaderResource)) return E_INVALIDARG;
    if (!list.keep(texture, Commands::PlacementAccess::State)) return list.recorded;
    if (!native) return legacy_texture_barrier(list, *texture, entry, *before, *after);
    const auto& range = entry.Subresources;
    const host::TextureBarrier target{*before, *after, range.IndexOrFirstMipLevel, range.NumMipLevels,
        range.FirstArraySlice, range.NumArraySlices, range.FirstPlane, range.NumPlanes};
    *native = {barrier_scopes(entry), texture->native, target};
    return S_OK;
}

template<class Entry>
HRESULT record_barrier_group(Commands& list, host::BarrierKind kind, UINT count, const Entry* entries,
                             HRESULT (*translate)(Commands&, const Entry&, host::EnhancedBarrier*)) {
    if (!count) return S_OK;
    if (!entries) return E_INVALIDARG;
    if (!list.enhanced) {
        for (UINT i = 0; i < count; ++i) {
            const HRESULT status = translate(list, entries[i], nullptr);
            if (FAILED(status)) return status;
        }
        return S_OK;
    }
    std::array<host::EnhancedBarrier, 8> inline_items{};
    std::vector<host::EnhancedBarrier> overflow;
    auto* native = inline_items.data();
    if (count > inline_items.size()) {
        try { overflow.resize(count); }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        native = overflow.data();
    }
    for (UINT i = 0; i < count; ++i) {
        const HRESULT status = translate(list, entries[i], native + i);
        if (FAILED(status)) return status;
    }
    return host::enhanced_barriers(list.enhanced.Get(), kind, native, count);
}

void D3DAPI record_enhanced_barriers(ID3D12GraphicsCommandList7* value, UINT count, const D3D12_BARRIER_GROUP* groups) {
    auto& list = *static_cast<Commands*>(value);
    if (list.closed) invalid_void_call();
    if (FAILED(list.recorded)) return;
    if (count && !groups) { list.recorded = E_INVALIDARG; return; }
    for (UINT i = 0; i < count && SUCCEEDED(list.recorded); ++i) {
        const auto& group = groups[i];
        if (group.NumBarriers && group.Type != D3D12_BARRIER_TYPE_TEXTURE && !list.outside_render_pass()) return;
        switch (group.Type) {
        case D3D12_BARRIER_TYPE_GLOBAL:
            list.recorded = record_barrier_group(list, host::BarrierKind::Global, group.NumBarriers, group.pGlobalBarriers, translate_global_barrier);
            break;
        case D3D12_BARRIER_TYPE_BUFFER:
            list.recorded = record_barrier_group(list, host::BarrierKind::Buffer, group.NumBarriers, group.pBufferBarriers, translate_buffer_barrier);
            break;
        case D3D12_BARRIER_TYPE_TEXTURE:
            list.recorded = record_barrier_group(list, host::BarrierKind::Texture, group.NumBarriers, group.pTextureBarriers, translate_texture_barrier);
            break;
        default: list.recorded = E_NOTIMPL; break;
        }
    }
}
