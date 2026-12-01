#pragma once

#include <windows.h>

struct ID3D12Fence;
struct IGraphicsUnknown;

namespace revenge::desktop { struct Device; struct DirectQueue; struct Fence; }

namespace revenge::scarlett {
// The returned pointer uses the SDK's Scarlett function-table ABI.
HRESULT create_fence(desktop::Device* device, IGraphicsUnknown* parent, UINT64 initial_value, ID3D12Fence** out);
void retain(ID3D12Fence* fence);
void release(ID3D12Fence* fence);
UINT64 completed_value(ID3D12Fence* fence);
HRESULT signal(ID3D12Fence* fence, UINT64 value);
HRESULT event_on_completion(ID3D12Fence* fence, UINT64 value, HANDLE event);
HRESULT event_on_multiple_fences(desktop::Device* device, ID3D12Fence* const* fences, const UINT64* values,
                                 UINT count, UINT flags, HANDLE event);
desktop::Fence* native_fence(ID3D12Fence* fence);

HRESULT queue_wait(desktop::DirectQueue* queue, ID3D12Fence* fence, UINT64 value);
HRESULT queue_signal(desktop::DirectQueue* queue, ID3D12Fence* fence, UINT64 value);
}
