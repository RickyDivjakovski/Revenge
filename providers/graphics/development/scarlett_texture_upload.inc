// Private DirectStorage staging for the existing SDK copy submission path.
struct RevengeTextureUploadArena {
    struct Range {
        UINT64 ticket = 0, begin = 0, end = 0, ready = 0;
        D3D12_SUBRESOURCE_FOOTPRINT footprint{};
        ResourceUse copied;
    };

    ~RevengeTextureUploadArena() {
        if (storage) storage->Close();
        if (mapped) {
            const D3D12_RANGE written{0, static_cast<SIZE_T>(capacity)};
            upload->Unmap(0, &written);
        }
        // Queued copies retain the upload resource and their destinations.
    }

    Range* find(UINT64 ticket) {
        const auto live = std::find_if(ordered.begin(), ordered.end(), [&](UINT index) { return ranges[index].ticket == ticket; });
        return live == ordered.end() ? nullptr : &ranges[*live];
    }

    void erase(UINT index) {
        ordered.erase(std::find(ordered.begin(), ordered.end(), index));
        ranges[index] = {};
    }

    std::optional<UINT64> fit(UINT64 start, UINT64 bytes, UINT64 alignment) const {
        const auto aligned = [alignment](UINT64 offset) -> std::optional<UINT64> {
            const UINT64 mask = alignment - 1;
            if (offset > UINT64_MAX - mask) return std::nullopt;
            return (offset + mask) & ~mask;
        };
        auto candidate = aligned(start);
        for (const UINT index : ordered) {
            const auto& range = ranges[index];
            if (!candidate) return std::nullopt;
            if (*candidate >= range.end) continue;
            if (*candidate <= range.begin && bytes <= range.begin - *candidate) return candidate;
            candidate = aligned(range.end);
        }
        if (candidate && *candidate <= capacity && bytes <= capacity - *candidate) return candidate;
        return std::nullopt;
    }

    HRESULT retire_copies() {
        std::optional<UINT64> retired;
        for (const UINT index : ordered) {
            const auto& copied = ranges[index].copied;
            if (!copied.fence) continue;
            if (!retired) retired = host::completed_value(copied.fence.get());
            if (*retired == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        }
        if (retired) {
            const auto live = std::remove_if(ordered.begin(), ordered.end(), [&](UINT index) {
                auto& range = ranges[index];
                if (!range.copied.fence || range.copied.value > *retired) return false;
                range = {};
                return true;
            });
            if (live != ordered.end()) {
                ordered.erase(live, ordered.end());
                // Return the completed lists' scratch leases before recording a
                // copy from the recycled range.
                RetiredLists batches;
                std::lock_guard submit(queue->submit_lock);
                queue->reap(batches);
            }
        }
        return S_OK;
    }

    HRESULT check(const Range& range, RevengeTextureUploadPhase phase, HANDLE event) const {
        if (phase == RevengeTextureUploadPhase::Copy) {
            if (!range.copied.fence) return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
            const auto done = host::completed_value(range.copied.fence.get());
            if (done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
            if (done >= range.copied.value) return S_OK;
            const HRESULT status = event ? host::event_on_completion(range.copied.fence.get(), range.copied.value, event) : S_OK;
            return FAILED(status) ? status : E_PENDING;
        }
        const auto done = ready->GetCompletedValue();
        if (done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        const HRESULT result = completion->GetHResult(static_cast<UINT>(&range - ranges.data()));
        if (done >= range.ready || (FAILED(result) && result != E_PENDING)) return result;
        const HRESULT status = event ? ready->SetEventOnCompletion(range.ready, event) : S_OK;
        return FAILED(status) ? status : E_PENDING;
    }

    HRESULT open_copy_list(Range& range, ComPtr<ID3D12GraphicsCommandList>& commands) {
        auto& allocator = allocators[&range - ranges.data()];
        const auto type = queue->desc.Type;
        auto* device = queue->device;
        const HRESULT status = allocator ? allocator->Reset() :
            device->CreateCommandAllocator(type, IID_GRAPHICS_PPV_ARGS(allocator.GetAddressOf()));
        if (FAILED(status)) return status;
        return device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_GRAPHICS_PPV_ARGS(commands.GetAddressOf()));
    }

    HRESULT submit_copy_list(ID3D12GraphicsCommandList* commands, ResourceUse& copied) {
        const HRESULT status = commands->Close();
        if (FAILED(status)) return status;
        ID3D12CommandList* batches[]{commands};
        return submit_commands(queue.Get(), 1, batches, &copied);
    }

    std::mutex lock;
    ComPtr<Queue> queue;
    ComPtr<ID3D12Resource> upload;
    ComPtr<IDStorageQueueX> storage;
    ComPtr<IRevengeStorageTrackedReads> tracked_reads;
    ComPtr<IDStorageStatusArrayX> completion;
    ComPtr<ID3D12Fence> ready;
    std::vector<Range> ranges;
    std::vector<UINT> ordered;
    std::vector<ComPtr<ID3D12CommandAllocator>> allocators;
    unsigned char* mapped = nullptr;
    UINT64 capacity = 0, cursor = 0, storage_value = 0;
};

namespace {
std::atomic<UINT64> upload_ticket{1};
constexpr UINT upload_tile_bytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;

Queue* upload_queue(ID3D12CommandQueue* value) {
    return value && value->m_pFunction == &queue_functions.PageableFunction.DeviceChildFunction.ObjectFunction.UnknownFunction ?
        static_cast<Queue*>(value) : nullptr;
}

bool valid_upload_footprint(const D3D12_SUBRESOURCE_FOOTPRINT& shape, UINT bytes) {
    const auto format = texture_format(shape.Format);
    if (!format.block || shape.Depth != 1 || !shape.Width || !shape.Height ||
        shape.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || shape.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        shape.Width % format.block || shape.Height % format.block || shape.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) return false;
    const UINT row = (shape.Width / format.block) * format.bytes;
    const UINT rows = shape.Height / format.block;
    return shape.RowPitch >= row && bytes >= UINT64{rows - 1} * shape.RowPitch + row &&
        bytes <= UINT64{rows} * shape.RowPitch && bytes <= DSTORAGE_MAX_DESTINATION_SIZE;
}
}

HRESULT WINAPI RevengeCreateScarlettTextureUploadArena(ID3D12CommandQueue* value, IDStorageFactoryX* factory,
    UINT64 capacity, UINT ranges, RevengeTextureUploadArena** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto* queue = upload_queue(value);
    if (!queue || (queue->desc.Type != D3D12_COMMAND_LIST_TYPE_COPY && queue->desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) || !factory ||
        capacity < D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || !ranges || ranges >= DSTORAGE_MAX_QUEUE_CAPACITY)
        return E_INVALIDARG;
    try {
        auto arena = std::make_unique<RevengeTextureUploadArena>();
        arena->capacity = capacity;
        arena->queue = queue;
        arena->ranges.resize(ranges);
        arena->ordered.reserve(ranges);
        arena->allocators.resize(ranges);
        DSTORAGE_QUEUE_DESC storage{};
        storage.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
        storage.Priority = DSTORAGE_PRIORITY_NORMAL;
        storage.Capacity = static_cast<UINT16>((std::max)(UINT{DSTORAGE_MIN_QUEUE_CAPACITY}, ranges + 1));
        HRESULT status = factory->CreateQueue(&storage, IID_PPV_ARGS(arena->storage.GetAddressOf()));
        if (FAILED(status)) return status;
        status = arena->storage.As(&arena->tracked_reads);
        if (FAILED(status)) return status;
        status = factory->CreateStatusArray(ranges, "Texture upload ranges", IID_PPV_ARGS(arena->completion.GetAddressOf()));
        if (FAILED(status)) return status;
        auto* device = queue->device;
        status = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_GRAPHICS_PPV_ARGS(arena->ready.GetAddressOf()));
        if (FAILED(status)) return status;
        D3D12_HEAP_PROPERTIES memory{};
        memory.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = capacity;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        status = device->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_GRAPHICS_PPV_ARGS(arena->upload.GetAddressOf()));
        if (FAILED(status)) return status;
        const D3D12_RANGE no_read{};
        void* mapped = nullptr;
        status = arena->upload->Map(0, &no_read, &mapped);
        if (FAILED(status)) return status;
        arena->mapped = static_cast<unsigned char*>(mapped);
        *out = arena.release();
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}

void WINAPI RevengeDestroyScarlettTextureUploadArena(RevengeTextureUploadArena* arena) { delete arena; }

namespace {
enum class UploadEncoding { Raw, Zlib, SparseTile };

HRESULT enqueue_upload_read(RevengeTextureUploadArena* arena, IDStorageFileX* file,
    UINT64 file_offset, UINT source_bytes, const D3D12_SUBRESOURCE_FOOTPRINT* footprint, UINT bytes,
    UploadEncoding encoding, UINT64 alignment, UINT64 offset, RevengeTextureUploadRange* out) {
    if (!out) return E_POINTER;
    *out = {};
    const bool zlib = encoding == UploadEncoding::Zlib;
    const bool tiled = encoding == UploadEncoding::SparseTile;
    if (!arena || !file ||
        (tiled ? arena->queue->desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT
               : !footprint || !valid_upload_footprint(*footprint, bytes)) ||
        !source_bytes || (zlib && source_bytes >= bytes) || file_offset > UINT64_MAX - source_bytes ||
        bytes > arena->capacity || alignment < D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || (alignment & (alignment - 1)) ||
        (offset != UINT64_MAX && ((offset & (alignment - 1)) || offset > arena->capacity || bytes > arena->capacity - offset)))
        return E_INVALIDARG;
    std::lock_guard lock(arena->lock);
    HRESULT status = arena->retire_copies();
    if (FAILED(status)) return status;
    const auto free = std::find_if(arena->ranges.begin(), arena->ranges.end(), [](const auto& range) { return !range.ticket; });
    if (free == arena->ranges.end()) return E_PENDING;
    const bool automatic = offset == UINT64_MAX;
    if (automatic) {
        auto candidate = arena->fit(arena->cursor, bytes, alignment);
        if (!candidate && arena->cursor) candidate = arena->fit(0, bytes, alignment);
        if (!candidate) return E_PENDING;
        offset = *candidate;
    }
    const auto next = std::lower_bound(arena->ordered.begin(), arena->ordered.end(), offset,
        [&](UINT index, UINT64 begin) { return arena->ranges[index].begin < begin; });
    const UINT64 end = offset + bytes;
    if ((next != arena->ordered.end() && arena->ranges[*next].begin < end) ||
        (next != arena->ordered.begin() && arena->ranges[*std::prev(next)].end > offset)) return E_PENDING;
    if (arena->storage_value == UINT64_MAX - 1) return E_UNEXPECTED;
    UINT64 ticket = upload_ticket.load(std::memory_order_relaxed);
    do {
        if (ticket == UINT64_MAX) return E_UNEXPECTED;
    } while (!upload_ticket.compare_exchange_weak(ticket, ticket + 1, std::memory_order_relaxed));

    const UINT index = static_cast<UINT>(free - arena->ranges.begin());
    DSTORAGE_REQUEST read{};
    read.Options.ZlibDecompress = zlib;
    read.File = file;
    read.FileOffset = file_offset;
    read.Destination = arena->mapped + offset;
    read.SourceSize = source_bytes;
    read.DestinationSize = bytes;
    const UINT64 ready = arena->storage_value + 1;
    status = arena->tracked_reads->SubmitRead(&read, arena->completion.Get(), index, arena->ready.Get(), ready);
    if (FAILED(status)) return status;
    arena->storage_value = ready;
    *free = {ticket, offset, end, ready, footprint ? *footprint : D3D12_SUBRESOURCE_FOOTPRINT{}, {}};
    arena->ordered.insert(next, index);
    if (automatic) arena->cursor = end;
    *out = {ticket, offset};
    return S_OK;
}
}

HRESULT WINAPI RevengeEnqueueScarlettTextureRead(RevengeTextureUploadArena* arena, IDStorageFileX* file,
    UINT64 file_offset, const D3D12_SUBRESOURCE_FOOTPRINT* footprint, UINT bytes, UINT64 alignment,
    UINT64 offset, RevengeTextureUploadRange* out) {
    return enqueue_upload_read(arena, file, file_offset, bytes, footprint, bytes, UploadEncoding::Raw,
        alignment, offset, out);
}

HRESULT WINAPI RevengeEnqueueScarlettTextureZlibRead(RevengeTextureUploadArena* arena, IDStorageFileX* file,
    UINT64 file_offset, UINT compressed_bytes, const D3D12_SUBRESOURCE_FOOTPRINT* footprint,
    UINT decoded_bytes, UINT64 alignment, UINT64 offset, RevengeTextureUploadRange* out) {
    return enqueue_upload_read(arena, file, file_offset, compressed_bytes, footprint, decoded_bytes,
        UploadEncoding::Zlib, alignment, offset, out);
}

HRESULT WINAPI RevengeEnqueueScarlettTileRead(RevengeTextureUploadArena* arena, IDStorageFileX* file,
    UINT64 file_offset, UINT64 offset, RevengeTextureUploadRange* out) {
    return enqueue_upload_read(arena, file, file_offset, upload_tile_bytes, nullptr, upload_tile_bytes,
        UploadEncoding::SparseTile, upload_tile_bytes, offset, out);
}

HRESULT WINAPI RevengeCheckScarlettTextureUpload(RevengeTextureUploadArena* arena, UINT64 ticket,
    RevengeTextureUploadPhase phase, HANDLE event) {
    if (!arena || (phase != RevengeTextureUploadPhase::Storage && phase != RevengeTextureUploadPhase::Copy)) return E_INVALIDARG;
    std::lock_guard lock(arena->lock);
    const auto* range = arena->find(ticket);
    return range ? arena->check(*range, phase, event) : E_INVALIDARG;
}

HRESULT WINAPI RevengeCopyScarlettTextureRead(RevengeTextureUploadArena* arena, UINT64 ticket,
    ID3D12Resource* texture, UINT subresource, ID3D12CommandQueue* consumer) {
    const RevengeTextureUploadCopy read{ticket, texture, subresource};
    return RevengeCopyScarlettTextureReads(arena, 1, &read, consumer);
}

HRESULT WINAPI RevengeCopyScarlettTextureReads(RevengeTextureUploadArena* arena, UINT count,
    const RevengeTextureUploadCopy* reads, ID3D12CommandQueue* consumer) {
    if (!arena || !count || !reads || count >= DSTORAGE_MAX_QUEUE_CAPACITY) return E_INVALIDARG;
    auto* copy = arena->queue.Get();
    const bool packed = copy->desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT;
    auto* next = consumer ? upload_queue(consumer) : nullptr;
    if (consumer && (!next || next->device != copy->device)) return E_INVALIDARG;
    std::lock_guard lock(arena->lock);
    std::shared_ptr<host::Fence> owner;
    if (packed) {
        std::lock_guard submit(copy->submit_lock);
        owner = copy->completion;
        if (!owner) return E_INVALIDARG;
    }
    using Range = RevengeTextureUploadArena::Range;
    std::array<Range*, 4> inline_ranges{};
    std::vector<Range*> overflow;
    if (count > inline_ranges.size()) {
        try { overflow.resize(count); }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    }
    auto** reserved = overflow.empty() ? inline_ranges.data() : overflow.data();
    auto* device = copy->device;
    for (UINT i = 0; i < count; ++i) {
        const auto& read = reads[i];
        const bool shared = read.source == RevengeTextureUploadSource::Shared;
        if (!is_resource(read.texture) || (!shared && read.source != RevengeTextureUploadSource::Exclusive))
            return E_INVALIDARG;
        const auto* target = static_cast<const Resource*>(read.texture);
        if (target->device != device || target->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            read.subresource >= subresource_count(target->desc) ||
            !(packed ? shader_texture_layout(*target) : portable_texture_layout(target->desc))) return E_INVALIDARG;
        if (packed && (!target->sparse || target->sparse->queue_fence != owner ||
            read.subresource < target->sparse->standard_mips || read.source_box)) return E_INVALIDARG;
        if (std::any_of(reads, reads + i, [&](const auto& prior) {
            return (prior.ticket == read.ticket && (!shared || prior.source != RevengeTextureUploadSource::Shared)) ||
                (prior.texture == read.texture && prior.subresource == read.subresource);
        })) return E_INVALIDARG;
        auto* range = arena->find(read.ticket);
        if (!range || range->copied.fence) return E_INVALIDARG;
        const auto& footprint = range->footprint;
        if (footprint.Format != target->desc.Format) return E_INVALIDARG;
        const auto source_extent = std::pair{footprint.Width, footprint.Height};
        if (read.source_box) {
            const auto target_extent = texture_extent(target->desc, read.subresource);
            host::TextureRegion bounds{};
            if (!whole_texture_region(read.destination_x, read.destination_y, read.source_box, source_extent, target_extent) &&
                !texture_region(read.destination_x, read.destination_y, read.source_box, source_extent, target_extent,
                    texture_format(footprint.Format).block, bounds)) return E_INVALIDARG;
        } else {
            const auto shape = texture_level(target->desc, read.subresource);
            if (read.destination_x || read.destination_y || source_extent != std::pair{shape.Width, shape.Height})
                return E_INVALIDARG;
        }
        const HRESULT status = arena->check(*range, RevengeTextureUploadPhase::Storage, nullptr);
        if (FAILED(status)) return status;
        reserved[i] = range;
    }
    ComPtr<ID3D12GraphicsCommandList> commands;
    HRESULT status = arena->open_copy_list(*reserved[0], commands);
    if (FAILED(status)) return status;
    for (UINT i = 0; i < count; ++i) {
        D3D12_TEXTURE_COPY_LOCATION from{arena->upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint = {reserved[i]->begin, reserved[i]->footprint};
        const auto& read = reads[i];
        D3D12_TEXTURE_COPY_LOCATION to{read.texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.SubresourceIndex = read.subresource;
        D3D12_RESOURCE_BARRIER state{};
        if (packed) {
            state.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            state.Transition = {read.texture, read.subresource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            commands->ResourceBarrier(1, &state);
        }
        commands->CopyTextureRegion(&to, read.destination_x, read.destination_y, 0, &from, read.source_box);
        if (packed) {
            std::swap(state.Transition.StateBefore, state.Transition.StateAfter);
            commands->ResourceBarrier(1, &state);
        }
    }
    ResourceUse copied;
    status = arena->submit_copy_list(commands.Get(), copied);
    if (copied.fence) {
        for (UINT i = 0; i < count; ++i) if (!reserved[i]->copied.fence) reserved[i]->copied = copied;
    }
    if (FAILED(status) || !next || next == copy) return status;
    RetiredLists retired;
    std::lock_guard submit(next->submit_lock);
    next->reap(retired);
    const auto done = host::completed_value(copied.fence.get());
    if (done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    return done >= copied.value ? S_OK : host::wait(next->native, copied.fence.get(), copied.value);
}

HRESULT WINAPI RevengeCopyScarlettTileRead(RevengeTextureUploadArena* arena, UINT64 ticket,
    ID3D12Resource* texture, UINT mip, UINT x, UINT y) {
    if (!arena || !is_resource(texture) || arena->queue->desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return E_INVALIDARG;
    auto* queue = arena->queue.Get();
    const auto* target = static_cast<const Resource*>(texture);
    if (target->device != queue->device || !target->sparse) return E_INVALIDARG;
    std::lock_guard lock(arena->lock);
    {
        std::lock_guard submit(queue->submit_lock);
        if (target->sparse->queue_fence != queue->completion) return E_INVALIDARG;
    }
    auto* range = arena->find(ticket);
    if (!range || range->copied.fence || range->footprint.Format != DXGI_FORMAT_UNKNOWN) return E_INVALIDARG;
    HRESULT status = arena->check(*range, RevengeTextureUploadPhase::Storage, nullptr);
    if (FAILED(status)) return status;
    ComPtr<ID3D12GraphicsCommandList> commands;
    status = arena->open_copy_list(*range, commands);
    if (FAILED(status)) return status;
    status = RevengeCopyScarlettSparseTile(commands.Get(), texture, mip, x, y, arena->upload.Get(), range->begin, TRUE);
    if (FAILED(status)) return status;
    return arena->submit_copy_list(commands.Get(), range->copied);
}

HRESULT WINAPI RevengeReleaseScarlettTextureRead(RevengeTextureUploadArena* arena, UINT64 ticket) {
    if (!arena) return E_INVALIDARG;
    std::lock_guard lock(arena->lock);
    const auto* range = arena->find(ticket);
    if (!range) return E_INVALIDARG;
    if (range->copied.fence) {
        const HRESULT status = arena->check(*range, RevengeTextureUploadPhase::Copy, nullptr);
        if (FAILED(status)) return status;
    } else {
        const auto done = arena->ready->GetCompletedValue();
        if (done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        const HRESULT storage = arena->completion->GetHResult(static_cast<UINT>(range - arena->ranges.data()));
        if (storage == E_PENDING || (SUCCEEDED(storage) && done < range->ready))
            return E_PENDING;
    }
    arena->erase(static_cast<UINT>(range - arena->ranges.data()));
    return S_OK;
}
