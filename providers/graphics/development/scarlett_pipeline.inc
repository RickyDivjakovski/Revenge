// Objects declared by the Scarlett SDK retain their own function tables.
// The native pipeline sees only explicitly translated portable descriptors.
template<class Base> struct PipelineChild : Base {
    explicit PipelineChild(Device* device) : Base{}, device(device) { device->AddRef(); }
    ~PipelineChild() { native.Reset(); device->Release(); }
    Device* device;
    ComPtr<IUnknown> native;
    std::atomic<ULONG> references{1};
};

struct RootSignature : PipelineChild<ID3D12RootSignature> {
    using PipelineChild::PipelineChild;
    host::RootLayout layout{};
    host::RootIdentity identity;
};
struct Pipeline : PipelineChild<ID3D12PipelineState> {
    using PipelineChild::PipelineChild;
    ComPtr<RootSignature> root;
    bool compute = false;
    bool mesh = false;
    UINT vertex_extent = 0;
    UINT instance_extent = 0;
    UINT root_cbv_bytes = 0;
    std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> formats{};
    DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
};
struct CommandSignature : PipelineChild<ID3D12CommandSignature> {
    using PipelineChild::PipelineChild;
    UINT stride = 0;
    host::IndirectOperation operation{};
};

bool is_compute_root(host::RootLayout layout) {
    return layout == host::RootLayout::ComputeUav || layout == host::RootLayout::ComputeUavConstants ||
        layout == host::RootLayout::ComputeUavCbv || layout == host::RootLayout::ComputeUavSrv ||
        layout == host::RootLayout::ComputeTextureOutput || layout == host::RootLayout::ComputeMinMipFeedback ||
        layout == host::RootLayout::ComputeUavCbvTable;
}

bool is_graphics_root(host::RootLayout layout) {
    return layout == host::RootLayout::VertexInput || layout == host::RootLayout::VertexInputCbv || layout == host::RootLayout::VertexTexture ||
        layout == host::RootLayout::VertexTextureSampler;
}

D3D12RootSignature_Function_Table root_functions = [] {
    D3D12RootSignature_Function_Table table{};
    guard_root(table);
    auto& child = table.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<RootSignature, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12RootSignature>,
        retain<RootSignature>, release<RootSignature>};
    child.GetDevice = child_device<RootSignature>;
    return table;
}();

D3D12PipelineState_Function_Table pipeline_functions = [] {
    D3D12PipelineState_Function_Table table{};
    guard_pipeline(table);
    auto& child = table.PageableFunction.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<Pipeline, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12PipelineState>,
        retain<Pipeline>, release<Pipeline>};
    child.GetDevice = child_device<Pipeline>;
    return table;
}();

D3D12CommandSignature_Function_Table command_signature_functions = [] {
    D3D12CommandSignature_Function_Table table{};
    auto& child = table.PageableFunction.DeviceChildFunction;
    guard_object(child.ObjectFunction);
    child.ObjectFunction.UnknownFunction = {
        query<CommandSignature, IGraphicsUnknown, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12CommandSignature>,
        retain<CommandSignature>, release<CommandSignature>};
    child.GetDevice = child_device<CommandSignature>;
    return table;
}();

HRESULT D3DAPI create_command_signature(ID3D12Device* value, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                        ID3D12RootSignature* root, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12CommandSignature)) return E_NOINTERFACE;
    if (!desc || !desc->pArgumentDescs || !desc->NumArgumentDescs || desc->ByteStride % 4) return E_INVALIDARG;
    if (root || desc->NodeMask > 1 || desc->NumArgumentDescs != 1) return E_NOTIMPL;
    host::IndirectOperation operation{};
    UINT required = 0;
    switch (desc->pArgumentDescs[0].Type) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
        operation = host::IndirectOperation::Dispatch;
        required = sizeof(D3D12_DISPATCH_ARGUMENTS);
        break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
        operation = host::IndirectOperation::Draw;
        required = sizeof(D3D12_DRAW_ARGUMENTS);
        break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
        operation = host::IndirectOperation::DrawIndexed;
        required = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
        operation = host::IndirectOperation::DispatchMesh;
        required = sizeof(D3D12_DISPATCH_MESH_ARGUMENTS);
        break;
    default: return E_NOTIMPL;
    }
    if (desc->ByteStride < required) return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    ComPtr<CommandSignature> signature;
    signature.Attach(new (std::nothrow) CommandSignature(device));
    if (!signature) return E_OUTOFMEMORY;
    signature->m_pFunction = &command_signature_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    signature->m_DisableCollectiveRefCount = 1;
    signature->stride = desc->ByteStride;
    signature->operation = operation;
    const HRESULT status = host::create_indirect_signature(device->native, operation, signature->stride, &signature->native);
    if (SUCCEEDED(status)) *out = static_cast<ID3D12CommandSignature*>(signature.Detach());
    return status;
}

RootSignature* checked_root(Device* owner, ID3D12RootSignature* value) {
    if (!value || value->m_pFunction != &root_functions.DeviceChildFunction.ObjectFunction.UnknownFunction) return nullptr;
    auto* root = static_cast<RootSignature*>(value);
    return root->device == owner ? root : nullptr;
}

Pipeline* checked_pipeline(Device* owner, ID3D12PipelineState* value) {
    if (!value || value->m_pFunction != &pipeline_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction) return nullptr;
    auto* pipeline = static_cast<Pipeline*>(value);
    return pipeline->device == owner ? pipeline : nullptr;
}

HRESULT D3DAPI create_root_signature(ID3D12Device* value, UINT node, const void* blob, SIZE_T bytes, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12RootSignature)) return E_NOINTERFACE;
    if (!blob || !bytes || node > 1) return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    ComPtr<RootSignature> root;
    root.Attach(new (std::nothrow) RootSignature(device));
    if (!root) return E_OUTOFMEMORY;
    root->m_pFunction = &root_functions.DeviceChildFunction.ObjectFunction.UnknownFunction;
    root->m_DisableCollectiveRefCount = 1;
    const HRESULT status = host::create_root(device->native, {blob, bytes}, root->layout, root->identity, &root->native);
    if (SUCCEEDED(status)) *out = static_cast<ID3D12RootSignature*>(root.Detach());
    return status;
}

HRESULT create_pipeline(Device* device, RootSignature* root, bool compute, ComPtr<IUnknown>& native, void** out,
                        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* graphics = nullptr, UINT vertex_extent = 0,
                        UINT instance_extent = 0, bool mesh = false, UINT root_cbv_bytes = 0) {
    auto* pipeline = new (std::nothrow) Pipeline(device);
    if (!pipeline) return E_OUTOFMEMORY;
    pipeline->m_pFunction = &pipeline_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction;
    pipeline->m_DisableCollectiveRefCount = 1;
    pipeline->root = root;
    pipeline->compute = compute;
    pipeline->mesh = mesh;
    if (graphics) {
        std::copy_n(graphics->RTVFormats, graphics->NumRenderTargets, pipeline->formats.begin());
        pipeline->depth_format = graphics->DSVFormat;
    }
    pipeline->vertex_extent = vertex_extent;
    pipeline->instance_extent = instance_extent;
    pipeline->root_cbv_bytes = root_cbv_bytes;
    pipeline->native = std::move(native);
    *out = static_cast<ID3D12PipelineState*>(pipeline);
    return S_OK;
}

UINT vertex_element_bytes(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM: return 4;
    case DXGI_FORMAT_R32G32_FLOAT: return 8;
    case DXGI_FORMAT_R32G32B32_FLOAT: return 12;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 0;
    }
}

bool blend_alpha_factor(D3D12_BLEND factor) {
    return factor == D3D12_BLEND_ZERO || factor == D3D12_BLEND_ONE ||
        (factor >= D3D12_BLEND_SRC_ALPHA && factor <= D3D12_BLEND_INV_DEST_ALPHA);
}

bool blend_operation(D3D12_BLEND_OP op) {
    return op >= D3D12_BLEND_OP_ADD && op <= D3D12_BLEND_OP_REV_SUBTRACT;
}

bool translate_color_blend(const D3D12_RENDER_TARGET_BLEND_DESC& target, host::ColorTarget& out) {
    if (target.LogicOpEnable || target.RenderTargetWriteMask > D3D12_COLOR_WRITE_ENABLE_ALL) return false;
    out.write_mask = target.RenderTargetWriteMask;
    if (!target.BlendEnable) return true;
    if (target.SrcBlend < D3D12_BLEND_ZERO || target.SrcBlend > D3D12_BLEND_INV_DEST_COLOR ||
        target.DestBlend < D3D12_BLEND_ZERO || target.DestBlend > D3D12_BLEND_INV_DEST_COLOR ||
        !blend_alpha_factor(target.SrcBlendAlpha) || !blend_alpha_factor(target.DestBlendAlpha) ||
        !blend_operation(target.BlendOp) || !blend_operation(target.BlendOpAlpha)) return false;
    out.blend = {static_cast<UINT>(target.SrcBlend), static_cast<UINT>(target.DestBlend),
        static_cast<UINT>(target.BlendOp), static_cast<UINT>(target.SrcBlendAlpha),
        static_cast<UINT>(target.DestBlendAlpha), static_cast<UINT>(target.BlendOpAlpha)};
    return true;
}

HRESULT D3DAPI create_graphics_pso(ID3D12Device* value, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12PipelineState)) return E_NOINTERFACE;
    if (!desc || !desc->VS.pShaderBytecode || !desc->VS.BytecodeLength || !desc->PS.pShaderBytecode || !desc->PS.BytecodeLength) return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    auto* root = checked_root(device, desc->pRootSignature);
    if (!root) return E_INVALIDARG;
    const auto& raster = desc->RasterizerState;
    const auto& blend = desc->BlendState;
    const auto& depth = desc->DepthStencilState;
    if (depth.StencilEnable || (depth.DepthEnable ?
        (desc->DSVFormat != DXGI_FORMAT_D32_FLOAT || depth.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ALL ||
         depth.DepthFunc < D3D12_COMPARISON_FUNC_NEVER || depth.DepthFunc > D3D12_COMPARISON_FUNC_ALWAYS) :
        desc->DSVFormat != DXGI_FORMAT_UNKNOWN)) return E_NOTIMPL;
    if (!is_graphics_root(root->layout) ||
        desc->Flags != D3D12_PIPELINE_STATE_FLAG_NONE ||
        desc->NodeMask > 1 || desc->DS.BytecodeLength || desc->HS.BytecodeLength || desc->GS.BytecodeLength ||
        desc->CachedPSO.CachedBlobSizeInBytes || desc->StreamOutput.NumEntries || desc->StreamOutput.NumStrides ||
        !desc->NumRenderTargets || desc->NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality ||
        desc->SampleMask != UINT_MAX || desc->PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE ||
        desc->IBStripCutValue != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED || raster.FillMode != D3D12_FILL_MODE_SOLID ||
        raster.CullMode < D3D12_CULL_MODE_NONE || raster.CullMode > D3D12_CULL_MODE_BACK ||
        raster.DepthBias || raster.DepthBiasClamp || raster.SlopeScaledDepthBias || raster.MultisampleEnable ||
        raster.AntialiasedLineEnable || raster.ForcedSampleCount || raster.ConservativeRaster ||
        blend.AlphaToCoverageEnable) return E_NOTIMPL;
    std::array<host::ColorTarget, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
    for (UINT i = 0; i < desc->NumRenderTargets; ++i) {
        const auto format = desc->RTVFormats[i];
        if (format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM) return E_NOTIMPL;
        targets[i].format = static_cast<UINT>(format);
        if ((i == 0 || blend.IndependentBlendEnable) && !translate_color_blend(blend.RenderTarget[i], targets[i])) return E_NOTIMPL;
    }
    host::VertexElement elements[32]{};
    if (!desc->InputLayout.pInputElementDescs || !desc->InputLayout.NumElements || desc->InputLayout.NumElements > 32) return E_NOTIMPL;
    UINT extents[2]{};
    UINT next_offset[2]{};
    for (UINT i = 0; i < desc->InputLayout.NumElements; ++i) {
        const auto& input = desc->InputLayout.pInputElementDescs[i];
        const auto slot = input.InputSlot;
        const UINT bytes = vertex_element_bytes(input.Format);
        if (!bytes || !input.SemanticName || slot > 1 || input.InstanceDataStepRate != slot ||
            input.InputSlotClass != (slot ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA :
                D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA)) return E_NOTIMPL;
        const UINT offset = input.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? next_offset[slot] : input.AlignedByteOffset;
        if (offset > 2048 - bytes) return E_NOTIMPL;
        elements[i] = {input.SemanticName, input.SemanticIndex, static_cast<UINT>(input.Format), offset, slot, slot};
        next_offset[slot] = offset + bytes;
        extents[slot] = std::max(extents[slot], next_offset[slot]);
    }
    if (!extents[0]) return E_NOTIMPL;
    const host::GraphicsPipeline config{
        {desc->VS.pShaderBytecode, desc->VS.BytecodeLength}, {desc->PS.pShaderBytecode, desc->PS.BytecodeLength},
        elements, desc->InputLayout.NumElements, desc->NumRenderTargets, targets, static_cast<UINT>(raster.CullMode),
        raster.FrontCounterClockwise, raster.DepthClipEnable, !!blend.IndependentBlendEnable,
        depth.DepthEnable ? static_cast<UINT>(depth.DepthFunc) : 0};
    UINT cbv_bytes = 0;
    if (root->layout == host::RootLayout::VertexInputCbv) {
        const HRESULT status = host::root_cbv_bytes(config.vertex, cbv_bytes);
        if (FAILED(status)) return status;
    }
    ComPtr<IUnknown> native;
    const HRESULT status = host::create_graphics_pipeline(device->native, root->native.Get(), root->identity, config, &native);
    return FAILED(status) ? status : create_pipeline(device, root, false, native, out, desc, extents[0], extents[1], false, cbv_bytes);
}

HRESULT D3DAPI create_compute_pso(ID3D12Device* value, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12PipelineState)) return E_NOINTERFACE;
    if (!desc || !desc->CS.pShaderBytecode || !desc->CS.BytecodeLength) return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    auto* root = checked_root(device, desc->pRootSignature);
    if (!root) return E_INVALIDARG;
    if (!is_compute_root(root->layout) ||
        desc->NodeMask > 1 ||
        desc->Flags != D3D12_PIPELINE_STATE_FLAG_NONE || desc->CachedPSO.CachedBlobSizeInBytes) return E_NOTIMPL;
    const host::Shader shader{desc->CS.pShaderBytecode, desc->CS.BytecodeLength};
    UINT cbv_bytes = 0;
    if (root->layout == host::RootLayout::ComputeUavCbv || root->layout == host::RootLayout::ComputeUavCbvTable) {
        const HRESULT status = host::root_cbv_bytes(shader, cbv_bytes);
        if (FAILED(status)) return status;
    }
    ComPtr<IUnknown> native;
    const HRESULT status = host::create_compute_pipeline(device->native, root->native.Get(), root->identity, shader, &native);
    return FAILED(status) ? status : create_pipeline(device, root, true, native, out, nullptr, 0, 0, false, cbv_bytes);
}

template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class T>
bool read_subobject(const unsigned char*& current, size_t& remaining, T& out) {
    PipelineStreamItem<Type, T> item;
    if (remaining < sizeof item) return false;
    std::memcpy(&item, current, sizeof item);
    out = item.value;
    current += sizeof item;
    remaining -= sizeof item;
    return true;
}

HRESULT D3DAPI create_mesh_pipeline(ID3D12Device2* value, const D3D12_PIPELINE_STATE_STREAM_DESC* stream, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12PipelineState)) return E_NOINTERFACE;
    if (!stream || !stream->pPipelineStateSubobjectStream || !stream->SizeInBytes) return E_INVALIDARG;
    auto* device = static_cast<Device*>(value);
    if (!host::mesh_shader_tier(device->native)) return E_NOTIMPL;
    auto* current = static_cast<const unsigned char*>(stream->pPipelineStateSubobjectStream);
    size_t remaining = stream->SizeInBytes;
    ID3D12RootSignature* root_handle = nullptr;
    D3D12_SHADER_BYTECODE amplification{}, mesh{}, pixel{};
    D3D12_RT_FORMAT_ARRAY targets{};
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    D3D12_RASTERIZER_DESC raster{};
    raster.FillMode = D3D12_FILL_MODE_SOLID;
    raster.CullMode = D3D12_CULL_MODE_BACK;
    raster.DepthClipEnable = TRUE;
    DXGI_SAMPLE_DESC samples{1, 0};
    UINT seen = 0;
    while (remaining) {
        if (remaining < sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE)) return E_INVALIDARG;
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
        std::memcpy(&type, current, sizeof type);
        if (static_cast<UINT>(type) >= 32) return E_NOTIMPL;
        const UINT bit = 1u << static_cast<UINT>(type);
        if (seen & bit) return E_INVALIDARG;
        seen |= bit;
        bool ok = false;
#define REVENGE_STREAM_ITEM(kind, destination) case kind: ok = read_subobject<kind>(current, remaining, destination); break
        switch (type) {
        REVENGE_STREAM_ITEM(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root_handle);
        REVENGE_STREAM_ITEM(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, mesh);
        REVENGE_STREAM_ITEM(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, amplification);
        REVENGE_STREAM_ITEM(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, pixel);
        REVENGE_STREAM_ITEM(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, targets);
        REVENGE_STREAM_ITEM(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, topology);
        REVENGE_STREAM_ITEM(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, raster);
        REVENGE_STREAM_ITEM(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, samples);
        default: return E_NOTIMPL;
        }
#undef REVENGE_STREAM_ITEM
        if (!ok) return E_INVALIDARG;
    }
    auto* root = checked_root(device, root_handle);
    if (!root || !mesh.pShaderBytecode || !mesh.BytecodeLength || !pixel.pShaderBytecode || !pixel.BytecodeLength ||
        (!amplification.pShaderBytecode != !amplification.BytecodeLength)) return E_INVALIDARG;
    const auto format = targets.RTFormats[0];
    if ((root->layout != host::RootLayout::Empty && root->layout != host::RootLayout::MeshTexture) || targets.NumRenderTargets != 1 ||
        (format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_R8G8B8A8_UNORM) ||
        topology != D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE || samples.Count != 1 || samples.Quality ||
        raster.FillMode != D3D12_FILL_MODE_SOLID || raster.CullMode < D3D12_CULL_MODE_NONE ||
        raster.CullMode > D3D12_CULL_MODE_BACK || raster.DepthBias || raster.DepthBiasClamp || raster.SlopeScaledDepthBias ||
        raster.MultisampleEnable || raster.AntialiasedLineEnable || raster.ForcedSampleCount || raster.ConservativeRaster) return E_NOTIMPL;
    const host::MeshPipeline config{{amplification.pShaderBytecode, amplification.BytecodeLength},
        {mesh.pShaderBytecode, mesh.BytecodeLength}, {pixel.pShaderBytecode, pixel.BytecodeLength},
        static_cast<UINT>(format), static_cast<UINT>(raster.CullMode), !!raster.FrontCounterClockwise, !!raster.DepthClipEnable};
    ComPtr<IUnknown> native;
    const HRESULT status = host::create_mesh_pipeline(device->native, root->native.Get(), root->identity, config, &native);
    if (FAILED(status)) return status;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC layout{};
    layout.NumRenderTargets = 1;
    layout.RTVFormats[0] = format;
    return create_pipeline(device, root, false, native, out, &layout, 0, 0, true);
}

HRESULT D3DAPI create_compute_pso_x(ID3D12Device* value, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, UINT count,
    const D3D12XBOX_EXTENDED_COMPUTE_PIPELINE_STATE_DESC*, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    return count ? E_NOTIMPL : create_compute_pso(value, desc, iid, out);
}

HRESULT D3DAPI create_graphics_pso_x(ID3D12Device* value, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, UINT count,
    const D3D12XBOX_EXTENDED_GRAPHICS_PIPELINE_STATE_DESC*, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    return count ? E_NOTIMPL : create_graphics_pso(value, desc, iid, out);
}
