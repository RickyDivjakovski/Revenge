#pragma once

// The D3D12 stream aligns each whole subobject to a pointer boundary.
template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class T>
struct alignas(void*) PipelineStreamItem {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    T value{};
};
