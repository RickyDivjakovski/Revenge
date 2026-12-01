#pragma once

#include <windows.h>
#include <unknwn.h>
#include "../memory_diagnostics.h"

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;
struct ID3D12Heap;
struct ID3D12GraphicsCommandList;
struct D3D12_HEAP_DESC;
struct D3D12_SUBRESOURCE_FOOTPRINT;
struct D3D12_BOX;
struct IDStorageFactoryX;
struct IDStorageFileX;
namespace revenge::development {
// GPU addresses forwarded to Windows must obey the host alignment.
inline constexpr UINT root_cbv_alignment = 256;
}

struct RevengePipelineCacheStats {
    UINT64 hits, misses, writes, native_rejections;
};
struct RevengeRayInstance {
    float transform[3][4];
    UINT id, mask;
};
struct RevengeSparseLayout {
    UINT tile_width, tile_height, standard_mips, packed_tiles;
};

struct RevengeTextureUploadArena;
struct RevengeTextureUploadRange {
    UINT64 ticket, offset;
};
enum class RevengeTextureUploadSource : UINT { Exclusive, Shared };
struct RevengeTextureUploadCopy {
    UINT64 ticket;
    ID3D12Resource* texture;
    UINT subresource;
    UINT destination_x = 0, destination_y = 0;
    const D3D12_BOX* source_box = nullptr;
    RevengeTextureUploadSource source = RevengeTextureUploadSource::Exclusive;
};
enum class RevengeTextureUploadPhase : UINT { Storage, Copy };

extern "C" {
// Private streaming contract. The arena owns a file queue and a persistently mapped
// upload buffer. Regular textures use a copy queue. Sparse tiles and packed
// mip footprints use their direct owner.
HRESULT WINAPI RevengeCreateScarlettTextureUploadArena(ID3D12CommandQueue* queue, IDStorageFactoryX* storage,
    UINT64 capacity, UINT ranges, RevengeTextureUploadArena** out);
void WINAPI RevengeDestroyScarlettTextureUploadArena(RevengeTextureUploadArena* arena);
// UINT64_MAX selects the next aligned free range. A successful read reserves the
// bytes until copied and retired, or explicitly released after storage finishes.
HRESULT WINAPI RevengeEnqueueScarlettTextureRead(RevengeTextureUploadArena* arena, IDStorageFileX* file,
    UINT64 file_offset, const D3D12_SUBRESOURCE_FOOTPRINT* footprint, UINT bytes, UINT64 alignment,
    UINT64 offset, RevengeTextureUploadRange* out);
// The reserved range covers the decoded footprint. File admission, checksum
// and decompression errors are reported through the same storage result.
HRESULT WINAPI RevengeEnqueueScarlettTextureZlibRead(RevengeTextureUploadArena* arena, IDStorageFileX* file,
    UINT64 file_offset, UINT compressed_bytes, const D3D12_SUBRESOURCE_FOOTPRINT* footprint,
    UINT decoded_bytes, UINT64 alignment, UINT64 offset, RevengeTextureUploadRange* out);
// A tile occupies one aligned 64 KiB range. The caller maps the destination
// tile on the arena's direct queue before submitting the upload.
HRESULT WINAPI RevengeEnqueueScarlettTileRead(RevengeTextureUploadArena* arena, IDStorageFileX* file,
    UINT64 file_offset, UINT64 offset, RevengeTextureUploadRange* out);
HRESULT WINAPI RevengeCopyScarlettTileRead(RevengeTextureUploadArena* arena, UINT64 ticket,
    ID3D12Resource* texture, UINT mip, UINT x, UINT y);
// E_PENDING means work is in flight. An optional event must stay valid until signalled.
HRESULT WINAPI RevengeCheckScarlettTextureUpload(RevengeTextureUploadArena* arena, UINT64 ticket,
    RevengeTextureUploadPhase phase, HANDLE event);
// Submit a complete subresource once storage succeeds. If specified, the consuming
// queue is ordered after the copy before this call returns.
HRESULT WINAPI RevengeCopyScarlettTextureRead(RevengeTextureUploadArena* arena, UINT64 ticket,
    ID3D12Resource* texture, UINT subresource, ID3D12CommandQueue* consumer);
// Copies may use a source box within the staged footprint. A null box selects
// the complete subresource. All copies are checked before the native submission
// and share one retirement value and optional consuming queue wait.
// Every occurrence of a repeated ticket must opt into sharing a read-only source.
// Direct-queue copies accept complete packed mips mapped on that queue and
// leave each mip in COMMON. The caller activates the tail before the upload.
HRESULT WINAPI RevengeCopyScarlettTextureReads(RevengeTextureUploadArena* arena, UINT count,
    const RevengeTextureUploadCopy* reads, ID3D12CommandQueue* consumer);
HRESULT WINAPI RevengeReleaseScarlettTextureRead(RevengeTextureUploadArena* arena, UINT64 ticket);
HRESULT WINAPI RevengeGetScarlettNativeDevice(ID3D12Device* device, IUnknown** out);
HRESULT WINAPI RevengeGetScarlettNativeQueue(ID3D12CommandQueue* queue, IUnknown** out);
HRESULT WINAPI RevengeGetScarlettNativeResource(ID3D12Resource* resource, IUnknown** out);
HRESULT WINAPI RevengeQueryScarlettInlineRayQuery(ID3D12Device* device, BOOL* supported);
// A static scene with one identity instance. The caller supplies non-indexed float3 vertices
// in a shader-readable buffer. Recorded build inputs and output are retained until retirement.
HRESULT WINAPI RevengeRecordScarlettTriangleScene(ID3D12GraphicsCommandList* list, UINT64 first_vertex,
    UINT vertices, UINT stride, ID3D12Resource** scene);
// A static scene with one identity instance. Indices are 16-bit or 32-bit values
// relative to the first vertex; the caller is responsible for their contents.
HRESULT WINAPI RevengeRecordScarlettIndexedTriangleScene(ID3D12GraphicsCommandList* list, UINT64 first_vertex,
    UINT vertices, UINT stride, UINT64 first_index, UINT indices, UINT index_size, ID3D12Resource** scene);
// Updates produce a new scene. Zero vertex fields update only the TLAS instances.
// The caller supplies fence ordering from the previous build and for input vertices.
HRESULT WINAPI RevengeRecordScarlettDynamicTriangleScene(ID3D12GraphicsCommandList* list, ID3D12Resource* previous,
    UINT64 first_vertex, UINT vertices, UINT stride, const RevengeRayInstance* instances, UINT count, ID3D12Resource** scene);
HRESULT WINAPI RevengeCreateScarlettRaySceneSrv(ID3D12Device* device, ID3D12Resource* scene, SIZE_T descriptor);
HRESULT WINAPI RevengeQueryScarlettMinMipFeedback(ID3D12Device* device, BOOL* supported);
// The map starts in UAV state. Decode accepts a COMMON default buffer and restores both states.
HRESULT WINAPI RevengeCreateScarlettMinMipFeedback(ID3D12Device* device, ID3D12Resource* texture, UINT region,
    ID3D12Resource** map, UINT64* decoded_bytes);
HRESULT WINAPI RevengeCreateScarlettFeedbackUav(ID3D12Device* device, ID3D12Resource* map, SIZE_T descriptor);
HRESULT WINAPI RevengeClearScarlettFeedback(ID3D12GraphicsCommandList* list, SIZE_T descriptor);
HRESULT WINAPI RevengeDecodeScarlettMinMipFeedback(ID3D12GraphicsCommandList* list, ID3D12Resource* map,
    ID3D12Resource* destination);
HRESULT WINAPI RevengeQueryScarlettSparseTexture(ID3D12Device* device, BOOL* supported);
// The owner is a direct queue. Pending unmaps return ERROR_BUSY until retirement.
HRESULT WINAPI RevengeCreateScarlettSparseTexture(ID3D12CommandQueue* owner, UINT width, UINT height, UINT16 mips,
    UINT format, UINT capacity, RevengeSparseLayout* layout, ID3D12Resource** texture);
HRESULT WINAPI RevengeSetScarlettSparseTile(ID3D12CommandQueue* owner, ID3D12Resource* texture, UINT mip, UINT x, UINT y,
    BOOL mapped, UINT* physical_slot);
// Maps or unmaps the complete packed tail. Activate the mapping before using ordinary CopyTextureRegion.
HRESULT WINAPI RevengeSetScarlettSparseMipTail(ID3D12CommandQueue* owner, ID3D12Resource* texture, BOOL mapped,
    UINT* first_physical_slot);
HRESULT WINAPI RevengeTrimScarlettSparseBacking(ID3D12CommandQueue* owner, ID3D12Resource* texture);
// Uses a COMMON texture and one 64 KiB-aligned region in an upload or readback buffer.
HRESULT WINAPI RevengeCopyScarlettSparseTile(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, UINT mip,
    UINT x, UINT y, ID3D12Resource* buffer, UINT64 offset, BOOL upload);
HRESULT WINAPI RevengeCreateScarlettDynamicUpload(ID3D12Device* device, UINT64 bytes,
    ID3D12Resource** out, BOOL* gpu_upload);
HRESULT WINAPI RevengeCreateScarlettTransientTextureHeap(ID3D12Device* device, const D3D12_HEAP_DESC* desc,
    ID3D12Heap** out, BOOL* reused);
HRESULT WINAPI RevengeCreateScarlettTransientHeap(ID3D12Device* device, const D3D12_HEAP_DESC* desc,
    ID3D12Heap** out, BOOL* reused);
HRESULT WINAPI RevengeSetScarlettIdleMemoryLimit(ID3D12CommandQueue* queue, UINT64 bytes);
HRESULT WINAPI RevengeGetScarlettMemory(ID3D12CommandQueue* queue, RevengeGraphicsMemorySnapshot* out);
HRESULT WINAPI RevengeGetScarlettPipelineCacheStats(ID3D12Device* device, RevengePipelineCacheStats* out);
HRESULT WINAPI RevengeTrimScarlettMemory(ID3D12CommandQueue* queue);
HRESULT WINAPI RevengeAttachScarlettDevelopmentSurface(ID3D12CommandQueue* queue, IUnknown* swap);
HRESULT WINAPI RevengeSubmitScarlettDevelopmentFrame(ID3D12CommandQueue* queue, IUnknown* plane,
    IUnknown* commands, IUnknown* allocator, UINT64 token);
}
