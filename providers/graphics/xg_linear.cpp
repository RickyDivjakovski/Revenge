#include "xg_linear_abi.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>

namespace revenge::content::staged {
namespace {
constexpr UINT pitch_alignment = 256;
constexpr UINT max_dimension = 16384;
constexpr UINT max_slices = 2048;
static_assert(sizeof(XG_RESOURCE_DESC) == 56 && alignof(XG_RESOURCE_DESC) == 8);
static_assert(sizeof(XG_MIPLEVEL_LAYOUT) == 112 && sizeof(XG_RESOURCE_LAYOUT) == 6976);

struct Format {
    UINT bytes, block;
};

Format format_info(XG_FORMAT format) {
    switch (format) {
    case XG_FORMAT_R8_UNORM: return {1, 1};
    case XG_FORMAT_R8G8B8A8_UNORM:
    case XG_FORMAT_B8G8R8A8_UNORM:
    case XG_FORMAT_R32_FLOAT: return {4, 1};
    case XG_FORMAT_BC1_UNORM: return {8, 4};
    default: return {};
    }
}

UINT divide_up(UINT value, UINT divisor) {
    return (value + divisor - 1) / divisor;
}

HRESULT validate(const XG_RESOURCE_DESC& desc, Format format) {
    if (desc.Dimension == XG_RESOURCE_DIMENSION_BUFFER || !desc.Width || desc.Width > max_dimension ||
        !desc.Height || desc.Height > max_dimension || !desc.DepthOrArraySize || desc.DepthOrArraySize > max_slices ||
        !desc.MipLevels || !desc.SampleDesc.Count) return E_INVALIDARG;
    if (desc.Dimension != XG_RESOURCE_DIMENSION_TEXTURE1D && desc.Dimension != XG_RESOURCE_DIMENSION_TEXTURE2D)
        return E_NOTIMPL;
    if (desc.Dimension == XG_RESOURCE_DIMENSION_TEXTURE1D && desc.Height != 1) return E_INVALIDARG;
    UINT levels = 1;
    for (UINT extent = (std::max)(static_cast<UINT>(desc.Width), desc.Height); extent > 1; extent >>= 1) ++levels;
    if (desc.MipLevels > levels) return E_INVALIDARG;
    if (!format.bytes || desc.Alignment || desc.MiscFlags || desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality ||
        (desc.Dimension == XG_RESOURCE_DIMENSION_TEXTURE1D && format.block != 1)) return E_NOTIMPL;
    return S_OK;
}

class LinearTexture final : public XGTextureAddressComputer {
public:
    LinearTexture(const XG_RESOURCE_DESC& desc, Format format) {
        layout_.Dimension = desc.Dimension;
        layout_.MipLevels = desc.MipLevels;
        layout_.Planes = 1;
        layout_.BaseAlignmentBytes = pitch_alignment;
        auto& plane = layout_.Plane[0];
        plane.Usage = XG_PLANE_USAGE_DEFAULT;
        plane.BytesPerElement = format.bytes;
        plane.StandardMipCount = desc.MipLevels;
        plane.BaseAlignmentBytes = pitch_alignment;
        for (UINT level = desc.MipLevels; level-- != 0;) {
            auto& mip = plane.MipLayout[level];
            const UINT divisor = 1u << level;
            const UINT width = static_cast<UINT>(desc.Width);
            const UINT padded_width = divide_up(divide_up(width, divisor), format.block);
            mip.WidthPixels = (std::max)(1u, width >> level);
            mip.HeightPixels = (std::max)(1u, desc.Height >> level);
            mip.WidthElements = divide_up(mip.WidthPixels, format.block);
            mip.HeightElements = divide_up(mip.HeightPixels, format.block);
            mip.PitchBytes = divide_up(padded_width * format.bytes, pitch_alignment) * pitch_alignment;
            mip.PaddedWidthElements = mip.PitchBytes / format.bytes;
            mip.PitchPixels = mip.PaddedWidthElements * format.block;
            mip.PaddedHeightElements = divide_up(divide_up(desc.Height, divisor), format.block);
            mip.DepthOrArraySize = mip.PaddedDepthOrArraySize = desc.DepthOrArraySize;
            mip.AlignmentBytes = pitch_alignment;
            mip.SampleCount = mip.SliceDepthElements = 1;
            mip.SwizzleMode = XG_SWIZZLE_MODE_LINEAR;
            mip.OffsetBytes = plane.SliceSizeBytes;
            mip.SizeBytes = mip.Slice2DSizeBytes = UINT64{mip.PitchBytes} * mip.PaddedHeightElements;
            plane.SliceSizeBytes += mip.SizeBytes;
        }
        layout_.SizeBytes = plane.SizeBytes = plane.SliceSizeBytes * desc.DepthOrArraySize;
    }

    ULONG __cdecl AddRef() override { return ++references_; }
    ULONG __cdecl Release() override {
        const ULONG left = --references_;
        if (!left) delete this;
        return left;
    }

    HRESULT __cdecl GetResourceLayout(XG_RESOURCE_LAYOUT* out) override {
        if (!out) return E_POINTER;
        *out = layout_;
        return S_OK;
    }
    UINT64 GetResourceSizeBytes() override { return layout_.SizeBytes; }
    UINT64 GetResourceBaseAlignmentBytes() override { return layout_.BaseAlignmentBytes; }
    UINT64 __cdecl GetMipLevelOffsetBytes(UINT32 plane, UINT32 mip) override {
        return plane || mip >= layout_.MipLevels ? UINT64_MAX : layout_.Plane[0].MipLayout[mip].OffsetBytes;
    }

    UINT64 __cdecl GetTexelElementOffsetBytes(UINT32 plane, UINT32 mip, UINT64 x, UINT32 y,
        UINT32 slice, UINT32 sample, UINT32* bit) override {
        if (plane || mip >= layout_.MipLevels || sample) return UINT64_MAX;
        const auto& format = layout_.Plane[0];
        const auto& level = format.MipLayout[mip];
        if (x >= level.WidthElements || y >= level.HeightElements || slice >= level.DepthOrArraySize) return UINT64_MAX;
        if (bit) *bit = 0;
        return slice * format.SliceSizeBytes + level.OffsetBytes + UINT64{y} * level.PitchBytes + x * format.BytesPerElement;
    }

    HRESULT __cdecl CopyIntoSubresource(void* tiled, UINT32 plane, UINT32 subresource, const void* linear,
        UINT32 row_pitch, UINT32 slice_pitch) override {
        return transfer(tiled, linear, plane, subresource, row_pitch, slice_pitch, true);
    }
    HRESULT __cdecl CopyFromSubresource(void* linear, UINT32 plane, UINT32 subresource, UINT32 sample,
        const void* tiled, UINT32 row_pitch, UINT32 slice_pitch) override {
        return sample ? E_INVALIDARG : transfer(linear, tiled, plane, subresource, row_pitch, slice_pitch, false);
    }

    HRESULT __cdecl GetTexelCoordinate(UINT64, UINT32*, UINT32*, UINT64*, UINT32*, UINT32*, UINT32*) override {
        return E_NOTIMPL;
    }
    HRESULT __cdecl GetResourceTiling(UINT32*, XG_PACKED_MIP_DESC*, XG_TILE_SHAPE*, UINT32*,
        UINT32, XG_SUBRESOURCE_TILING*) override { return E_FAIL; }
    HRESULT GetTextureViewDescriptor(UINT32, XG_DESCRIPTOR_TEXTURE_VIEW*) override { return E_NOTIMPL; }
    bool IsTiledResource() const override { return false; }

    HRESULT GetSwizzlePatternInfo(UINT32 plane, XG_SWIZZLE_PATTERN_INFO* out) const override {
        if (!out) return E_POINTER;
        if (plane) return E_INVALIDARG;
        *out = {UINT32_MAX, pitch_alignment / layout_.Plane[0].BytesPerElement, 1, 1};
        return S_OK;
    }

private:
    HRESULT transfer(void* destination, const void* source, UINT32 plane, UINT32 subresource,
        UINT32 row_pitch, UINT32 slice_pitch, bool into) const {
        const auto& data = layout_.Plane[0];
        if (plane || !destination || !source || subresource >= layout_.MipLevels * data.MipLayout[0].DepthOrArraySize)
            return E_INVALIDARG;
        const auto& level = data.MipLayout[subresource % layout_.MipLevels];
        const UINT row_bytes = level.WidthElements * data.BytesPerElement;
        const UINT64 used = UINT64{level.HeightElements - 1} * row_pitch + row_bytes;
        if (row_bytes > row_pitch || used > slice_pitch) return E_INVALIDARG;
        const UINT64 start = (subresource / layout_.MipLevels) * data.SliceSizeBytes + level.OffsetBytes;
        auto* to = static_cast<unsigned char*>(destination) + (into ? start : 0);
        const auto* from = static_cast<const unsigned char*>(source) + (into ? 0 : start);
        const UINT source_pitch = into ? row_pitch : level.PitchBytes;
        const UINT destination_pitch = into ? level.PitchBytes : row_pitch;
        const UINT64 tiled_bytes = UINT64{level.HeightElements - 1} * level.PitchBytes + row_bytes;
        const auto src = reinterpret_cast<uintptr_t>(from), dst = reinterpret_cast<uintptr_t>(to);
        if (src <= dst ? dst - src < (into ? used : tiled_bytes) : src - dst < (into ? tiled_bytes : used))
            return E_INVALIDARG;
        for (UINT row = 0; row < level.HeightElements; ++row) {
            std::memcpy(to + UINT64{row} * destination_pitch, from + UINT64{row} * source_pitch, row_bytes);
        }
        return S_OK;
    }

    std::atomic<ULONG> references_{1};
    XG_RESOURCE_LAYOUT layout_{};
};
}

extern "C" HRESULT __cdecl XGCreateTextureComputer(const XG_RESOURCE_DESC* desc, XGTextureAddressComputer** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_INVALIDARG;
    const auto format = format_info(desc->Format);
    const HRESULT status = validate(*desc, format);
    if (FAILED(status)) return status;
    if (desc->Layout != XG_TEXTURE_LAYOUT_ROW_MAJOR && desc->Layout != XG_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR &&
        !(desc->Dimension == XG_RESOURCE_DIMENSION_TEXTURE1D && desc->Layout == XG_TEXTURE_LAYOUT_UNKNOWN)) return E_NOTIMPL;
    *out = new (std::nothrow) LinearTexture(*desc, format);
    return *out ? S_OK : E_OUTOFMEMORY;
}

extern "C" HRESULT __cdecl XGSuggestSwizzleMode(const XG_RESOURCE_DESC* desc, XG_SUGGEST_SWIZZLE_MODE_FLAGS flags,
    XG_TEXTURE_LAYOUT* out) {
    if (!out) return E_POINTER;
    *out = XG_TEXTURE_LAYOUT_UNKNOWN;
    if (!desc || (flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE &&
        flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_PERFORMANCE &&
        flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT)) return E_INVALIDARG;
    const HRESULT status = validate(*desc, format_info(desc->Format));
    if (FAILED(status)) return status;
    if (desc->Dimension != XG_RESOURCE_DIMENSION_TEXTURE1D ||
        (desc->Layout != XG_TEXTURE_LAYOUT_UNKNOWN && desc->Layout != XG_TEXTURE_LAYOUT_ROW_MAJOR &&
         desc->Layout != XG_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR)) return E_NOTIMPL;
    *out = XG_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR;
    return S_OK;
}
}
