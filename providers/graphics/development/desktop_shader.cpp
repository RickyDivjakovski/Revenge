#include "../desktop_fence.h"
#include "scarlett_interop.h"

#include <d3d12.h>
#include <d3d12shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace revenge::desktop {
static_assert(development::root_cbv_alignment == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

HRESULT root_cbv_bytes(Shader shader, UINT& bytes) {
    Microsoft::WRL::ComPtr<ID3D12ShaderReflection> reflection;
    if (FAILED(D3DReflect(shader.data, shader.bytes, IID_PPV_ARGS(&reflection)))) return E_NOTIMPL;
    D3D12_SHADER_DESC desc{};
    if (FAILED(reflection->GetDesc(&desc))) return E_NOTIMPL;
    for (UINT i = 0; i < desc.BoundResources; ++i) {
        D3D12_SHADER_INPUT_BIND_DESC binding{};
        if (FAILED(reflection->GetResourceBindingDesc(i, &binding))) return E_NOTIMPL;
        if (binding.Type != D3D_SIT_CBUFFER || binding.BindPoint || binding.Space || binding.BindCount != 1) continue;
        auto* buffer = reflection->GetConstantBufferByName(binding.Name);
        D3D12_SHADER_BUFFER_DESC constant{};
        if (!buffer || FAILED(buffer->GetDesc(&constant)) ||
            constant.Type != D3D_CT_CBUFFER || !constant.Size ||
            constant.Size > D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16) return E_NOTIMPL;
        bytes = constant.Size;
        return S_OK;
    }
    return E_NOTIMPL;
}
}
