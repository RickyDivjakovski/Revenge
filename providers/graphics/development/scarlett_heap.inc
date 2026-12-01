void D3DAPI heap_description(ID3D12Heap* value, D3D12_HEAP_DESC* out) {
    *out = static_cast<ResourceHeap*>(value)->desc;
}

D3D12Heap_Function_Table heap_functions = [] {
    D3D12Heap_Function_Table table{};
    guard_heap(table);
    auto& child = table.PageableFunction.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<ResourceHeap, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12Heap>,
        retain<ResourceHeap>, release<ResourceHeap>};
    child.GetDevice = child_device<ResourceHeap>;
    table.GetDesc = heap_description;
    return table;
}();

ResourceHeap::ResourceHeap(Device* owner, host::PlacedHeap* native, const D3D12_HEAP_DESC& desc)
    : ID3D12Heap{}, device(owner), native(native), desc(desc) {
    m_pFunction = &heap_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    m_DisableCollectiveRefCount = 1;
    device->AddRef();
}

ResourceHeap* checked_heap(Device* owner, IGraphicsUnknown* value) {
    if (!value || value->m_pFunction != &heap_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction) return nullptr;
    auto* heap = static_cast<ResourceHeap*>(value);
    return heap->device == owner ? heap : nullptr;
}

HRESULT create_heap_internal(ID3D12Device* value, const D3D12_HEAP_DESC* desc, REFIID iid, void** out, BOOL* reused) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !desc->SizeInBytes || desc->SizeInBytes % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) return E_INVALIDARG;
    if (iid != __uuidof(ID3D12Heap)) return E_NOINTERFACE;
    const auto& heap = desc->Properties;
    if ((desc->Alignment && desc->Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) || heap.Type != D3D12_HEAP_TYPE_DEFAULT ||
        heap.CreationNodeMask > 1 || heap.VisibleNodeMask > 1 || heap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN ||
        heap.MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN) return E_NOTIMPL;
    host::HeapKind kind{};
    switch (desc->Flags) {
    case D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS: kind = host::HeapKind::Buffers; break;
    case D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES: kind = host::HeapKind::Textures; break;
    case D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES: kind = host::HeapKind::Targets; break;
    default: return E_NOTIMPL;
    }
    if (reused && kind == host::HeapKind::Targets) return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    host::PlacedHeap* native = nullptr;
    BOOL cache_hit = FALSE;
    const HRESULT status = host::create_placed_heap(device->native, desc->SizeInBytes, kind, &native, reused ? &cache_hit : nullptr);
    if (FAILED(status)) return status;
    auto* wrapper = new (std::nothrow) ResourceHeap(device, native, *desc);
    if (!wrapper) { host::destroy_placed_heap(native); return E_OUTOFMEMORY; }
    *out = static_cast<ID3D12Heap*>(wrapper);
    if (reused) *reused = cache_hit;
    return S_OK;
}

HRESULT D3DAPI create_heap(ID3D12Device* value, const D3D12_HEAP_DESC* desc, REFIID iid, void** out) {
    return create_heap_internal(value, desc, iid, out, nullptr);
}

bool placed_buffer_kind(const D3D12_RESOURCE_DESC& desc, host::ResourceKind& kind) {
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR || !desc.Width ||
        desc.Height != 1 || desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1 ||
        desc.SampleDesc.Quality || desc.Format != DXGI_FORMAT_UNKNOWN ||
        (desc.Alignment && desc.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)) return false;
    if (desc.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) kind = host::ResourceKind::UnorderedBuffer;
    else if (desc.Flags == D3D12_RESOURCE_FLAG_NONE) kind = host::ResourceKind::DefaultBuffer;
    else return false;
    return true;
}

bool placement_shape(const D3D12_RESOURCE_DESC& desc, host::ResourceRequirement& shape, D3D12_HEAP_FLAGS& allowed) {
    host::ResourceKind kind{};
    if (placed_buffer_kind(desc, kind)) {
        shape = {kind, desc.Width};
        allowed = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        return true;
    }
    if (portable_depth_target(desc)) {
        shape = {host::ResourceKind::Depth32Texture, desc.Width, desc.Height};
        allowed = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
        return true;
    }
    const bool target = desc.Flags == D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const bool storage = is_storage_texture(desc);
    if (!portable_texture_layout(desc) || (!target && !storage && desc.Flags != D3D12_RESOURCE_FLAG_NONE)) return false;
    kind = storage ? host::ResourceKind::Rgba8StorageTexture : texture_format(desc.Format).kind;
    shape = {kind, desc.Width, desc.Height, desc.MipLevels, desc.DepthOrArraySize, target};
    allowed = target ? D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    return true;
}

D3D12_RESOURCE_ALLOCATION_INFO D3DAPI allocation_info(ID3D12Device* value, UINT mask, UINT count, const D3D12_RESOURCE_DESC* descs) {
    if (mask > 1 || !count || !descs) return {UINT64_MAX, 0};
    try {
        std::vector<host::ResourceRequirement> resources;
        resources.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            host::ResourceRequirement shape{};
            D3D12_HEAP_FLAGS allowed{};
            if (!placement_shape(descs[i], shape, allowed)) return {UINT64_MAX, 0};
            resources.push_back(shape);
        }
        const auto size = host::resource_requirements(static_cast<Device*>(value)->native, count, resources.data());
        return {size.bytes, size.alignment};
    } catch (const std::bad_alloc&) { return {UINT64_MAX, 0}; }
}

HRESULT D3DAPI create_placed_resource(ID3D12Device* value, ID3D12Heap* source, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
                                   D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12Resource)) return E_NOINTERFACE;
    auto* device = static_cast<Device*>(value);
    auto* heap = checked_heap(device, source);
    if (!heap || !desc) return E_INVALIDARG;
    host::ResourceRequirement shape{};
    D3D12_HEAP_FLAGS allowed{};
    if (state != D3D12_RESOURCE_STATE_COMMON || !placement_shape(*desc, shape, allowed)) return E_NOTIMPL;
    const bool depth = shape.kind == host::ResourceKind::Depth32Texture;
    if (heap->desc.Flags != allowed || !(depth ? valid_depth_clear(*desc, clear) : valid_color_clear(*desc, clear))) {
        return E_INVALIDARG;
    }
    host::Resource* native = nullptr;
    const HRESULT status = host::create_placed_resource(device->native, heap->native, offset, shape,
        clear && !depth ? clear->Color : nullptr, clear && depth ? &clear->DepthStencil.Depth : nullptr, &native);
    return FAILED(status) ? status : wrap_resource(device, native, *desc, D3D12_HEAP_TYPE_DEFAULT, out);
}
