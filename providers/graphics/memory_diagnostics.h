#pragma once

#include <windows.h>

enum class RevengeGraphicsMemoryClass { Upload, Readback, Device, Texture, CopyScratch, RootSignature, Pipeline, DescriptorHeap, PlacedHeap, Count };

struct RevengeGraphicsMemoryClassStats {
    UINT64 live_bytes;
    UINT64 peak_bytes;
    UINT64 live_resources;
    UINT64 created;
    UINT64 released;
};

struct RevengeGraphicsMemorySegment {
    HRESULT status;
    UINT64 usage_bytes;
    UINT64 budget_bytes;
};

// Development diagnostics. Tracked resource sizes and OS memory figures have
// different scopes. Only the budget figures describe OS-accounted residency.
struct RevengeGraphicsMemorySnapshot {
    RevengeGraphicsMemoryClassStats classes[static_cast<unsigned>(RevengeGraphicsMemoryClass::Count)];
    UINT64 live_bytes;
    UINT64 peak_bytes;
    UINT64 queued_batches;
    UINT64 evicted_resources;
    UINT64 cached_scratch_bytes;
    UINT64 cached_scratch_resources;
    UINT64 reused_scratch_resources;
    UINT64 scratch_cache_limit;
    HRESULT process_status;
    UINT64 working_set_bytes;
    UINT64 private_commit_bytes;
    RevengeGraphicsMemorySegment local;
    RevengeGraphicsMemorySegment nonlocal;
};
