#pragma once

#include <windows.h>
#include <unknwn.h>
#include <array>
#include <optional>
#include "memory_diagnostics.h"

namespace revenge::desktop {
struct Fence;
struct Device;
struct DirectQueue;
struct BufferTransfer;
struct Resource;
enum class ResourceKind { Upload, Readback, DefaultBuffer, Bgra8Texture, Rgba8Texture, Rgba8StorageTexture, Bc1Texture, Depth32Texture, CopyScratch, UnorderedBuffer };
enum class ResourceState { Common, CopySource, CopyDest, RenderTarget, DepthWrite, GenericRead, UnorderedAccess,
                           ComputeRead, PixelRead, ShaderRead, IndirectArgument, IndirectVertex, IndirectVertexAndComputeRead };
enum class BarrierLayout { Common, CopySource, CopyDest, RenderTarget, DepthWrite, UnorderedAccess, ShaderResource };
struct BarrierScopes { UINT sync_before, sync_after, access_before, access_after; };
struct TextureBarrier {
    BarrierLayout before, after;
    UINT mip_or_index, mips, first_slice, slices, first_plane, planes;
};
enum class BarrierKind { Global, Buffer, Texture };
struct EnhancedBarrier {
    BarrierScopes scopes;
    Resource* resource;
    TextureBarrier texture;
};
struct TextureFootprint { UINT64 offset; UINT width, height, row_pitch, row_bytes, rows; ResourceKind format; };
struct TextureRegion { UINT x, y, left, top, right, bottom; };
struct PlacedHeap;
struct ResidentAllocation {
    Resource* resource = nullptr;
    PlacedHeap* heap = nullptr;
    UINT priority = 0;
    IUnknown* descriptors = nullptr;
};
enum class HeapKind { Buffers, Textures, Targets };
struct ResourceRequirement {
    ResourceKind kind;
    UINT64 width;
    UINT height = 1;
    UINT16 mips = 1;
    UINT16 slices = 1;
    bool render_target = false;
};
struct AllocationSize { UINT64 bytes, alignment; };

enum class RootLayout { Empty, VertexInput, VertexTexture, VertexTextureSampler, MeshTexture, ComputeUav, ComputeUavConstants,
    ComputeUavSrv, ComputeTextureOutput, ComputeMinMipFeedback, VertexInputCbv, ComputeUavCbv, ComputeUavCbvTable };
enum class DescriptorType { RenderTarget, DepthStencil, ShaderResource, Sampler };
struct Sampler {
    UINT filter, address_u, address_v, address_w;
    FLOAT bias, min_lod, max_lod;
};
struct Shader { const void* data; SIZE_T bytes; };
using RootIdentity = std::optional<std::array<unsigned char, 32>>;
struct PipelineCacheStats { UINT64 hits, misses, writes, native_rejections; };
struct VertexElement { const char* semantic; UINT index, format, offset, slot, step; };
struct ColorBlend {
    UINT source, destination, operation;
    UINT source_alpha, destination_alpha, alpha_operation;
};
struct ColorTarget {
    UINT format;
    UINT8 write_mask;
    std::optional<ColorBlend> blend;
};
struct GraphicsPipeline {
    Shader vertex, pixel;
    const VertexElement* elements;
    UINT count, target_count;
    std::array<ColorTarget, 8> targets;
    UINT cull_mode;
    BOOL front_ccw, depth_clip, independent_blend;
    UINT depth_func;
};
struct MeshPipeline {
    Shader amplification, mesh, pixel;
    UINT format, cull_mode;
    BOOL front_ccw, depth_clip;
};
struct Viewport { FLOAT x, y, width, height, min_depth, max_depth; };
enum class AttachmentLoad { Preserve, Clear };
struct PassAttachment {
    SIZE_T descriptor;
    AttachmentLoad load;
    UINT format;
    FLOAT clear[4];
};

HRESULT create_device(Device** out);
void destroy_device(Device* device);
HRESULT device_interface(Device* device, REFIID iid, void** out);
UINT node_count(Device* device);
HRESULT gpu_virtual_address_limits(Device* device, UINT& resource_bits, UINT& process_bits);
bool enhanced_barriers_supported(Device* device);
bool inline_ray_query_supported(Device* device);
bool per_draw_shading_rate_supported(Device* device);
HRESULT set_shading_rate(IUnknown* commands, UINT rate);
UINT mesh_shader_tier(Device* device);
HRESULT event_on_multiple_fences(Device* device, Fence* const* fences, const UINT64* values, UINT count, UINT flags, HANDLE event);
HRESULT get_enhanced_list(IUnknown* list, IUnknown** out);
HRESULT removed_reason(Device* device);
void memory_snapshot(Device* device, RevengeGraphicsMemorySnapshot& result);
void trim_memory(Device* device);
void set_idle_memory_limit(Device* device, UINT64 bytes);
HRESULT create_fence(Device* device, UINT64 initial_value, Fence** out);
void destroy_fence(Fence* fence);
UINT64 completed_value(Fence* fence);
HRESULT signal(Fence* fence, UINT64 value);
HRESULT event_on_completion(Fence* fence, UINT64 value, HANDLE event);
HRESULT get_private_data(Fence* fence, REFGUID key, UINT* size, void* data);
HRESULT set_private_data(Fence* fence, REFGUID key, UINT size, const void* data);
HRESULT set_private_interface(Fence* fence, REFGUID key, const IUnknown* data);
HRESULT set_name(Fence* fence, LPCWSTR name);
HRESULT create_direct_queue(Device* device, DirectQueue** out);
HRESULT create_queue(Device* device, INT type, INT priority, UINT node, DirectQueue** out);
void destroy_queue(DirectQueue* queue);
HRESULT queue_interface(DirectQueue* queue, REFIID iid, void** out);
HRESULT timestamp_frequency(DirectQueue* queue, UINT64* frequency);
HRESULT clock_calibration(DirectQueue* queue, UINT64* gpu, UINT64* cpu);
HRESULT wait(DirectQueue* queue, Fence* fence, UINT64 value);
HRESULT signal(DirectQueue* queue, Fence* fence, UINT64 value);

HRESULT create_resource(Device* device, ResourceKind kind, UINT64 width, UINT height, ResourceState state,
                        bool render_target, Resource** out, const FLOAT* optimized_color = nullptr,
                        BOOL* local_upload = nullptr, UINT16 mip_levels = 1, UINT16 array_size = 1,
                        const FLOAT* optimized_depth = nullptr);
HRESULT create_placed_heap(Device* device, UINT64 bytes, HeapKind kind, PlacedHeap** out, BOOL* reused = nullptr);
AllocationSize resource_requirements(Device* device, UINT count, const ResourceRequirement* resources);
void destroy_placed_heap(PlacedHeap* heap);
HRESULT create_placed_resource(Device* device, PlacedHeap* heap, UINT64 offset, const ResourceRequirement& shape,
                               const FLOAT* clear_color, const FLOAT* clear_depth, Resource** out);
const void* resource_placement(Resource* resource);
HRESULT native_resource(Resource* resource, IUnknown** out);
HRESULT export_native_resource(Resource* resource, IUnknown** out);
void destroy_resource(Resource* resource);
HRESULT map_resource(Resource* resource, const SIZE_T* read, void** out);
void unmap_resource(Resource* resource, const SIZE_T* written);
UINT64 resource_address(Resource* resource);
HRESULT change_residency(Device* device, UINT count, const ResidentAllocation* resources, bool resident);
HRESULT set_residency_priority(Device* device, UINT count, const ResidentAllocation* resources);
HRESULT enqueue_residency(Device* device, UINT flags, UINT count, const ResidentAllocation* resources,
                          Fence* fence, UINT64 value);
HRESULT create_allocator(Device* device, INT type, IUnknown** out);
HRESULT create_commands(Device* device, INT type, IUnknown* allocator, IUnknown** out);
HRESULT reset_allocator(IUnknown* allocator);
HRESULT close_commands(IUnknown* commands);
HRESULT reset_commands(IUnknown* commands, IUnknown* allocator);
HRESULT transition(IUnknown* commands, Resource* resource, ResourceState before, ResourceState after, UINT subresource);
HRESULT enhanced_barriers(IUnknown* native_list7, BarrierKind kind, const EnhancedBarrier* barriers, UINT count);
struct RayInstance {
    float transform[3][4];
    UINT id, mask;
};
HRESULT build_triangle_scene(Device* device, IUnknown* commands, Resource* previous, UINT64 vertices, UINT count, UINT stride,
    UINT64 indices, UINT index_count, UINT index_size, const RayInstance* transforms, UINT instance_count,
    bool updatable, IUnknown* reusable_scratch,
    Resource** scene, UINT64& scene_bytes, IUnknown** scratch, IUnknown** instances);
void create_ray_scene_srv(Device* device, Resource* scene, SIZE_T descriptor);
bool min_mip_feedback_supported(Device* device);
HRESULT create_min_mip_feedback(Device* device, Resource* texture, UINT region, Resource** out);
HRESULT create_feedback_uav(Device* device, Resource* texture, Resource* feedback, SIZE_T descriptor);
HRESULT clear_feedback(Device* device, IUnknown* commands, Resource* texture, Resource* feedback,
    UINT64 descriptor, IUnknown** lifetime);
HRESULT decode_min_mip_feedback(IUnknown* commands, Resource* feedback, Resource* destination);
struct SparseLayout { UINT width, height, standard_mips, packed_tiles; };
struct TileCoordinate { UINT mip, x, y; };
bool sparse_texture_supported(Device* device);
HRESULT create_sparse_texture(Device* device, ResourceKind format, UINT width, UINT height, UINT16 mips,
    UINT capacity, SparseLayout& layout, Resource** out);
bool valid_sparse_tile(Resource* texture, TileCoordinate tile);
HRESULT ensure_sparse_backing(Device* device, Resource* texture);
IUnknown* detach_sparse_backing(Resource* texture);
void update_sparse_mapping(DirectQueue* queue, Resource* texture, TileCoordinate tile, UINT count, UINT slot, bool map);
HRESULT copy_sparse_tile(IUnknown* commands, Resource* texture, TileCoordinate tile, Resource* buffer,
    UINT64 offset, bool upload);
HRESULT activate_resource(IUnknown* commands, Resource* resource, Resource* before = nullptr);
HRESULT uav_barrier(IUnknown* commands, Resource* resource);
HRESULT copy_buffer(IUnknown* commands, Resource* dst, UINT64 dst_offset, Resource* src, UINT64 src_offset, UINT64 bytes);
HRESULT copy_resource(IUnknown* commands, Resource* dst, Resource* src);
HRESULT copy_texture(Device* device, IUnknown* commands, Resource* dst, const TextureFootprint* target,
                     UINT target_subresource, Resource* src, const TextureFootprint* source,
                     UINT source_subresource, IUnknown** scratch, const TextureRegion* region = nullptr);
HRESULT create_root(Device* device, Shader data, RootLayout& layout, RootIdentity& identity, IUnknown** out);
HRESULT root_cbv_bytes(Shader shader, UINT& bytes);
HRESULT create_graphics_pipeline(Device* device, IUnknown* root, const RootIdentity& identity, const GraphicsPipeline& desc, IUnknown** out);
HRESULT create_mesh_pipeline(Device* device, IUnknown* root, const RootIdentity& identity, const MeshPipeline& desc, IUnknown** out);
HRESULT dispatch_mesh(IUnknown* commands, UINT x, UINT y, UINT z);
HRESULT create_compute_pipeline(Device* device, IUnknown* root, const RootIdentity& identity, Shader shader, IUnknown** out);
enum class IndirectOperation { Dispatch, Draw, DrawIndexed, DispatchMesh };
HRESULT create_indirect_signature(Device* device, IndirectOperation operation, UINT stride, IUnknown** out);
HRESULT execute_indirect(IUnknown* commands, IUnknown* signature, UINT count, Resource* arguments, UINT64 offset,
                          Resource* count_buffer, UINT64 count_offset);
PipelineCacheStats pipeline_cache_stats(Device* device);
HRESULT create_descriptor_heap(Device* device, DescriptorType type, UINT count, bool visible,
                               IUnknown** out, SIZE_T* start, UINT64* gpu);
UINT descriptor_stride(Device* device, DescriptorType type);
void create_sampler(Device* device, const Sampler& sampler, SIZE_T address);
void create_rtv(Device* device, Resource* resource, SIZE_T address, UINT mip, UINT first_slice, UINT slices);
void create_dsv(Device* device, Resource* resource, SIZE_T address);
void create_structured_uav(Device* device, Resource* resource, SIZE_T address, UINT64 first, UINT count, UINT stride);
void create_structured_srv(Device* device, Resource* resource, SIZE_T address, UINT64 first, UINT count, UINT stride);
void create_cbv(Device* device, SIZE_T handle, UINT64 address, UINT bytes);
void copy_shader_descriptors(Device* device, UINT count, SIZE_T dest, SIZE_T source);
void create_texture_uav(Device* device, Resource* resource, SIZE_T address, UINT mip, UINT first_slice, UINT slices);
void create_texture_srv(Device* device, Resource* resource, SIZE_T address, UINT first_mip, UINT mips,
                        UINT first_slice, UINT slices);
HRESULT clear_rtv(IUnknown* commands, SIZE_T address, const FLOAT* color, UINT count, const RECT* rects);
HRESULT clear_depth(IUnknown* commands, SIZE_T address, FLOAT depth, UINT count, const RECT* rects);
HRESULT discard_target(IUnknown* commands, Resource* resource);
HRESULT begin_render_pass(IUnknown* commands, UINT count, const PassAttachment* colors, const PassAttachment* depth);
HRESULT end_render_pass(IUnknown* commands);
HRESULT bind_root(IUnknown* commands, IUnknown* root, bool compute);
HRESULT bind_pipeline(IUnknown* commands, IUnknown* pipeline);
HRESULT bind_heaps(IUnknown* commands, IUnknown* resources, IUnknown* samplers);
HRESULT bind_descriptor_table(IUnknown* commands, UINT index, UINT64 handle, bool compute);
HRESULT bind_compute_constant(IUnknown* commands, UINT index, UINT value);
HRESULT bind_root_cbv(IUnknown* commands, UINT index, UINT64 address, bool compute);
HRESULT render_targets(IUnknown* commands, UINT count, const SIZE_T* addresses, SIZE_T depth);
HRESULT viewport(IUnknown* commands, const Viewport& view);
HRESULT scissor(IUnknown* commands, const RECT& rect);
HRESULT triangle_list(IUnknown* commands);
HRESULT vertex_buffer(IUnknown* commands, UINT slot, UINT64 address, UINT bytes, UINT stride);
HRESULT index_buffer(IUnknown* commands, UINT64 address, UINT bytes, bool wide);
HRESULT draw(IUnknown* commands, UINT count, UINT instances, UINT start, UINT first_instance);
HRESULT draw_indexed(IUnknown* commands, UINT count, UINT instances, UINT start, INT base, UINT first_instance);
HRESULT dispatch(IUnknown* commands, UINT x, UINT y, UINT z);
HRESULT execute_lists(DirectQueue* queue, UINT count, IUnknown* const* lists);

HRESULT create_buffer_transfer(Device* device, UINT64 bytes, BufferTransfer** out);
void destroy_buffer_transfer(BufferTransfer* transfer);
void* upload_address(BufferTransfer* transfer);
HRESULT execute(DirectQueue* queue, BufferTransfer* transfer);
HRESULT read_buffer_transfer(BufferTransfer* transfer, void* output, SIZE_T bytes);
}
