#pragma once
#include <windows.h>
#include <dxgi1_4.h>
#include <d3d11.h>
#include <stdint.h>

// Interface between the local dxgi.dll proxy and FSR4Bridge.dll.
// The proxy owns the synthetic SwapChain handed to the game and calls these
// callbacks on the game's render thread from its Present implementation.
typedef BOOL (WINAPI *FSR4DxgiHostEnsureFn)(
    void* user,
    ID3D11Device* device,
    IDXGISwapChain* hidden,
    HWND game_hwnd,
    HWND hidden_hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc);

typedef BOOL (WINAPI *FSR4DxgiHostPresentFn)(
    void* user,
    IDXGISwapChain* hidden,
    UINT sync_interval,
    UINT flags,
    HRESULT* out_hr);

typedef void (WINAPI *FSR4DxgiHostResizeFn)(
    void* user,
    UINT width,
    UINT height,
    DXGI_FORMAT format);

typedef void (WINAPI *FSR4DxgiHostDestroyFn)(void* user);

// Lets the proxy tell whether a frame is actually waiting for XeFG. In
// particular it must not tear down the visible swap chain and retry XeFG
// initialisation while FSR is simply off or XeFG has failed.
enum FSR4DxgiHostState : uint32_t {
    FSR4_DXGI_HOST_IDLE = 0,
    FSR4_DXGI_HOST_READY = 1,
    FSR4_DXGI_HOST_ERROR = 2
};
typedef uint32_t (WINAPI *FSR4DxgiHostStateFn)(void* user);

typedef struct FSR4DxgiHostCallbacks {
    uint32_t size;
    void* user;
    FSR4DxgiHostEnsureFn ensure;
    FSR4DxgiHostPresentFn present;
    FSR4DxgiHostResizeFn resize;
    FSR4DxgiHostDestroyFn destroy;
    FSR4DxgiHostStateFn state;
} FSR4DxgiHostCallbacks;

#ifdef __cplusplus
extern "C" {
#endif
void __stdcall FSR4Dxgi_RegisterHost(const FSR4DxgiHostCallbacks* callbacks);
void __stdcall FSR4Dxgi_UnregisterHost(void);
#ifdef __cplusplus
}
#endif
