// Local dxgi.dll proxy for FSR4-XeFG.
//
// The game (Unity D3D11) is given a synthetic IDXGISwapChain3. Unity renders
// into a hidden D3D11 swapchain while a second, visible swapchain (or, once the
// FSR4 bridge is ready, the XeSS-FG proxy swapchain owned by the bridge) is
// presented on the game's real window.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dxgi1_4.h>
#include <d3d11.h>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <cstdio>
#include <cstdarg>
#include <share.h>
#include <new>

#include "fsr4_dxgi_host.h"

namespace {

HMODULE g_self = nullptr;

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
std::once_flag g_logOnce;
FILE* g_logFile = nullptr;
std::mutex g_logMutex;

void LogInit()
{
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(g_self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash) wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"FSR4_dxgi.log");
    g_logFile = _wfsopen(path, L"a", _SH_DENYNO);
}

void Log(const char* fmt, ...)
{
    std::call_once(g_logOnce, LogInit);
    if (!g_logFile) return;
    std::lock_guard<std::mutex> lock(g_logMutex);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(g_logFile, "[%02u:%02u:%02u.%03u tid=%lu] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_logFile, fmt, ap);
    va_end(ap);
    fputc('\n', g_logFile);
    fflush(g_logFile);
}

// ---------------------------------------------------------------------------
// Real DXGI
// ---------------------------------------------------------------------------
using CreateDXGIFactoryFn = HRESULT (WINAPI*)(REFIID, void**);
using CreateDXGIFactory1Fn = HRESULT (WINAPI*)(REFIID, void**);
using CreateDXGIFactory2Fn = HRESULT (WINAPI*)(UINT, REFIID, void**);

CreateDXGIFactoryFn g_realCreateDXGIFactory = nullptr;
CreateDXGIFactory1Fn g_realCreateDXGIFactory1 = nullptr;
CreateDXGIFactory2Fn g_realCreateDXGIFactory2 = nullptr;
std::once_flag g_realOnce;

void LoadRealOnce()
{
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(g_self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { Log("dxgi proxy: GetModuleFileName failed"); return; }
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) { Log("dxgi proxy: no slash in module path"); return; }
    wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"dxgi_orig.dll");
    HMODULE real = LoadLibraryW(path);
    if (!real) {
        Log("dxgi proxy: LoadLibraryW(%ls) failed, error=%lu", path, GetLastError());
        return;
    }
    g_realCreateDXGIFactory = reinterpret_cast<CreateDXGIFactoryFn>(GetProcAddress(real, "CreateDXGIFactory"));
    g_realCreateDXGIFactory1 = reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(real, "CreateDXGIFactory1"));
    g_realCreateDXGIFactory2 = reinterpret_cast<CreateDXGIFactory2Fn>(GetProcAddress(real, "CreateDXGIFactory2"));
    Log("dxgi proxy: loaded real dxgi from %ls (factory=%p factory1=%p factory2=%p)",
        path, (void*)g_realCreateDXGIFactory, (void*)g_realCreateDXGIFactory1, (void*)g_realCreateDXGIFactory2);
}

// ---------------------------------------------------------------------------
// Host callbacks registered by FSR4Bridge.dll
// ---------------------------------------------------------------------------
std::atomic<const FSR4DxgiHostCallbacks*> g_host{ nullptr };
std::atomic<uint64_t> g_hostGeneration{ 0 };
std::atomic<uint64_t> g_nextSwapChainId{ 0 };
std::atomic<uint64_t> g_lastPresentSwapChainId{ 0 };

// ---------------------------------------------------------------------------
// Factory vtable hooking
// ---------------------------------------------------------------------------
using CreateSwapChainForHwndFn = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
    const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using CreateSwapChainFn = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);

struct FactoryOriginals {
    CreateSwapChainForHwndFn createForHwnd = nullptr;
    CreateSwapChainFn createSwapChain = nullptr;
};

std::mutex g_patchMutex;
std::unordered_map<void*, FactoryOriginals> g_vtOriginals;

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(IDXGIFactory2*, IUnknown*, HWND,
    const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);

bool PatchSlot(void** vt, int slot, void* replacement, void** oldOut)
{
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        Log("dxgi proxy: VirtualProtect slot %d failed, error=%lu", slot, GetLastError());
        return false;
    }
    *oldOut = vt[slot];
    vt[slot] = replacement;
    DWORD tmp = 0;
    VirtualProtect(&vt[slot], sizeof(void*), oldProtect, &tmp);
    FlushInstructionCache(GetCurrentProcess(), &vt[slot], sizeof(void*));
    return true;
}

void PatchFactoryVtable(void* factoryObject, bool hasFactory2)
{
    if (!factoryObject) return;
    void** vt = *reinterpret_cast<void***>(factoryObject);
    if (!vt) return;
    std::lock_guard<std::mutex> lock(g_patchMutex);
    auto it = g_vtOriginals.find(vt);
    if (it == g_vtOriginals.end()) {
        FactoryOriginals orig{};
        void* old = nullptr;
        if (PatchSlot(vt, 10, reinterpret_cast<void*>(&HookCreateSwapChain), &old))
            orig.createSwapChain = reinterpret_cast<CreateSwapChainFn>(old);
        if (hasFactory2) {
            if (PatchSlot(vt, 15, reinterpret_cast<void*>(&HookCreateSwapChainForHwnd), &old))
                orig.createForHwnd = reinterpret_cast<CreateSwapChainForHwndFn>(old);
        }
        g_vtOriginals.emplace(vt, orig);
        Log("dxgi proxy: patched factory vtable %p (factory2=%d, CreateSwapChain=%p, CreateSwapChainForHwnd=%p)",
            vt, hasFactory2 ? 1 : 0, (void*)orig.createSwapChain, (void*)orig.createForHwnd);
        return;
    }
    if (hasFactory2 && !it->second.createForHwnd) {
        void* old = nullptr;
        if (PatchSlot(vt, 15, reinterpret_cast<void*>(&HookCreateSwapChainForHwnd), &old))
            it->second.createForHwnd = reinterpret_cast<CreateSwapChainForHwndFn>(old);
    }
}

void PatchFactoryObject(IUnknown* pFactory)
{
    if (!pFactory) return;
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(pFactory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2)))) {
        PatchFactoryVtable(f2, true);
        f2->Release();
        return;
    }
    IDXGIFactory* f1 = nullptr;
    if (SUCCEEDED(pFactory->QueryInterface(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&f1)))) {
        PatchFactoryVtable(f1, false);
        f1->Release();
    }
}

FactoryOriginals GetFactoryOriginals(void* factoryObject)
{
    FactoryOriginals orig{};
    if (!factoryObject) return orig;
    void** vt = *reinterpret_cast<void***>(factoryObject);
    std::lock_guard<std::mutex> lock(g_patchMutex);
    auto it = g_vtOriginals.find(vt);
    if (it != g_vtOriginals.end()) orig = it->second;
    return orig;
}

// ---------------------------------------------------------------------------
// Synthetic swap chain
// ---------------------------------------------------------------------------
const wchar_t* const kHiddenClass = L"FSR4DXGIHiddenWnd";
std::once_flag g_hiddenClassOnce;

void EnsureHiddenWindowClass()
{
    std::call_once(g_hiddenClassOnce, [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = g_self;
        wc.lpszClassName = kHiddenClass;
        if (!RegisterClassExW(&wc))
            Log("dxgi proxy: RegisterClassExW failed, error=%lu", GetLastError());
    });
}

HWND CreateHiddenWindow(UINT width, UINT height)
{
    EnsureHiddenWindowClass();
    if (width < 64) width = 64;
    if (height < 64) height = 64;
    HWND hwnd = CreateWindowExW(0, kHiddenClass, L"FSR4 hidden", WS_OVERLAPPEDWINDOW,
        0, 0, static_cast<int>(width), static_cast<int>(height), nullptr, nullptr, g_self, nullptr);
    if (!hwnd) Log("dxgi proxy: CreateWindowExW(hidden) failed, error=%lu", GetLastError());
    return hwnd;
}

class Fsr4ProxySwapChain final : public IDXGISwapChain3 {
public:
    Fsr4ProxySwapChain(ID3D11Device* device, IDXGIFactory2* factory, IDXGISwapChain1* hidden,
        IDXGISwapChain1* visible, HWND gameHwnd, HWND hiddenHwnd,
        const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreenDesc,
        IDXGIOutput* restrictToOutput)
        : m_device(device), m_factory(factory), m_hidden(hidden), m_visible(visible),
          m_gameHwnd(gameHwnd), m_hiddenHwnd(hiddenHwnd), m_desc(desc), m_fs(fullscreenDesc),
          m_restrictToOutput(restrictToOutput), m_ownerThread(GetCurrentThreadId())
    {
        if (m_device) m_device->AddRef();
        if (m_factory) m_factory->AddRef();
        if (m_hidden) m_hidden->AddRef();
        if (m_visible) m_visible->AddRef();
        if (m_restrictToOutput) m_restrictToOutput->AddRef();
        if (m_device) m_device->GetImmediateContext(&m_context);
        if (m_hidden) {
            m_hidden->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&m_hidden2));
            m_hidden->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&m_hidden3));
        }
        m_id = ++g_nextSwapChainId;
        Log("dxgi proxy: swapchain #%llu created hwnd=%p (%ux%u fmt=%u)",
            (unsigned long long)m_id, m_gameHwnd, m_desc.Width, m_desc.Height, (unsigned)m_desc.Format);
    }

    ~Fsr4ProxySwapChain()
    {
        Log("dxgi proxy: swapchain #%llu destroyed", (unsigned long long)m_id);
        if (m_visible) { m_visible->Release(); m_visible = nullptr; }
        if (m_hidden3) { m_hidden3->Release(); m_hidden3 = nullptr; }
        if (m_hidden2) { m_hidden2->Release(); m_hidden2 = nullptr; }
        if (m_hidden) { m_hidden->Release(); m_hidden = nullptr; }
        if (m_context) { m_context->Release(); m_context = nullptr; }
        if (m_factory) { m_factory->Release(); m_factory = nullptr; }
        if (m_device) { m_device->Release(); m_device = nullptr; }
        if (m_restrictToOutput) { m_restrictToOutput->Release(); m_restrictToOutput = nullptr; }
        if (m_hiddenHwnd && m_ownerThread == GetCurrentThreadId()) {
            DestroyWindow(m_hiddenHwnd);
            m_hiddenHwnd = nullptr;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
            riid == __uuidof(IDXGIDeviceSubObject) || riid == __uuidof(IDXGISwapChain) ||
            riid == __uuidof(IDXGISwapChain1) || riid == __uuidof(IDXGISwapChain2) ||
            riid == __uuidof(IDXGISwapChain3)) {
            *ppv = static_cast<IDXGISwapChain3*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&m_refCount)); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG n = InterlockedDecrement(&m_refCount);
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override
    { return m_hidden ? m_hidden->SetPrivateData(Name, DataSize, pData) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override
    { return m_hidden ? m_hidden->SetPrivateDataInterface(Name, pUnknown) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override
    { return m_hidden ? m_hidden->GetPrivateData(Name, pDataSize, pData) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override
    { return m_hidden ? m_hidden->GetParent(riid, ppParent) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override
    { return m_hidden ? m_hidden->GetDevice(riid, ppDevice) : E_FAIL; }

    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override
    { return PresentInternal(SyncInterval, Flags, false); }
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters) override
    {
        (void)pPresentParameters;
        return PresentInternal(SyncInterval, PresentFlags, true);
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override
    { return m_hidden ? m_hidden->GetBuffer(Buffer, riid, ppSurface) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override
    {
        Log("dxgi proxy: SetFullscreenState(%d) ignored (windowed synthetic swapchain)", Fullscreen ? 1 : 0);
        (void)pTarget;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override
    {
        if (pFullscreen) *pFullscreen = FALSE;
        if (ppTarget) *ppTarget = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override
    {
        if (!pDesc || !m_hidden) return E_INVALIDARG;
        HRESULT hr = m_hidden->GetDesc(pDesc);
        if (SUCCEEDED(hr)) pDesc->OutputWindow = m_gameHwnd;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override
    { return (pDesc && m_hidden) ? m_hidden->GetDesc1(pDesc) : E_INVALIDARG; }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override
    {
        if (!pDesc) return E_INVALIDARG;
        *pDesc = m_fs;
        pDesc->Windowed = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override
    {
        if (!pHwnd) return E_INVALIDARG;
        *pHwnd = m_gameHwnd;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override
    { return m_hidden ? m_hidden->GetCoreWindow(refiid, ppUnk) : E_FAIL; }

    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags) override
    {
        if (!m_hidden) return E_FAIL;
        const bool wasHostActive = m_hostActive;
        Log("dxgi proxy: swapchain #%llu ResizeBuffers(%u, %u x %u, fmt=%d, flags=0x%X) hostActive=%d",
            (unsigned long long)m_id, BufferCount, Width, Height, (int)NewFormat, SwapChainFlags, wasHostActive ? 1 : 0);
        const FSR4DxgiHostCallbacks* host = g_host.load();
        const uint64_t lastPresenter = g_lastPresentSwapChainId.load(std::memory_order_acquire);
        if (wasHostActive && host && host->resize && lastPresenter == m_id) {
            host->resize(host->user, Width, Height, NewFormat);
        } else if (wasHostActive) {
            Log("dxgi proxy: swapchain #%llu skips host resize (last presenter #%llu, active host stays with that chain)",
                (unsigned long long)m_id, (unsigned long long)lastPresenter);
        }
        m_hostActive = false;
        m_nextHostAttemptMs = 0;
        m_hostRetryDelayMs = 1000;
        HRESULT hr = m_hidden->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
        if (FAILED(hr)) { Log("dxgi proxy: hidden ResizeBuffers failed 0x%08X", (unsigned)hr); return hr; }
        m_hidden->GetDesc1(&m_desc);
        if (m_visible) {
            HRESULT vhr = m_visible->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
            if (FAILED(vhr)) {
                Log("dxgi proxy: visible ResizeBuffers failed 0x%08X; recreating visible", (unsigned)vhr);
                m_visible->Release();
                m_visible = nullptr;
                EnsureVisibleSwapChain();
            }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
        UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue) override
    {
        (void)pCreationNodeMask;
        (void)ppPresentQueue;
        return ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override
    {
        if (m_visible) return m_visible->ResizeTarget(pNewTargetParameters);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override
    {
        if (m_visible) return m_visible->GetContainingOutput(ppOutput);
        return m_hidden ? m_hidden->GetContainingOutput(ppOutput) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override
    {
        if (m_visible) return m_visible->GetFrameStatistics(pStats);
        return m_hidden ? m_hidden->GetFrameStatistics(pStats) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override
    {
        if (m_visible) return m_visible->GetLastPresentCount(pLastPresentCount);
        return m_hidden ? m_hidden->GetLastPresentCount(pLastPresentCount) : E_FAIL;
    }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
    { return m_hidden ? m_hidden->IsTemporaryMonoSupported() : FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override
    {
        if (!ppRestrictToOutput) return E_INVALIDARG;
        *ppRestrictToOutput = m_restrictToOutput;
        if (m_restrictToOutput) m_restrictToOutput->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override
    {
        if (m_visible) m_visible->SetBackgroundColor(pColor);
        return m_hidden ? m_hidden->SetBackgroundColor(pColor) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override
    { return m_hidden ? m_hidden->GetBackgroundColor(pColor) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override
    { return m_hidden ? m_hidden->SetRotation(Rotation) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override
    { return m_hidden ? m_hidden->GetRotation(pRotation) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override
    { return m_hidden2 ? m_hidden2->SetSourceSize(Width, Height) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override
    { return m_hidden2 ? m_hidden2->GetSourceSize(pWidth, pHeight) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override
    { return m_hidden2 ? m_hidden2->SetMaximumFrameLatency(MaxLatency) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override
    { return m_hidden2 ? m_hidden2->GetMaximumFrameLatency(pMaxLatency) : E_FAIL; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
    { return m_hidden2 ? m_hidden2->GetFrameLatencyWaitableObject() : nullptr; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override
    { return m_hidden2 ? m_hidden2->SetMatrixTransform(pMatrix) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override
    { return m_hidden2 ? m_hidden2->GetMatrixTransform(pMatrix) : E_FAIL; }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
    { return m_hidden3 ? m_hidden3->GetCurrentBackBufferIndex() : 0; }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT* pColorSpaceSupport) override
    { return m_hidden3 ? m_hidden3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override
    {
        if (!m_hidden3) return E_FAIL;
        HRESULT hr = m_hidden3->SetColorSpace1(ColorSpace);
        if (m_visible) {
            IDXGISwapChain3* v3 = nullptr;
            if (SUCCEEDED(m_visible->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&v3))) && v3) {
                v3->SetColorSpace1(ColorSpace);
                v3->Release();
            }
        }
        return hr;
    }

private:
    HRESULT PresentInternal(UINT sync, UINT flags, bool present1)
    {
        if (!m_hidden) return E_FAIL;
        if (flags & DXGI_PRESENT_TEST) {
            if (m_visible) return present1 ? m_visible->Present1(sync, flags, nullptr) : m_visible->Present(sync, flags);
            return S_OK;
        }

        if (m_presentCount == 0)
            Log("dxgi proxy: swapchain #%llu first Present", (unsigned long long)m_id);
        ++m_presentCount;
        g_lastPresentSwapChainId.store(m_id, std::memory_order_release);
        if ((m_presentCount % 600) == 0)
            Log("dxgi proxy: swapchain #%llu present #%llu (hostActive=%d)",
                (unsigned long long)m_id, (unsigned long long)m_presentCount, m_hostActive ? 1 : 0);

        const FSR4DxgiHostCallbacks* host = g_host.load(std::memory_order_acquire);
        const uint64_t gen = g_hostGeneration.load(std::memory_order_acquire);
        if (m_hostGeneration != gen) {
            m_hostGeneration = gen;
            if (m_hostActive) {
                if (host && host->destroy) host->destroy(host->user);
                m_hostActive = false;
            }
            m_nextHostAttemptMs = 0;
            m_hostRetryDelayMs = 1000;
            m_lastHostState = FSR4_DXGI_HOST_IDLE;
        }

        uint32_t state = FSR4_DXGI_HOST_IDLE;
        if (host && host->state) state = host->state(host->user);
        if (state != m_lastHostState) {
            m_lastHostState = state;
            Log("dxgi proxy: swapchain #%llu host state -> %s", (unsigned long long)m_id,
                state == FSR4_DXGI_HOST_READY ? "READY" : state == FSR4_DXGI_HOST_ERROR ? "ERROR" : "IDLE");
        }

        if (m_hostActive) {
            if (!host || state == FSR4_DXGI_HOST_ERROR) {
                Log("dxgi proxy: swapchain #%llu XeSS FG host unavailable (state=%u); restoring D3D11 presentation",
                    (unsigned long long)m_id, state);
                if (host && host->destroy) host->destroy(host->user);
                m_hostActive = false;
                m_nextHostAttemptMs = GetTickCount64() + 500;
                EnsureVisibleSwapChain();
            } else {
                if (m_visible) ReleaseVisibleSwapChain();
                HRESULT phr = S_OK;
                BOOL ok = host->present ? host->present(host->user, m_hidden, sync, flags, &phr) : FALSE;
                if (ok && phr != S_FALSE) {
                    m_nextHostAttemptMs = 0;
                    m_hostRetryDelayMs = 1000;
                    AdvanceHidden();
                    return SUCCEEDED(phr) ? phr : S_OK;
                }
                if (ok && phr == S_FALSE) {
                    Log("dxgi proxy: swapchain #%llu XeSS FG host had no frame; keeping host active and presenting D3D11 frame",
                        (unsigned long long)m_id);
                } else {
                    Log("dxgi proxy: swapchain #%llu XeFG host present failed (hr=0x%08X); restoring D3D11 presentation",
                        (unsigned long long)m_id, (unsigned)phr);
                    if (host->destroy) host->destroy(host->user);
                    m_hostActive = false;
                    m_nextHostAttemptMs = GetTickCount64() + 500;
                }
                EnsureVisibleSwapChain();
            }
        } else if (host && state == FSR4_DXGI_HOST_READY && GetTickCount64() >= m_nextHostAttemptMs) {
            ReleaseVisibleSwapChain();
            BOOL ok = host->ensure ? host->ensure(host->user, m_device, m_hidden, m_gameHwnd, m_hiddenHwnd, &m_desc) : FALSE;
            if (ok) {
                m_hostActive = true;
                m_nextHostAttemptMs = 0;
                m_hostRetryDelayMs = 1000;
                m_lastHostState = FSR4_DXGI_HOST_READY;
                Log("dxgi proxy: swapchain #%llu XeFG host enabled on hwnd=%p (%ux%u fmt=%u)",
                    (unsigned long long)m_id, m_gameHwnd, m_desc.Width, m_desc.Height, (unsigned)m_desc.Format);
                HRESULT phr = S_OK;
                BOOL presentOk = host->present ? host->present(host->user, m_hidden, sync, flags, &phr) : FALSE;
                if (presentOk && phr != S_FALSE) {
                    AdvanceHidden();
                    return SUCCEEDED(phr) ? phr : S_OK;
                }
                if (presentOk && phr == S_FALSE) {
                    Log("dxgi proxy: swapchain #%llu XeSS FG had no pending frame right after enable; keeping host active",
                        (unsigned long long)m_id);
                } else {
                    Log("dxgi proxy: swapchain #%llu XeFG host present failed right after enable (hr=0x%08X); restoring D3D11 presentation",
                        (unsigned long long)m_id, (unsigned)phr);
                    if (host->destroy) host->destroy(host->user);
                    m_hostActive = false;
                    m_nextHostAttemptMs = GetTickCount64() + 500;
                }
                EnsureVisibleSwapChain();
            } else {
                Log("dxgi proxy: swapchain #%llu XeFG host ensure failed; keeping D3D11 presentation", (unsigned long long)m_id);
                m_nextHostAttemptMs = GetTickCount64() + m_hostRetryDelayMs;
                if (m_hostRetryDelayMs < 5000) m_hostRetryDelayMs *= 2;
                if (m_hostRetryDelayMs > 5000) m_hostRetryDelayMs = 5000;
                EnsureVisibleSwapChain();
            }
        }

        if (!m_visible && !EnsureVisibleSwapChain()) return E_FAIL;
        HRESULT chr = CopyHiddenToVisible();
        if (FAILED(chr)) Log("dxgi proxy: CopyHiddenToVisible failed 0x%08X", (unsigned)chr);
        HRESULT hpr = AdvanceHidden();
        if (FAILED(hpr)) Log("dxgi proxy: hidden Present failed 0x%08X", (unsigned)hpr);
        if (!m_visible) return E_FAIL;
        return present1 ? m_visible->Present1(sync, flags, nullptr) : m_visible->Present(sync, flags);
    }

    void ReleaseVisibleSwapChain()
    {
        if (m_visible) {
            m_visible->Release();
            m_visible = nullptr;
            Log("dxgi proxy: released visible swapchain for XeFG proxy");
        }
    }

    bool EnsureVisibleSwapChain()
    {
        if (m_visible) return true;
        if (!m_factory || !m_device || !m_hidden) return false;
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs = m_fs;
        fs.Windowed = TRUE;
        HRESULT hr = E_FAIL;
        // Use the original CreateSwapChainForHwnd saved for this factory vtable.
        FactoryOriginals orig = GetFactoryOriginals(m_factory);
        if (!orig.createForHwnd) return false;
        hr = orig.createForHwnd(m_factory, m_device, m_gameHwnd, &m_desc, &fs, m_restrictToOutput, &m_visible);
        if (FAILED(hr) && m_restrictToOutput) {
            hr = orig.createForHwnd(m_factory, m_device, m_gameHwnd, &m_desc, &fs, nullptr, &m_visible);
        }
        if (FAILED(hr)) {
            Log("dxgi proxy: swapchain #%llu CreateSwapChainForHwnd(visible) failed 0x%08X",
                (unsigned long long)m_id, (unsigned)hr);
            m_visible = nullptr;
            return false;
        }
        Log("dxgi proxy: created visible D3D11 swapchain on hwnd=%p", m_gameHwnd);
        return true;
    }

    HRESULT CopyHiddenToVisible()
    {
        if (!m_context || !m_hidden || !m_visible) return E_FAIL;
        ID3D11Texture2D* src = nullptr;
        ID3D11Texture2D* dst = nullptr;
        HRESULT hr = m_hidden->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&src));
        if (FAILED(hr) || !src) return FAILED(hr) ? hr : E_FAIL;
        hr = m_visible->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&dst));
        if (FAILED(hr) || !dst) {
            src->Release();
            return FAILED(hr) ? hr : E_FAIL;
        }
        m_context->CopyResource(dst, src);
        dst->Release();
        src->Release();
        return S_OK;
    }

    HRESULT AdvanceHidden()
    {
        if (!m_hidden) return E_FAIL;
        return m_hidden->Present(0, 0);
    }

    LONG m_refCount = 1;
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    IDXGIFactory2* m_factory = nullptr;
    IDXGISwapChain1* m_hidden = nullptr;
    IDXGISwapChain2* m_hidden2 = nullptr;
    IDXGISwapChain3* m_hidden3 = nullptr;
    IDXGISwapChain1* m_visible = nullptr;
    HWND m_gameHwnd = nullptr;
    HWND m_hiddenHwnd = nullptr;
    DXGI_SWAP_CHAIN_DESC1 m_desc{};
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC m_fs{};
    IDXGIOutput* m_restrictToOutput = nullptr;
    DWORD m_ownerThread = 0;
    bool m_hostActive = false;
    uint64_t m_hostGeneration = 0;
    uint64_t m_nextHostAttemptMs = 0;
    uint32_t m_hostRetryDelayMs = 1000;
    uint32_t m_lastHostState = 0;
    uint64_t m_id = 0;
    uint64_t m_presentCount = 0;
};

// Thread-local guard: while we create the real swap chains through the saved
// original vtable entry, never wrap again if another hook chains back to us.
thread_local bool tls_inCreate = false;

HRESULT WrapSwapChain(IDXGIFactory2* factory, IUnknown* device, HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput, IDXGISwapChain1** ppSwapChain,
    ID3D11Device* d3d11, const FactoryOriginals& orig)
{
    DXGI_SWAP_CHAIN_DESC1 d = *desc;
    if (d.Width == 0 || d.Height == 0) {
        RECT rc{};
        if (GetClientRect(hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
            d.Width = static_cast<UINT>(rc.right - rc.left);
            d.Height = static_cast<UINT>(rc.bottom - rc.top);
        } else {
            d.Width = 256;
            d.Height = 256;
        }
    }
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs{};
    if (fullscreenDesc) fs = *fullscreenDesc;
    fs.Windowed = TRUE;

    HWND hiddenHwnd = CreateHiddenWindow(d.Width, d.Height);
    if (!hiddenHwnd) {
        Log("dxgi proxy: hidden window creation failed; passing through");
        return orig.createForHwnd(factory, device, hwnd, desc, fullscreenDesc, restrictToOutput, ppSwapChain);
    }

    tls_inCreate = true;
    IDXGISwapChain1* hidden = nullptr;
    HRESULT hr = orig.createForHwnd(factory, device, hiddenHwnd, &d, &fs, nullptr, &hidden);
    Log("dxgi proxy: hidden CreateSwapChainForHwnd hwnd=%p %ux%u fmt=%u -> hr=0x%08X sc=%p",
        hiddenHwnd, d.Width, d.Height, (unsigned)d.Format, (unsigned)hr, (void*)hidden);
    IDXGISwapChain1* visible = nullptr;
    HRESULT vhr = E_FAIL;
    if (SUCCEEDED(hr) && hidden) {
        vhr = orig.createForHwnd(factory, device, hwnd, &d, &fs, restrictToOutput, &visible);
        if (FAILED(vhr) && restrictToOutput) {
            vhr = orig.createForHwnd(factory, device, hwnd, &d, &fs, nullptr, &visible);
        }
        Log("dxgi proxy: visible CreateSwapChainForHwnd hwnd=%p -> hr=0x%08X sc=%p",
            hwnd, (unsigned)vhr, (void*)visible);
    }
    if (SUCCEEDED(hr) && SUCCEEDED(vhr) && hidden && visible) {
        IDXGIFactory2* f2 = nullptr;
        if (factory) factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2));
        Fsr4ProxySwapChain* wrapper = new (std::nothrow) Fsr4ProxySwapChain(
            d3d11, f2, hidden, visible, hwnd, hiddenHwnd, d, fs, restrictToOutput);
        if (f2) f2->Release();
        if (wrapper) {
            *ppSwapChain = static_cast<IDXGISwapChain1*>(wrapper);
            Log("dxgi proxy: wrapped game swapchain hwnd=%p (%ux%u fmt=%u)", hwnd, d.Width, d.Height, (unsigned)d.Format);
            hidden->Release();
            visible->Release();
            tls_inCreate = false;
            return S_OK;
        }
        Log("dxgi proxy: wrapper allocation failed");
    }
    if (hidden) hidden->Release();
    if (visible) visible->Release();
    DestroyWindow(hiddenHwnd);
    tls_inCreate = false;
    // Our wrapping attempt failed: give the game the real swapchain.
    return orig.createForHwnd(factory, device, hwnd, desc, fullscreenDesc, restrictToOutput, ppSwapChain);
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(IDXGIFactory2* factory, IUnknown* device, HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
    IDXGIOutput* restrictToOutput, IDXGISwapChain1** ppSwapChain)
{
    FactoryOriginals orig = GetFactoryOriginals(factory);
    if (!orig.createForHwnd) {
        Log("dxgi proxy: missing original CreateSwapChainForHwnd for factory %p", (void*)factory);
        return E_FAIL;
    }
    if (ppSwapChain) *ppSwapChain = nullptr;
    if (tls_inCreate || !hwnd || !desc || !ppSwapChain)
        return orig.createForHwnd(factory, device, hwnd, desc, fullscreenDesc, restrictToOutput, ppSwapChain);

    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    ID3D11Device* d3d11 = nullptr;
    if (device) device->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d3d11));
    const bool unityWindow = wcscmp(cls, L"UnityWndClass") == 0;
    Log("dxgi proxy: CreateSwapChainForHwnd hwnd=%p class=%ls device=%p d3d11=%p %ux%u fmt=%u usage=0x%X count=%u effect=%u flags=0x%X",
        hwnd, cls, (void*)device, (void*)d3d11, desc->Width, desc->Height, (unsigned)desc->Format,
        desc->BufferUsage, desc->BufferCount, (unsigned)desc->SwapEffect, desc->Flags);
    if (!unityWindow || !d3d11) {
        if (d3d11) d3d11->Release();
        return orig.createForHwnd(factory, device, hwnd, desc, fullscreenDesc, restrictToOutput, ppSwapChain);
    }

    tls_inCreate = true;
    HRESULT hr = WrapSwapChain(factory, device, hwnd, desc, fullscreenDesc, restrictToOutput, ppSwapChain, d3d11, orig);
    tls_inCreate = false;
    d3d11->Release();
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** ppSwapChain)
{
    FactoryOriginals orig = GetFactoryOriginals(factory);
    Log("dxgi proxy: legacy IDXGIFactory::CreateSwapChain called (not wrapped) hwnd=%p windowed=%d",
        desc ? desc->OutputWindow : nullptr, desc ? (int)desc->Windowed : -1);
    if (!orig.createSwapChain) return E_FAIL;
    return orig.createSwapChain(factory, device, desc, ppSwapChain);
}

} // namespace

// ---------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------
extern "C" {

HRESULT WINAPI CreateDXGIFactory(REFIID riid, void** ppFactory)
{
    std::call_once(g_realOnce, LoadRealOnce);
    if (!g_realCreateDXGIFactory) return E_FAIL;
    HRESULT hr = g_realCreateDXGIFactory(riid, ppFactory);
    Log("dxgi proxy: CreateDXGIFactory hr=0x%08X", (unsigned)hr);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactoryObject(reinterpret_cast<IUnknown*>(*ppFactory));
    return hr;
}

HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** ppFactory)
{
    std::call_once(g_realOnce, LoadRealOnce);
    if (!g_realCreateDXGIFactory1) return E_FAIL;
    HRESULT hr = g_realCreateDXGIFactory1(riid, ppFactory);
    Log("dxgi proxy: CreateDXGIFactory1 hr=0x%08X", (unsigned)hr);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactoryObject(reinterpret_cast<IUnknown*>(*ppFactory));
    return hr;
}

HRESULT WINAPI CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory)
{
    std::call_once(g_realOnce, LoadRealOnce);
    if (!g_realCreateDXGIFactory2) return E_FAIL;
    HRESULT hr = g_realCreateDXGIFactory2(Flags, riid, ppFactory);
    Log("dxgi proxy: CreateDXGIFactory2 flags=0x%X hr=0x%08X", Flags, (unsigned)hr);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactoryObject(reinterpret_cast<IUnknown*>(*ppFactory));
    return hr;
}

void __stdcall FSR4Dxgi_RegisterHost(const FSR4DxgiHostCallbacks* callbacks)
{
    g_host.store(callbacks, std::memory_order_release);
    g_hostGeneration.fetch_add(1, std::memory_order_acq_rel);
    Log("dxgi proxy: host registered (%p)", (const void*)callbacks);
}

void __stdcall FSR4Dxgi_UnregisterHost(void)
{
    g_host.store(nullptr, std::memory_order_release);
    g_hostGeneration.fetch_add(1, std::memory_order_acq_rel);
    Log("dxgi proxy: host unregistered");
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}
