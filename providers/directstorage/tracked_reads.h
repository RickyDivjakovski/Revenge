#pragma once

#include <unknwn.h>

struct DSTORAGE_REQUEST;
struct IDStorageStatusArrayX;
struct ID3D12Fence;

// Project-private streaming capability, obtained from a staged file queue.
struct __declspec(uuid("da014524-ef95-43a9-88b8-a333f5594414")) IRevengeStorageTrackedReads : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SubmitRead(const DSTORAGE_REQUEST* request, IDStorageStatusArrayX* result,
        UINT32 index, ID3D12Fence* ready, UINT64 value) = 0;
};

// Admits the same tracked request without forcing submission. The queue's
// regular automatic/manual submission policy still applies. Cancellation and
// close return ERROR_OPERATION_ABORTED per read and signal its readiness fence.
struct __declspec(uuid("8f3a4cb1-8594-43a5-a96b-4e4b79ee8a15")) IRevengeStorageTrackedReads1 : IRevengeStorageTrackedReads {
    virtual HRESULT STDMETHODCALLTYPE EnqueueRead(const DSTORAGE_REQUEST* request, IDStorageStatusArrayX* result,
        UINT32 index, ID3D12Fence* ready, UINT64 value) = 0;
};
