#pragma once

#include <windows.h>
#include <unknwn.h>

// Win32 COM interfaces cross this boundary as IUnknown. Each implementation
// queries its own SDK's types before using any native graphics object.
#ifdef REVENGE_GRAPHICS_EXPORTS
#define REVENGE_GRAPHICS __declspec(dllexport)
#else
#define REVENGE_GRAPHICS __declspec(dllimport)
#endif
extern "C" {
REVENGE_GRAPHICS HRESULT WINAPI RevengeOwnsDevelopmentSurface(IUnknown* swap, IUnknown* queue);
REVENGE_GRAPHICS HRESULT WINAPI RevengeInteropWaitDevelopmentFrame(IUnknown* swap, DWORD timeout, UINT64* token);
REVENGE_GRAPHICS HRESULT WINAPI RevengeInteropSubmitDevelopmentFrame(
    IUnknown* swap, IUnknown* plane, IUnknown* commands, IUnknown* allocator, UINT64 token);
REVENGE_GRAPHICS HRESULT WINAPI RevengeInteropPresentDevelopmentResource(
    IUnknown* swap, IUnknown* plane, UINT64 token, const RECT* crop);
}
#undef REVENGE_GRAPHICS
