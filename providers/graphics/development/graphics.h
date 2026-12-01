#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>

#ifdef REVENGE_GRAPHICS_EXPORTS
#define REVENGE_GRAPHICS __declspec(dllexport)
#else
#define REVENGE_GRAPHICS __declspec(dllimport)
#endif

// Source-level Windows development ABI. D3D12 and DXGI objects use the
// Windows SDK ABI. The frame token belongs to one surface and one presentation.
extern "C" {
struct RevengeGameWindow;
REVENGE_GRAPHICS HRESULT WINAPI RevengeOpenGameWindow(
    const wchar_t* executable, INT width, INT height, BOOL visible, RevengeGameWindow** state, HWND* window);
REVENGE_GRAPHICS void WINAPI RevengeCloseGameWindow(RevengeGameWindow* state);
REVENGE_GRAPHICS BOOL WINAPI RevengeGameWindowClosing(const RevengeGameWindow* state);
REVENGE_GRAPHICS UINT64 WINAPI RevengeGameWindowSplashMilliseconds(const RevengeGameWindow* state);
// A minimized window sleeps until a drawable client extent returns or close returns E_ABORT.
REVENGE_GRAPHICS HRESULT WINAPI RevengeWaitGameWindowExtent(const RevengeGameWindow* state, INT* width, INT* height);
// Release the application's swap chain before restoring native startup painting.
REVENGE_GRAPHICS void WINAPI RevengeShowGameWindowStartupError(const RevengeGameWindow* state, const char* message, BOOL wait);
REVENGE_GRAPHICS HRESULT WINAPI RevengeCreateDevelopmentDevice(
    IUnknown* adapter, D3D_FEATURE_LEVEL level, REFIID iid, void** device);
REVENGE_GRAPHICS HRESULT WINAPI RevengeCreateDevelopmentSwapChain(
    IDXGIFactory2* factory, ID3D12CommandQueue* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** swap);
REVENGE_GRAPHICS HRESULT WINAPI RevengeResizeDevelopmentSwapChain(
    IDXGISwapChain3* swap, UINT buffers, UINT width, UINT height, DXGI_FORMAT format, UINT flags);
REVENGE_GRAPHICS HRESULT WINAPI RevengeFinishDevelopmentFrames(IDXGISwapChain3* swap);
REVENGE_GRAPHICS HRESULT WINAPI RevengeWaitDevelopmentFrame(
    IDXGISwapChain3* swap, DWORD timeout, UINT64* token);
REVENGE_GRAPHICS HRESULT WINAPI RevengeSubmitDevelopmentFrame(
    IDXGISwapChain3* swap, ID3D12Resource* plane, ID3D12GraphicsCommandList* commands,
    ID3D12CommandAllocator* allocator, UINT64 token, UINT interval, UINT flags);
REVENGE_GRAPHICS HRESULT WINAPI RevengeGetDevelopmentPresentCount(IDXGISwapChain3* swap, UINT64* count);
REVENGE_GRAPHICS HRESULT WINAPI RevengeCaptureNextDevelopmentFrame(IDXGISwapChain3* swap);
REVENGE_GRAPHICS HRESULT WINAPI RevengeReadDevelopmentPixels(
    IDXGISwapChain3* swap, UINT64* token, const POINT* points, UINT count, UINT32* bgra);
}

#undef REVENGE_GRAPHICS
