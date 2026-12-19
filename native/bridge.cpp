#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "ffx_api.h"
#include "ffx_api_loader.h"
#include "dx12/ffx_api_dx12.h"
#include "ffx_upscale.h"
#include "ffx_framegeneration.h"
#include "xefg_swapchain_d3d12.h"
#include "xell.h"
#include "xell_d3d12.h"
#include "dxgi_proxy/fsr4_dxgi_host.h"
#include <timeapi.h>

using Microsoft::WRL::ComPtr;

#define EXPORT extern "C" __declspec(dllexport)

void PresentEvent(int eventId);
bool PresentHooked();
uint64_t PresentsSeen();
typedef HRESULT(STDMETHODCALLTYPE* PresentFn)(IDXGISwapChain*, UINT, UINT);

typedef xefg_swapchain_result_t (*XefgCreateContextFn)(ID3D12Device*, xefg_swapchain_handle_t*);
typedef xefg_swapchain_result_t (*XefgGetPropertiesFn)(xefg_swapchain_handle_t, const xefg_swapchain_d3d12_init_params_t*, uint32_t, uint32_t, DXGI_FORMAT, xefg_swapchain_properties_t*);
typedef xefg_swapchain_result_t (*XefgInitFromSwapChainDescFn)(xefg_swapchain_handle_t, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, ID3D12CommandQueue*, IDXGIFactory2*, const xefg_swapchain_d3d12_init_params_t*);
typedef xefg_swapchain_result_t (*XefgGetSwapChainPtrFn)(xefg_swapchain_handle_t, REFIID, void**);
typedef xefg_swapchain_result_t (*XefgTagFrameResourceFn)(xefg_swapchain_handle_t, ID3D12CommandList*, uint32_t, const xefg_swapchain_d3d12_resource_data_t*);
typedef xefg_swapchain_result_t (*XefgTagFrameConstantsFn)(xefg_swapchain_handle_t, uint32_t, const xefg_swapchain_frame_constant_data_t*);
typedef xefg_swapchain_result_t (*XefgSetPresentIdFn)(xefg_swapchain_handle_t, uint32_t);
typedef xefg_swapchain_result_t (*XefgSetEnabledFn)(xefg_swapchain_handle_t, uint32_t);
typedef xefg_swapchain_result_t (*XefgSetLatencyReductionFn)(xefg_swapchain_handle_t, void*);
typedef xefg_swapchain_result_t (*XefgSetLoggingCallbackFn)(xefg_swapchain_handle_t, xefg_swapchain_logging_level_t, xefg_swapchain_app_log_callback_t, void*);
typedef xefg_swapchain_result_t (*XefgGetLastPresentStatusFn)(xefg_swapchain_handle_t, xefg_swapchain_present_status_t*);
typedef xefg_swapchain_result_t (*XefgDestroyFn)(xefg_swapchain_handle_t);
typedef xefg_swapchain_result_t (*XefgSetUiCompositionStateFn)(xefg_swapchain_handle_t, xefg_swapchain_ui_composition_state_t);
typedef xell_result_t (*XellD3D12CreateContextFn)(ID3D12Device*, xell_context_handle_t*);
typedef xell_result_t (*XellSetSleepModeFn)(xell_context_handle_t, const xell_sleep_params_t*);
typedef xell_result_t (*XellSleepFn)(xell_context_handle_t, uint32_t);
typedef xell_result_t (*XellAddMarkerDataFn)(xell_context_handle_t, uint32_t, xell_latency_marker_type_t);
typedef xell_result_t (*XellDestroyContextFn)(xell_context_handle_t);

struct FrameData
{
	void* color;
	void* depth;
	void* motion;
	void* output;
	uint32_t renderW, renderH, displayW, displayH;
	float jitterX, jitterY, mvScaleX, mvScaleY;
	float frameTimeMs, cameraNear, cameraFar, fovV;
	float sharpness;
	int32_t reset;
	uint32_t createFlags, dispatchFlags;
	float exposure;
	uint32_t direct;
	uint32_t maxRenderW, maxRenderH;
	void* hudless;
	uint32_t fg;
	float camPos[3], camUp[3], camRight[3], camFwd[3];
	float viewMatrix[16];
	float projectionMatrix[16];
};

struct Stats
{
	uint64_t frames;
	uint64_t providerId;
	int32_t lastResult;
	int32_t failed;
	char provider[64];
	char adapter[128];
	uint64_t presented;
	float cpuMs;
	float gpuMs;
	uint64_t fsrMemory;
	uint64_t logDropped;
	uint32_t bridgeStarts;
	uint32_t contextStarts;
	int32_t removedReason;
	uint32_t failures;
	// gpuPeriodMs down to markMs stay at zero in this build, nothing fills them. Left in so the layout still matches Native.cs.
	float gpuPeriodMs, gpuPeriodMin, gpuPeriodMax;
	float gpuBusyMs, gpuBusyMin, gpuBusyMax;
	uint64_t gpuFrames;
	uint64_t gpuDisjoint;
	uint64_t gpuDropped;
	float markMs[48];
	float flushMs;
	uint32_t exposureWanted;
	uint64_t directFrames;
	char fgProvider[64];
	uint64_t fgProviderId, fgPrepared, fgGenerated, fgReal, fgSkipped, fgMemory;
	int32_t fgLastResult;
	float fgGpuMs, fgPaceMs, fgIntervalMs;
	float fgHookMs;
	float fgRefreshHz;
	uint64_t fgNotNeeded;
	uint64_t presentsHooked;
	uint64_t fgHudless;
};

static_assert(sizeof(void*) == 8, "64-bit only");
static_assert(sizeof(FrameData) == 304, "FrameData changed: update Native.cs, kFrameFields and this size");
static_assert(sizeof(Stats) == 680, "Stats changed: update Native.cs, kStatsFields and this size");

struct LayoutField { const char* name; uint32_t offset; };
#define LF(T, f) { #f, (uint32_t)offsetof(T, f) }
static const LayoutField kFrameFields[] = {
	LF(FrameData, color), LF(FrameData, depth), LF(FrameData, motion), LF(FrameData, output),
	LF(FrameData, renderW), LF(FrameData, renderH), LF(FrameData, displayW), LF(FrameData, displayH),
	LF(FrameData, jitterX), LF(FrameData, jitterY), LF(FrameData, mvScaleX), LF(FrameData, mvScaleY),
	LF(FrameData, frameTimeMs), LF(FrameData, cameraNear), LF(FrameData, cameraFar), LF(FrameData, fovV),
	LF(FrameData, sharpness), LF(FrameData, reset), LF(FrameData, createFlags), LF(FrameData, dispatchFlags),
	LF(FrameData, exposure), LF(FrameData, direct), LF(FrameData, maxRenderW), LF(FrameData, maxRenderH),
	LF(FrameData, hudless), LF(FrameData, fg), LF(FrameData, camPos), LF(FrameData, camUp), LF(FrameData, camRight), LF(FrameData, camFwd),
	LF(FrameData, viewMatrix), LF(FrameData, projectionMatrix),
};
static const LayoutField kStatsFields[] = {
	LF(Stats, frames), LF(Stats, providerId), LF(Stats, lastResult), LF(Stats, failed), LF(Stats, provider),
	LF(Stats, adapter), LF(Stats, presented), LF(Stats, cpuMs), LF(Stats, gpuMs), LF(Stats, fsrMemory),
	LF(Stats, logDropped), LF(Stats, bridgeStarts), LF(Stats, contextStarts), LF(Stats, removedReason), LF(Stats, failures),
	LF(Stats, gpuPeriodMs), LF(Stats, gpuPeriodMin), LF(Stats, gpuPeriodMax), LF(Stats, gpuBusyMs), LF(Stats, gpuBusyMin),
	LF(Stats, gpuBusyMax), LF(Stats, gpuFrames), LF(Stats, gpuDisjoint), LF(Stats, gpuDropped), LF(Stats, markMs),
	LF(Stats, flushMs), LF(Stats, exposureWanted), LF(Stats, directFrames),
	LF(Stats, fgProvider), LF(Stats, fgProviderId), LF(Stats, fgPrepared), LF(Stats, fgGenerated), LF(Stats, fgReal), LF(Stats, fgSkipped),
	LF(Stats, fgMemory), LF(Stats, fgLastResult), LF(Stats, fgGpuMs), LF(Stats, fgPaceMs), LF(Stats, fgIntervalMs),
	LF(Stats, fgHookMs), LF(Stats, fgRefreshHz), LF(Stats, fgNotNeeded), LF(Stats, presentsHooked), LF(Stats, fgHudless),
};
#undef LF

bool TryRegisterDxgiHost();

namespace
{
	std::mutex g_logLock;
	std::deque<std::string> g_log;
	uint64_t g_logDropped = 0, g_logDroppedReported = 0;

	void Log(const char* fmt, ...)
	{
		char buf[1024];
		va_list a;
		va_start(a, fmt);
		vsnprintf(buf, sizeof buf, fmt, a);
		va_end(a);
		std::lock_guard<std::mutex> l(g_logLock);
		if (g_log.size() < 512) g_log.emplace_back(buf);
		else g_logDropped++;
	}

	std::mutex g_ffxMsgLock;
	std::map<std::string, uint64_t> g_ffxMsgCount;

	void OnFfxMessage(uint32_t type, const wchar_t* message)
	{
		char buf[1024];
		WideCharToMultiByte(CP_UTF8, 0, message, -1, buf, sizeof buf, nullptr, nullptr);
		const char* kind = type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning";
		uint64_t n;
		{
			std::lock_guard<std::mutex> l(g_ffxMsgLock);
			n = ++g_ffxMsgCount[std::string(kind) + buf];
		}
		if (n == 1) Log("FSR %s: %s", kind, buf);
		else
		{
			uint64_t p = 10;
			while (p < n) p *= 10;
			if (p == n) Log("FSR %s, %llu times so far: %s", kind, (unsigned long long)n, buf);
		}
	}

	std::mutex g_viewLock;
	uint64_t g_viewGen = 0;
	struct Retired { ComPtr<ID3D11Texture2D> t11; ComPtr<ID3D12Resource> t12; ComPtr<ID3D11ShaderResourceView> srv; uint64_t gen; uint64_t unusedSince; };
	std::vector<Retired> g_retired;
	uint64_t g_viewTicks = 0;

	struct Shared
	{
		ComPtr<ID3D11Texture2D> t11;
		ComPtr<ID3D12Resource> t12;
		ComPtr<ID3D11ShaderResourceView> srv;
		UINT w = 0, h = 0;
		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
		void Release()
		{
			if (srv)
			{
				std::lock_guard<std::mutex> l(g_viewLock);
				g_retired.push_back({ t11, t12, srv, g_viewGen, 0 });
				g_viewGen++;
				srv.Reset();
			}
			t12.Reset(); t11.Reset(); w = h = 0; fmt = DXGI_FORMAT_UNKNOWN;
		}
	};

	const int Slots = 6;
	const DWORD FrameWaitMs = 2000, IdleWaitMs = 5000;

	struct XefgApi
	{
		bool tried = false, loaded = false;
		HMODULE xellDll = nullptr, fgDll = nullptr;
		XefgCreateContextFn createContext = nullptr;
		XefgGetPropertiesFn getProperties = nullptr;
		XefgInitFromSwapChainDescFn initFromDesc = nullptr;
		XefgGetSwapChainPtrFn getSwapChainPtr = nullptr;
		XefgTagFrameResourceFn tagFrameResource = nullptr;
		XefgTagFrameConstantsFn tagFrameConstants = nullptr;
		XefgSetPresentIdFn setPresentId = nullptr;
		XefgSetEnabledFn setEnabled = nullptr;
		XefgSetLatencyReductionFn setLatencyReduction = nullptr;
		XefgSetLoggingCallbackFn setLoggingCallback = nullptr;
		XefgGetLastPresentStatusFn getLastPresentStatus = nullptr;
		XefgDestroyFn destroy = nullptr;
		XefgSetUiCompositionStateFn setUiComposition = nullptr;
		XellD3D12CreateContextFn xellCreate = nullptr;
		XellSetSleepModeFn xellSetSleepMode = nullptr;
		XellSleepFn xellSleep = nullptr;
		XellAddMarkerDataFn xellAddMarker = nullptr;
		XellDestroyContextFn xellDestroy = nullptr;
	};

	struct State
	{
		HMODULE upscalerDll = nullptr, loaderDll = nullptr, fgDll = nullptr;
		ffxFunctions fx = {};
		bool loaded = false;
		std::atomic<bool> failed{ false };
		bool teardownDue = false;
		std::atomic<bool> fatal{ false };

		ID3D11Device* d11Base = nullptr;
		ComPtr<ID3D11Device5> d11;
		ComPtr<ID3D11DeviceContext4> ctx;
		ComPtr<ID3D12Device> d12;
		ComPtr<IDXGIFactory4> factory;
		ComPtr<ID3D12CommandQueue> queue;
		ComPtr<ID3D12CommandAllocator> alloc[Slots];
		ComPtr<ID3D12GraphicsCommandList> list[Slots];
		uint64_t allocFence[Slots] = {};
		bool slotTimed[Slots] = {};
		bool slotFg[Slots] = {};
		ComPtr<ID3D11Fence> in11;
		ComPtr<ID3D12Fence> in12;
		ComPtr<ID3D12Fence> out12;
		ComPtr<ID3D11Fence> out11;
		uint64_t inValue = 0, outValue = 0;
		HANDLE event = nullptr;
		uint64_t submits = 0;
		ComPtr<ID3D12QueryHeap> timestamps;
		ComPtr<ID3D12Resource> readback;
		double tickMs = 0;

		Shared color, depth, motion, output;

		ffxContext fsr = nullptr;
		ComPtr<ID3D12Resource> expTex;
		ComPtr<ID3D12Resource> expUpload;
		float expValue = 0;
		bool exposureRequired = false;
		uint64_t providerGen = 0;
		std::string wantProvider;
		uint64_t overrideId = 0;
		bool providersListed = false;
		uint32_t ctxDisplayW = 0, ctxDisplayH = 0, ctxRenderW = 0, ctxRenderH = 0, ctxFlags = 0;
		int errors = 0;
		Stats stats = {};

		ffxContext fg = nullptr;
		uint32_t fgDisplayW = 0, fgDisplayH = 0, fgRenderW = 0, fgRenderH = 0, fgFlags = 0;
		bool fgProvidersListed = false;
		Shared present, gen, hudless;
		bool fgPendingHud = false;
		ComPtr<ID3D12Resource> hudUp;
		UINT hudUpW = 0, hudUpH = 0;
		D3D12_RESOURCE_STATES hudUpState = D3D12_RESOURCE_STATE_COPY_DEST;
		ComPtr<ID3D12RootSignature> flipRs;
		ComPtr<ID3D12PipelineState> flipPso;
		ComPtr<ID3D12DescriptorHeap> flipHeap;
		UINT flipInc = 0;
		bool flipTried = false, flipOk = false;
		uint64_t flipDispatches = 0, flipRowCopies = 0;
		uint64_t fgFrameId = 0;
		bool fgPending = false;
		bool fgPendingReset = false;
		bool fgHavePrevious = false;
		int fgErrors = 0;
		LONGLONG fgLastEntry = 0;
		uint64_t fgRefreshFrames = 0;
		double fgIntervalTicks = 0;
		bool fgOffLogged = true;

		XefgApi xess;
		xell_context_handle_t xell = nullptr;
		xefg_swapchain_handle_t xfg = nullptr;
		ComPtr<IDXGISwapChain4> xfgSc;
		HWND xfgHwnd = nullptr;
		HWND xfgOwner = nullptr;
		HWND xfgTarget = nullptr;
		bool xfgOwnsWindow = false;
		UINT xfgW = 0, xfgH = 0;
		DXGI_FORMAT xfgFmt = DXGI_FORMAT_UNKNOWN;
		bool xfgPending = false;
		bool xfgEnabled = false;
		bool xfgDisabled = false;
		bool xfgErrorLogged = false;
		bool xfgNoHudlessLogged = false;
		bool xfgShown = false;
		bool xfgPresentLogged = false;
		bool xfgRawLogged = false;
		uint32_t xfgFrameId = 0;
		uint32_t xfgSeenIndexMask = 0;
		FrameData xfgPendingFd = {};
	} g;

	std::mutex g_statsLock;
	Stats g_published = {};

	void Publish()
	{
		std::lock_guard<std::mutex> l(g_statsLock);
		g.stats.presentsHooked = PresentsSeen();
		g_published = g.stats;
	}

	void Average(float& avg, double sample)
	{
		avg = avg == 0.0f ? (float)sample : avg + ((float)sample - avg) / 32.0f;
	}

	DXGI_FORMAT Typed(DXGI_FORMAT f)
	{
		switch (f)
		{
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_FLOAT;
		default: return f;
		}
	}

	bool Typeless(DXGI_FORMAT f)
	{
		switch (f)
		{
		case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_TYPELESS:
			return true;
		default: return false;
		}
	}

	bool made = false;
	bool deviceLost = false;

	void CheckRemoved()
	{
		HRESULT r12 = g.d12 ? g.d12->GetDeviceRemovedReason() : S_OK;
		HRESULT r11 = g.d11 ? g.d11->GetDeviceRemovedReason() : S_OK;
		HRESULT r = FAILED(r12) ? r12 : r11;
		if (SUCCEEDED(r)) return;
		deviceLost = true;
		if (g.stats.removedReason == (int32_t)r) return;
		g.stats.removedReason = (int32_t)r;
		Log("Device removed (%s): 0x%08X.", FAILED(r12) ? "our D3D12 device" : "the game's D3D11 device", (unsigned)r);
	}

	bool Check(HRESULT hr, const char* what)
	{
		if (SUCCEEDED(hr)) return true;
		Log("%s failed: 0x%08X", what, (unsigned)hr);
		CheckRemoved();
		return false;
	}

	bool WaitOut(uint64_t value, DWORD ms, const char* what)
	{
		if (!value || g.out12->GetCompletedValue() >= value) return true;
		if (!Check(g.out12->SetEventOnCompletion(value, g.event), "SetEventOnCompletion")) return false;
		DWORD w = WaitForSingleObject(g.event, ms);
		if (w == WAIT_OBJECT_0) return true;
		Log("%s: the GPU did not finish within %lu ms (wait result %lu, fence at %llu of %llu).", what, ms, w,
			(unsigned long long)g.out12->GetCompletedValue(), (unsigned long long)value);
		CheckRemoved();
		deviceLost = true;
		return false;
	}

	bool WaitIdle(const char* what, bool evenIfLost = false)
	{
		if (!g.queue || !g.out12) return true;
		if (deviceLost && !evenIfLost) return false;
		uint64_t v = ++g.outValue;
		if (!Check(g.queue->Signal(g.out12.Get(), v), "queue Signal")) return false;
		return WaitOut(v, IdleWaitMs, what);
	}

	void ReleaseShared()
	{
		g.color.Release();
		g.depth.Release();
		g.motion.Release();
		g.output.Release();
		g.present.Release();
		g.gen.Release();
		g.hudless.Release();
	}

	const wchar_t* const kXeFgOverlayClass = L"FSR4XeFGOverlay";

	LRESULT CALLBACK XeFgOverlayProc(HWND h, UINT msg, WPARAM w, LPARAM l)
	{
		switch (msg)
		{
		case WM_NCHITTEST: return HTTRANSPARENT;
		case WM_ERASEBKGND: return 1;
		case WM_SETCURSOR: return TRUE;
		default: return DefWindowProcW(h, msg, w, l);
		}
	}

	void OnXeFgLog(const char* msg, xefg_swapchain_logging_level_t level, void*)
	{
		if (level == XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR || level == XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING)
			Log("XeSS FG: %s", msg ? msg : "");
	}

	bool LoadXessApi(const std::wstring& d)
	{
		if (g.xess.tried) return g.xess.loaded;
		g.xess.tried = true;
		g.xess.xellDll = LoadLibraryExW((d + L"libxell.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!g.xess.xellDll) { Log("Could not load libxell.dll: error %lu (XeSS frame generation unavailable).", GetLastError()); return false; }
		g.xess.fgDll = LoadLibraryExW((d + L"libxess_fg.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!g.xess.fgDll) { Log("Could not load libxess_fg.dll: error %lu (XeSS frame generation unavailable).", GetLastError()); return false; }
		HMODULE fg = g.xess.fgDll, xl = g.xess.xellDll;
#define XGET(field, mod, name) g.xess.field = (decltype(g.xess.field))GetProcAddress(mod, name)
		XGET(createContext, fg, "xefgSwapChainD3D12CreateContext");
		XGET(getProperties, fg, "xefgSwapChainD3D12GetProperties");
		XGET(initFromDesc, fg, "xefgSwapChainD3D12InitFromSwapChainDesc");
		XGET(getSwapChainPtr, fg, "xefgSwapChainD3D12GetSwapChainPtr");
		XGET(tagFrameResource, fg, "xefgSwapChainD3D12TagFrameResource");
		XGET(tagFrameConstants, fg, "xefgSwapChainTagFrameConstants");
		XGET(setPresentId, fg, "xefgSwapChainSetPresentId");
		XGET(setEnabled, fg, "xefgSwapChainSetEnabled");
		XGET(setLatencyReduction, fg, "xefgSwapChainSetLatencyReduction");
		XGET(setLoggingCallback, fg, "xefgSwapChainSetLoggingCallback");
		XGET(getLastPresentStatus, fg, "xefgSwapChainGetLastPresentStatus");
		XGET(destroy, fg, "xefgSwapChainDestroy");
		XGET(setUiComposition, fg, "xefgSwapChainSetUiCompositionState");
		XGET(xellCreate, xl, "xellD3D12CreateContext");
		XGET(xellSetSleepMode, xl, "xellSetSleepMode");
		XGET(xellSleep, xl, "xellSleep");
		XGET(xellAddMarker, xl, "xellAddMarkerData");
		XGET(xellDestroy, xl, "xellDestroyContext");
#undef XGET
		if (!g.xess.createContext || !g.xess.getProperties || !g.xess.initFromDesc || !g.xess.getSwapChainPtr
			|| !g.xess.tagFrameResource || !g.xess.tagFrameConstants || !g.xess.setPresentId || !g.xess.setEnabled
			|| !g.xess.setLatencyReduction || !g.xess.getLastPresentStatus || !g.xess.destroy
			|| !g.xess.xellCreate || !g.xess.xellSetSleepMode || !g.xess.xellSleep || !g.xess.xellAddMarker || !g.xess.xellDestroy)
		{
			Log("libxess_fg.dll/libxell.dll lack required entry points (XeSS frame generation unavailable).");
			return false;
		}
		g.xess.loaded = true;
		return true;
	}

	void DestroyXeFg()
	{
		if (!g.xess.loaded)
		{
			g.xfg = nullptr;
			g.xfgSc.Reset();
			g.xell = nullptr;
			return;
		}
		if (g.xfgSc) g.xfgSc.Reset();
		if (g.xfg && g.xess.destroy)
		{
			xefg_swapchain_result_t r = g.xess.destroy(g.xfg);
			if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) Log("XeSS FG: xefgSwapChainDestroy failed: %d.", (int)r);
		}
		g.xfg = nullptr;
		if (g.xell && g.xess.xellDestroy)
		{
			xell_result_t r = g.xess.xellDestroy(g.xell);
			if (r != XELL_RESULT_SUCCESS) Log("XeSS FG: xellDestroyContext failed: %d.", (int)r);
		}
		g.xell = nullptr;
		if (g.xfgOwnsWindow && g.xfgHwnd) DestroyWindow(g.xfgHwnd);
		g.xfgHwnd = nullptr;
		g.xfgTarget = nullptr;
		g.xfgOwnsWindow = false;
		g.xfgOwner = nullptr;
		g.xfgW = g.xfgH = 0;
		g.xfgFmt = DXGI_FORMAT_UNKNOWN;
		g.xfgPending = false;
		g.xfgEnabled = false;
		g.xfgShown = false;
		g.xfgPresentLogged = false;
		g.xfgRawLogged = false;
		g.xfgFrameId = 0;
		g.stats.fgProviderId = 0;
		g.stats.fgProvider[0] = 0;
		g.stats.fgMemory = 0;
	}

	void DestroyFg()
	{
		if (g.fg && g.fx.DestroyContext)
		{
			ffxConfigureDescFrameGeneration c = {};
			c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
			c.frameGenerationEnabled = false;
			c.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
			c.frameID = g.fgFrameId;
			g.fx.Configure(&g.fg, &c.header);
			g.fx.DestroyContext(&g.fg, nullptr);
			Log("FG context destroyed (%llu frames prepared, %llu generated frames shown; hudless flipped by the dispatch %llu times, by row copies %llu).", (unsigned long long)g.stats.fgPrepared, (unsigned long long)g.stats.fgGenerated, (unsigned long long)g.flipDispatches, (unsigned long long)g.flipRowCopies);
		}
		g.fg = nullptr;
		g.fgDisplayW = g.fgDisplayH = g.fgRenderW = g.fgRenderH = g.fgFlags = 0;
		g.fgPending = g.fgHavePrevious = false;
		g.stats.fgProviderId = 0;
		g.stats.fgProvider[0] = 0;
		g.stats.fgMemory = 0;
	}

	void DestroyContext()
	{
		DestroyXeFg();
		DestroyFg();
		if (g.fsr && g.fx.DestroyContext) g.fx.DestroyContext(&g.fsr, nullptr);
		g.fsr = nullptr;
		g.ctxDisplayW = g.ctxDisplayH = g.ctxRenderW = g.ctxRenderH = g.ctxFlags = 0;
		g.stats.providerId = 0;
		g.stats.provider[0] = 0;
		g.stats.fsrMemory = 0;
	}

	void Teardown(const char* why)
	{
		bool idle = (g.d12 && FAILED(g.d12->GetDeviceRemovedReason())) || WaitIdle("teardown", true);
		if (idle)
		{
			DestroyContext();
			ReleaseShared();
			for (int i = 0; i < Slots; i++) { g.list[i].Reset(); g.alloc[i].Reset(); }
			g.timestamps.Reset();
			g.readback.Reset();
			g.expTex.Reset();
			g.expUpload.Reset();
			g.hudUp.Reset();
			g.flipPso.Reset(); g.flipRs.Reset(); g.flipHeap.Reset();
			g.flipTried = g.flipOk = false;
			g.in12.Reset();
			g.out12.Reset();
			g.queue.Reset();
			g.d12.Reset();
			g.factory.Reset();
		}
		else
		{
			g.xfg = nullptr;
			g.xfgSc.Reset();
			g.xell = nullptr;
			if (g.xfgOwnsWindow && g.xfgHwnd) DestroyWindow(g.xfgHwnd);
			g.xfgHwnd = nullptr;
			g.xfgTarget = nullptr;
			g.xfgOwnsWindow = false;
			g.xfgOwner = nullptr;
			g.xfgW = g.xfgH = 0;
			g.xfgFmt = DXGI_FORMAT_UNKNOWN;
			g.xfgPending = false;
			g.xfgEnabled = false;
			g.xfgShown = false;
			g.xfgPresentLogged = false;
			g.xfgRawLogged = false;
			g.xfgFrameId = 0;
			g.factory.Reset();
			g.fsr = nullptr;
			g.fg = nullptr;
			g.fgDisplayW = g.fgDisplayH = g.fgRenderW = g.fgRenderH = g.fgFlags = 0;
			g.fgPending = g.fgHavePrevious = false;
			g.ctxDisplayW = g.ctxDisplayH = g.ctxRenderW = g.ctxRenderH = g.ctxFlags = 0;
			g.stats.providerId = 0;
			g.stats.provider[0] = 0;
			g.stats.fsrMemory = 0;
			g.stats.fgProviderId = 0;
			g.stats.fgProvider[0] = 0;
			for (Shared* s : { &g.color, &g.depth, &g.motion, &g.output, &g.present, &g.gen, &g.hudless }) { s->t12.Detach(); s->Release(); }
			for (int i = 0; i < Slots; i++) { g.list[i].Detach(); g.alloc[i].Detach(); }
			g.timestamps.Detach();
			g.readback.Detach();
			g.expTex.Detach();
			g.expUpload.Detach();
			g.hudUp.Detach();
			g.flipPso.Detach(); g.flipRs.Detach(); g.flipHeap.Detach();
			g.flipTried = g.flipOk = false;
			g.in12.Detach();
			g.out12.Detach();
			g.queue.Detach();
			g.d12.Detach();
		}
		for (int i = 0; i < Slots; i++) { g.allocFence[i] = 0; g.slotTimed[i] = false; }
		g.in11.Reset();
		g.out11.Reset();
		g.ctx.Reset();
		g.d11.Reset();
		g.d11Base = nullptr;
		g.inValue = g.outValue = 0;
		g.expValue = 0;
		g.providersListed = false;
		g.overrideId = 0;
		g.exposureRequired = false;
		deviceLost = false;
		Log("Bridge shut down (%s)%s.", why, idle ? "" : "; its GPU objects abandoned, the queue was not idle");
	}

	bool InitDevices(ID3D11Resource* any)
	{
		ComPtr<ID3D11Device> dev;
		any->GetDevice(&dev);
		g.d11Base = dev.Get();
		if (!Check(dev.As(&g.d11), "ID3D11Device5 (Windows 10 1703 or later)")) return false;
		ComPtr<ID3D11DeviceContext> ic;
		dev->GetImmediateContext(&ic);
		if (!Check(ic.As(&g.ctx), "ID3D11DeviceContext4")) return false;

		ComPtr<IDXGIDevice> xd;
		ComPtr<IDXGIAdapter> ad;
		DXGI_ADAPTER_DESC ds = {};
		if (!Check(dev.As(&xd), "IDXGIDevice") || !Check(xd->GetAdapter(&ad), "GetAdapter") || !Check(ad->GetDesc(&ds), "GetDesc")) return false;
		WideCharToMultiByte(CP_UTF8, 0, ds.Description, -1, g.stats.adapter, sizeof g.stats.adapter, nullptr, nullptr);

		g.factory.Reset();
		ComPtr<IDXGIAdapter1> ad12;
		if (!Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&g.factory)), "CreateDXGIFactory2")) return false;
		if (!Check(g.factory->EnumAdapterByLuid(ds.AdapterLuid, IID_PPV_ARGS(&ad12)), "EnumAdapterByLuid")) return false;
		if (!Check(D3D12CreateDevice(ad12.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.d12)), "D3D12CreateDevice")) return false;

		D3D12_COMMAND_QUEUE_DESC qd = {};
		qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (!Check(g.d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue)), "CreateCommandQueue")) return false;
		for (int i = 0; i < Slots; i++)
		{
			if (!Check(g.d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.alloc[i])), "CreateCommandAllocator")) return false;
			if (!Check(g.d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc[i].Get(), nullptr, IID_PPV_ARGS(&g.list[i])), "CreateCommandList")) return false;
			if (!Check(g.list[i]->Close(), "command list Close")) return false;
		}

		D3D12_QUERY_HEAP_DESC qh = {};
		qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		qh.Count = 2 * Slots;
		if (!Check(g.d12->CreateQueryHeap(&qh, IID_PPV_ARGS(&g.timestamps)), "CreateQueryHeap")) return false;
		D3D12_HEAP_PROPERTIES hp = {};
		hp.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC bd = {};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bd.Width = 2 * Slots * sizeof(uint64_t);
		bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (!Check(g.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.readback)), "timestamp readback buffer")) return false;
		UINT64 freq = 0;
		if (!Check(g.queue->GetTimestampFrequency(&freq), "GetTimestampFrequency") || !freq) return false;
		g.tickMs = 1000.0 / (double)freq;

		HANDLE h = nullptr;
		if (!Check(g.d11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g.in11)), "ID3D11Device5::CreateFence")) return false;
		if (!Check(g.in11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h), "in fence CreateSharedHandle")) return false;
		HRESULT hr = g.d12->OpenSharedHandle(h, IID_PPV_ARGS(&g.in12));
		CloseHandle(h);
		if (!Check(hr, "in fence OpenSharedHandle")) return false;
		if (!Check(g.d12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g.out12)), "ID3D12Device::CreateFence")) return false;
		h = nullptr;
		if (!Check(g.d12->CreateSharedHandle(g.out12.Get(), nullptr, GENERIC_ALL, nullptr, &h), "out fence CreateSharedHandle")) return false;
		hr = g.d11->OpenSharedFence(h, IID_PPV_ARGS(&g.out11));
		CloseHandle(h);
		if (!Check(hr, "out fence OpenSharedFence")) return false;
		if (!g.event && !(g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr))) { Log("CreateEventW failed: error %lu.", GetLastError()); return false; }

		g.stats.bridgeStarts++;
		Log("Bridge ready on %s: D3D12 device and queue, shared fences (start %u).", g.stats.adapter, g.stats.bridgeStarts);
		return true;
	}

	bool MakeShared(Shared& s, UINT w, UINT hgt, DXGI_FORMAT fmt, bool uav, const char* name, bool view, int srcFormat);

	bool EnsureShared(Shared& s, ID3D11Texture2D* src, bool uav, const char* name, bool view)
	{
		D3D11_TEXTURE2D_DESC sd;
		src->GetDesc(&sd);
		DXGI_FORMAT fmt = Typed(sd.Format);
		if (s.t11 && s.w == sd.Width && s.h == sd.Height && s.fmt == fmt) return true;
		if (sd.SampleDesc.Count != 1) { Log("%s: multisampled textures are not supported.", name); return false; }
		if (sd.MipLevels != 1 || sd.ArraySize != 1) { Log("%s: %u mips, %u slices: CopyResource needs exactly one of each.", name, sd.MipLevels, sd.ArraySize); return false; }
		if (Typeless(fmt)) { Log("%s: no typed format for game texture format %d.", name, (int)sd.Format); return false; }
		return MakeShared(s, sd.Width, sd.Height, fmt, uav, name, view, (int)sd.Format);
	}

	bool MakeShared(Shared& s, UINT w, UINT hgt, DXGI_FORMAT fmt, bool uav, const char* name, bool view, int srcFormat)
	{
		if (s.t11 && s.w == w && s.h == hgt && s.fmt == fmt) return true;
		if (!WaitIdle("new shared texture")) return false;
		s.Release();
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = w;
		d.Height = hgt;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = fmt;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
		d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		if (!Check(g.d11->CreateTexture2D(&d, nullptr, &s.t11), name)) return false;

		ComPtr<IDXGIResource1> r;
		HANDLE h = nullptr;
		if (!Check(s.t11.As(&r), "IDXGIResource1") || !Check(r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h), "texture CreateSharedHandle"))
			{ s.Release(); return false; }
		HRESULT hr = g.d12->OpenSharedHandle(h, IID_PPV_ARGS(&s.t12));
		CloseHandle(h);
		if (!Check(hr, "texture OpenSharedHandle")) { s.Release(); return false; }
		s.w = w;
		s.h = hgt;
		s.fmt = fmt;
		made = true;
		if (view)
		{
			ComPtr<ID3D11ShaderResourceView> srv;
			if (!Check(g.d11->CreateShaderResourceView(s.t11.Get(), nullptr, &srv), "shared texture view")) { s.Release(); return false; }
			std::lock_guard<std::mutex> l(g_viewLock);
			s.srv = srv;
			g_viewGen++;
		}
		Log("Shared %s %ux%u, format %d (game texture format %d)%s.", name, s.w, s.h, (int)fmt, srcFormat, view ? ", viewed by Unity" : "");
		return true;
	}

	bool PickProvider()
	{
		if (g.providersListed) return g.wantProvider.empty() || g.overrideId != 0;
		g.providersListed = true;
		uint64_t count = 0;
		ffxQueryDescGetVersions vq = {};
		vq.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
		vq.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		vq.device = g.d12.Get();
		vq.outputCount = &count;
		ffxReturnCode_t rc = g.fx.Query(nullptr, &vq.header);
		uint64_t ids[16] = {};
		const char* names[16] = {};
		if (rc == FFX_API_RETURN_OK && count)
		{
			if (count > 16) count = 16;
			vq.versionIds = ids;
			vq.versionNames = names;
			rc = g.fx.Query(nullptr, &vq.header);
		}
		if (rc != FFX_API_RETURN_OK) { Log("FSR providers: the version query failed (%u).", rc); return g.wantProvider.empty(); }
		std::string list;
		for (uint64_t i = 0; i < count; i++)
		{
			char item[96];
			snprintf(item, sizeof item, "%s'%s' (id 0x%llX)", i ? ", " : "", names[i] ? names[i] : "?", (unsigned long long)ids[i]);
			list += item;
			if (!g.overrideId && !g.wantProvider.empty() && names[i] && strncmp(names[i], g.wantProvider.c_str(), g.wantProvider.size()) == 0)
				g.overrideId = ids[i];
		}
		Log("FSR providers on this GPU (%llu): %s.", (unsigned long long)count, list.c_str());
		if (g.wantProvider.empty()) return true;
		if (!g.overrideId) { Log("FSR provider '%s' asked for: not offered here.", g.wantProvider.c_str()); return false; }
		Log("FSR provider forced: '%s' (id 0x%llX).", g.wantProvider.c_str(), (unsigned long long)g.overrideId);
		return true;
	}

	bool EnsureContext(const FrameData& fd)
	{
		bool dynamic = (fd.createFlags & FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION) != 0;
		uint32_t keyW = dynamic ? (fd.maxRenderW > fd.renderW ? fd.maxRenderW : fd.renderW) : fd.renderW;
		uint32_t keyH = dynamic ? (fd.maxRenderH > fd.renderH ? fd.maxRenderH : fd.renderH) : fd.renderH;
		if (g.fsr && g.ctxDisplayW == fd.displayW && g.ctxDisplayH == fd.displayH && g.ctxRenderW == keyW && g.ctxRenderH == keyH
			&& g.ctxFlags == fd.createFlags) return true;
		LARGE_INTEGER t0, t1, qf;
		QueryPerformanceCounter(&t0);
		if (!WaitIdle("new FSR context")) return false;
		DestroyContext();
		if (!PickProvider()) return false;

		ffxCreateBackendDX12Desc backend = {};
		backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
		backend.device = g.d12.Get();
		ffxCreateContextDescUpscaleVersion version = {};
		version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
		version.version = FFX_UPSCALER_VERSION;
		ffxCreateContextDescUpscale desc = {};
		desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		desc.flags = fd.createFlags;
		desc.maxRenderSize = { keyW, keyH };
		desc.maxUpscaleSize = { fd.displayW, fd.displayH };
		desc.fpMessage = OnFfxMessage;
		desc.header.pNext = &backend.header;
		backend.header.pNext = &version.header;
		ffxOverrideVersion force = {};
		force.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
		force.versionId = g.overrideId;
		if (g.overrideId) version.header.pNext = &force.header;

		ffxReturnCode_t rc = g.fx.CreateContext(&g.fsr, &desc.header, nullptr);
		if (rc != FFX_API_RETURN_OK) { Log("ffxCreateContext failed: %u.", rc); g.fsr = nullptr; CheckRemoved(); return false; }
		QueryPerformanceCounter(&t1);
		QueryPerformanceFrequency(&qf);
		double madeMs = (t1.QuadPart - t0.QuadPart) * 1000.0 / qf.QuadPart;
		g.ctxDisplayW = fd.displayW;
		g.ctxDisplayH = fd.displayH;
		g.ctxRenderW = keyW;
		g.ctxRenderH = keyH;
		g.ctxFlags = fd.createFlags;
		g.stats.contextStarts++;
		made = true;

		ffxQueryGetProviderVersion pv = {};
		pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
		if (g.fx.Query(&g.fsr, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
		{
			g.stats.providerId = pv.versionId;
			snprintf(g.stats.provider, sizeof g.stats.provider, "%s", pv.versionName);
		}
		FfxApiEffectMemoryUsage mem = {};
		ffxQueryDescUpscaleGetGPUMemoryUsage mq = {};
		mq.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE;
		mq.gpuMemoryUsageUpscaler = &mem;
		ffxReturnCode_t mrc = g.fx.Query(&g.fsr, &mq.header);
		g.stats.fsrMemory = mrc == FFX_API_RETURN_OK ? mem.totalUsageInBytes : 0;
		Log("FSR context %ux%u -> %ux%u, flags 0x%X: provider '%s' (id 0x%llX); GPU memory %.1f MB (%.1f MB aliasable)%s; context %u, made in %.1f ms (queue idle, old one destroyed, new one created).",
			fd.renderW, fd.renderH, fd.displayW, fd.displayH, fd.createFlags, g.stats.provider, (unsigned long long)g.stats.providerId,
			mem.totalUsageInBytes / 1048576.0, mem.aliasableUsageInBytes / 1048576.0, mrc == FFX_API_RETURN_OK ? "" : " (query failed)",
			g.stats.contextStarts, madeMs);
		ffxQueryDescUpscaleGetResourceRequirements rq = {};
		rq.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
		ffxReturnCode_t rrc = g.fx.Query(&g.fsr, &rq.header);
		if (rrc == FFX_API_RETURN_OK)
			Log("FSR inputs: required 0x%llX, optional 0x%llX (reactive mask %s, transparency-and-composition mask %s).",
				(unsigned long long)rq.required_resources, (unsigned long long)rq.optional_resources,
				(rq.required_resources & FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK) ? "required" : (rq.optional_resources & FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK) ? "optional" : "not used",
				(rq.required_resources & FFX_API_QUERY_RESOURCE_INPUT_TRANSPARENCYCOMPOSITION) ? "required" : (rq.optional_resources & FFX_API_QUERY_RESOURCE_INPUT_TRANSPARENCYCOMPOSITION) ? "optional" : "not used");
		else Log("FSR inputs: the resource-requirements query failed (%u).", rrc);
		if (rrc == FFX_API_RETURN_OK)
		{
			bool req = (rq.required_resources & FFX_API_QUERY_RESOURCE_INPUT_EXPOSURE) != 0;
			if (req != g.exposureRequired) Log("FSR exposure input %s by this provider: %s.", req ? "required" : "not required", req ? "the game's exposure is handed to it" : "its own auto exposure");
			g.exposureRequired = req;
			g.stats.exposureWanted = req ? 1 : 0;
		}
		return true;
	}

	void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to, D3D12_RESOURCE_BARRIER& b)
	{
		b = {};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = r;
		b.Transition.StateBefore = from;
		b.Transition.StateAfter = to;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	}

	typedef HRESULT(WINAPI* D3DCompileFn)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
	static const char kFlipHlsl[] =
		"Texture2D<float4> src : register(t0);\n"
		"RWTexture2D<float4> dst : register(u0);\n"
		"[numthreads(8, 8, 1)]\n"
		"void main(uint3 id : SV_DispatchThreadID)\n"
		"{\n"
		"	uint w, h;\n"
		"	dst.GetDimensions(w, h);\n"
		"	if (id.x >= w || id.y >= h) return;\n"
		"	dst[id.xy] = src[uint2(id.x, h - 1 - id.y)];\n"
		"}\n";

	bool EnsureFlip()
	{
		if (g.flipTried) return g.flipOk;
		g.flipTried = true;
		HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
		D3DCompileFn compile = dc ? (D3DCompileFn)GetProcAddress(dc, "D3DCompile") : nullptr;
		if (!compile) { Log("Hudless flip: d3dcompiler_47.dll not available (error %lu): the row copies do the flip.", GetLastError()); return false; }
		ComPtr<ID3DBlob> cs, err;
		HRESULT hr = compile(kFlipHlsl, sizeof kFlipHlsl - 1, "flip", nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err);
		if (FAILED(hr)) { Log("Hudless flip: shader compile failed: 0x%08X %s; the row copies do the flip.", (unsigned)hr, err ? (const char*)err->GetBufferPointer() : ""); return false; }
		D3D12_DESCRIPTOR_RANGE ranges[2] = {};
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors = 1; ranges[0].BaseShaderRegister = 0; ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ranges[1].NumDescriptors = 1; ranges[1].BaseShaderRegister = 0; ranges[1].OffsetInDescriptorsFromTableStart = 1;
		D3D12_ROOT_PARAMETER param = {};
		param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		param.DescriptorTable.NumDescriptorRanges = 2;
		param.DescriptorTable.pDescriptorRanges = ranges;
		param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC rsd = {};
		rsd.NumParameters = 1;
		rsd.pParameters = &param;
		ComPtr<ID3DBlob> sig, serr;
		if (!Check(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &serr), "hudless flip root signature serialize")) return false;
		if (!Check(g.d12->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g.flipRs)), "hudless flip root signature")) return false;
		D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
		pd.pRootSignature = g.flipRs.Get();
		pd.CS.pShaderBytecode = cs->GetBufferPointer();
		pd.CS.BytecodeLength = cs->GetBufferSize();
		if (!Check(g.d12->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g.flipPso)), "hudless flip pipeline")) { g.flipRs.Reset(); return false; }
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		hd.NumDescriptors = 2 * Slots;
		hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (!Check(g.d12->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.flipHeap)), "hudless flip descriptor heap")) { g.flipPso.Reset(); g.flipRs.Reset(); return false; }
		g.flipInc = g.d12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		g.flipOk = true;
		Log("Hudless flip: one compute dispatch per frame (cs_5_0, %u bytes).", (unsigned)cs->GetBufferSize());
		return true;
	}

	void Fail(const char* why)
	{
		Log("FSR stopped: %s", why);
		CheckRemoved();
		if (deviceLost || !WaitIdle("stopping after an error")) Teardown("after an error");
		else { DestroyContext(); ReleaseShared(); }
		g.errors = 0;
		g.stats.failures++;
		g.failed = true;
	}

	void ReadTimestamps(int slot)
	{
		if (!g.slotTimed[slot]) return;
		g.slotTimed[slot] = false;
		D3D12_RANGE r = { slot * 2 * sizeof(uint64_t), (slot * 2 + 2) * sizeof(uint64_t) };
		void* p = nullptr;
		if (FAILED(g.readback->Map(0, &r, &p))) return;
		const uint64_t* t = (const uint64_t*)((const char*)p + r.Begin);
		if (t[1] > t[0]) Average(g.slotFg[slot] ? g.stats.fgGpuMs : g.stats.gpuMs, (t[1] - t[0]) * g.tickMs);
		g.slotFg[slot] = false;
		D3D12_RANGE none = { 0, 0 };
		g.readback->Unmap(0, &none);
	}

	bool EnsureExposure(ID3D12GraphicsCommandList* l, int slot, float value)
	{
		if (!g.expTex)
		{
			D3D12_HEAP_PROPERTIES hp = {};
			hp.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC td = {};
			td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			td.Width = td.Height = 1;
			td.DepthOrArraySize = td.MipLevels = 1;
			td.Format = DXGI_FORMAT_R32_FLOAT;
			td.SampleDesc.Count = 1;
			if (!Check(g.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.expTex)), "exposure texture")) return false;
			hp.Type = D3D12_HEAP_TYPE_UPLOAD;
			D3D12_RESOURCE_DESC bd = {};
			bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			bd.Width = Slots * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
			bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
			bd.SampleDesc.Count = 1;
			bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			if (!Check(g.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&g.expUpload)), "exposure upload buffer")) return false;
			g.expValue = 0;
		}
		if (g.expValue == value) return true;
		bool first = g.expValue == 0;
		const UINT64 at = (UINT64)slot * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
		void* p = nullptr;
		D3D12_RANGE none = { 0, 0 };
		if (!Check(g.expUpload->Map(0, &none, &p), "exposure upload Map")) return false;
		*(float*)((char*)p + at) = value;
		D3D12_RANGE written = { (SIZE_T)at, (SIZE_T)at + sizeof(float) };
		g.expUpload->Unmap(0, &written);
		D3D12_RESOURCE_BARRIER b;
		if (!first) { Barrier(g.expTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST, b); l->ResourceBarrier(1, &b); }
		D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
		dst.pResource = g.expTex.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.pResource = g.expUpload.Get();
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = at;
		src.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_FLOAT, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT };
		l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		Barrier(g.expTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, b);
		l->ResourceBarrier(1, &b);
		g.expValue = value;
		return true;
	}

	struct Handed { float nearM, farM, sharpness, preExposure, exposure; uint32_t createFlags, dispatchFlags; };
	// Leftover, nothing reads g_handed in this build. Does no harm.
	Handed g_handed = { -1 };

	void TimingMark(int code);
	const uint32_t DirectColor = 1, DirectOutput = 2, DirectMotion = 4, DirectHudless = 8;

	void ListFgProviders()
	{
		if (g.fgProvidersListed) return;
		g.fgProvidersListed = true;
		uint64_t count = 0;
		ffxQueryDescGetVersions vq = {};
		vq.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
		vq.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
		vq.device = g.d12.Get();
		vq.outputCount = &count;
		ffxReturnCode_t rc = g.fx.Query(nullptr, &vq.header);
		uint64_t ids[16] = {};
		const char* names[16] = {};
		if (rc == FFX_API_RETURN_OK && count)
		{
			if (count > 16) count = 16;
			vq.versionIds = ids;
			vq.versionNames = names;
			rc = g.fx.Query(nullptr, &vq.header);
		}
		if (rc != FFX_API_RETURN_OK) { Log("FG providers: the version query failed (%u).", rc); return; }
		std::string list;
		for (uint64_t i = 0; i < count; i++)
		{
			char item[96];
			snprintf(item, sizeof item, "%s'%s' (id 0x%llX)", i ? ", " : "", names[i] ? names[i] : "?", (unsigned long long)ids[i]);
			list += item;
		}
		Log("FG providers on this GPU (%llu): %s.", (unsigned long long)count, list.c_str());
	}

	bool EnsureFg(const FrameData& fd, uint32_t keyW, uint32_t keyH)
	{
		uint32_t flags = (fd.createFlags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0;
		if (g.fg && g.fgDisplayW == fd.displayW && g.fgDisplayH == fd.displayH && g.fgRenderW == keyW && g.fgRenderH == keyH && g.fgFlags == flags) return true;
		if (!WaitIdle("new FG context")) return false;
		DestroyFg();
		ListFgProviders();
		ffxCreateBackendDX12Desc backend = {};
		backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
		backend.device = g.d12.Get();
		ffxCreateContextDescFrameGenerationVersion version = {};
		version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
		version.version = FFX_FRAMEGENERATION_VERSION;
		ffxCreateContextDescFrameGeneration desc = {};
		desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
		desc.flags = flags;
		desc.displaySize = { fd.displayW, fd.displayH };
		desc.maxRenderSize = { keyW, keyH };
		desc.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
		desc.header.pNext = &backend.header;
		backend.header.pNext = &version.header;
		ffxReturnCode_t rc = g.fx.CreateContext(&g.fg, &desc.header, nullptr);
		if (rc != FFX_API_RETURN_OK) { Log("FG ffxCreateContext failed: %u.", rc); g.fg = nullptr; CheckRemoved(); return false; }
		g.fgDisplayW = fd.displayW; g.fgDisplayH = fd.displayH; g.fgRenderW = keyW; g.fgRenderH = keyH; g.fgFlags = flags;
		g.fgHavePrevious = false;
		made = true;
		ffxConfigureDescGlobalDebug dbg = {};
		dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
		dbg.effectId = FFX_API_EFFECT_ID_FRAMEGENERATION;
		dbg.fpMessage = OnFfxMessage;
		g.fx.Configure(&g.fg, &dbg.header);
		ffxQueryGetProviderVersion pv = {};
		pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
		if (g.fx.Query(&g.fg, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
		{
			g.stats.fgProviderId = pv.versionId;
			snprintf(g.stats.fgProvider, sizeof g.stats.fgProvider, "%s", pv.versionName);
		}
		FfxApiEffectMemoryUsage mem = {};
		ffxQueryDescFrameGenerationGetGPUMemoryUsage mq = {};
		mq.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
		mq.gpuMemoryUsageFrameGeneration = &mem;
		ffxReturnCode_t mrc = g.fx.Query(&g.fg, &mq.header);
		g.stats.fgMemory = mrc == FFX_API_RETURN_OK ? mem.totalUsageInBytes : 0;
		Log("FG context: inputs up to %ux%u, display %ux%u, flags 0x%X: provider '%s' (id 0x%llX); GPU memory %.1f MB%s; manual dispatch, presented through the game's swap chain.",
			keyW, keyH, fd.displayW, fd.displayH, flags, g.stats.fgProvider, (unsigned long long)g.stats.fgProviderId, mem.totalUsageInBytes / 1048576.0, mrc == FFX_API_RETURN_OK ? "" : " (query failed)");
		return true;
	}

	// Called when FSR is fully stopped (Release), a swap chain is resized, or
	// the host is destroyed. XeFG can then be initialised again after a failed
	// attempt instead of staying disabled for the rest of the session.
	void ResetXeFgState()
	{
		g.xfgDisabled = false;
		g.xfgErrorLogged = false;
	}

	void PositionXeFgOverlay()
	{
		if (!g.xfgOwnsWindow || !g.xfgHwnd || !g.xfgOwner) return;
		RECT c = {};
		if (!GetClientRect(g.xfgOwner, &c)) return;
		POINT origin = { 0, 0 };
		if (!ClientToScreen(g.xfgOwner, &origin)) return;
		int w = c.right - c.left, h = c.bottom - c.top;
		// Put the overlay above the game every frame. Both windows are topmost, and activating the
		// game raises it above other topmost windows; without this the XeFG Present fails when the
		// game window takes the top of the z-order.
		SetWindowPos(g.xfgHwnd, HWND_TOPMOST, origin.x, origin.y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
	}

	bool EnsureXeFg(const FrameData& fd, IDXGISwapChain* sc, ID3D11Texture2D* bb, HWND gameHwnd, HWND targetOverride)
	{
		if (!g.xess.loaded || g.xfgDisabled || !g.factory || !g.queue || !g.d12 || !bb) return false;
		D3D11_TEXTURE2D_DESC bd;
		bb->GetDesc(&bd);
		DXGI_FORMAT fmt = Typed(bd.Format);
		if (!gameHwnd && sc)
		{
			ComPtr<IDXGISwapChain1> sc1;
			if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1)))) sc1->GetHwnd(&gameHwnd);
		}
		if (!gameHwnd)
		{
			if (!g.xfgErrorLogged) { Log("XeSS FG: the game swap chain has no window handle."); g.xfgErrorLogged = true; }
			g.xfgDisabled = true;
			return false;
		}
		const bool ownsTarget = targetOverride == nullptr;
		if (g.xfg && g.xfgW == bd.Width && g.xfgH == bd.Height && g.xfgFmt == fmt && g.xfgOwner == gameHwnd
			&& ((ownsTarget && g.xfgOwnsWindow) || (!ownsTarget && !g.xfgOwnsWindow && g.xfgTarget == targetOverride)))
			return true;
		if (!WaitIdle("new XeSS FG swapchain")) return false;
		if (g.xfg || g.xell || g.xfgHwnd) DestroyXeFg();
		if (!g.xell)
		{
			xell_result_t xr = g.xess.xellCreate(g.d12.Get(), &g.xell);
			if (xr != XELL_RESULT_SUCCESS)
			{
				if (!g.xfgErrorLogged) { Log("XeSS FG: xellD3D12CreateContext failed: %d.", (int)xr); g.xfgErrorLogged = true; }
				g.xfgDisabled = true;
				return false;
			}
			xell_sleep_params_t sp = {};
			sp.bLowLatencyMode = 1;
			xr = g.xess.xellSetSleepMode(g.xell, &sp);
			if (xr != XELL_RESULT_SUCCESS) Log("XeSS FG: xellSetSleepMode failed: %d.", (int)xr);
		}
		HWND target = targetOverride;
		if (ownsTarget)
		{
			WNDCLASSW wc = {};
			wc.lpfnWndProc = XeFgOverlayProc;
			wc.hInstance = GetModuleHandleW(nullptr);
			wc.lpszClassName = kXeFgOverlayClass;
			RegisterClassW(&wc);
			RECT client = {};
			GetClientRect(gameHwnd, &client);
			POINT origin = { 0, 0 };
			ClientToScreen(gameHwnd, &origin);
			// Keep this window unowned. Creating an owned window here (the overlay is created on the
			// render thread, the game window belongs to the main thread) blocked inside user32 in
			// CreateWindowExW. Z-order is instead maintained from the Present hook.
			target = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, kXeFgOverlayClass, L"",
				WS_POPUP | WS_VISIBLE, origin.x, origin.y, (int)(client.right - client.left), (int)(client.bottom - client.top), nullptr, nullptr, wc.hInstance, nullptr);
			if (!target)
			{
				if (!g.xfgErrorLogged) { Log("XeSS FG: overlay CreateWindowExW failed: error %lu.", GetLastError()); g.xfgErrorLogged = true; }
				g.xfgDisabled = true;
				return false;
			}
			SetWindowPos(target, HWND_TOPMOST, origin.x, origin.y, (int)(client.right - client.left), (int)(client.bottom - client.top), SWP_NOACTIVATE | SWP_SHOWWINDOW);
		}
		xefg_swapchain_handle_t fg = nullptr;
		xefg_swapchain_result_t r = g.xess.createContext(g.d12.Get(), &fg);
		if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
		{
			if (!g.xfgErrorLogged) { Log("XeSS FG: xefgSwapChainD3D12CreateContext failed: %d.", (int)r); g.xfgErrorLogged = true; }
			g.xfgDisabled = true;
			if (ownsTarget && target) DestroyWindow(target);
			return false;
		}
		g.xfg = fg;
		if (g.xess.setLoggingCallback) g.xess.setLoggingCallback(g.xfg, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, OnXeFgLog, nullptr);
		if (g.xell)
		{
			r = g.xess.setLatencyReduction(g.xfg, g.xell);
			if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) Log("XeSS FG: xefgSwapChainSetLatencyReduction failed: %d.", (int)r);
		}
		xefg_swapchain_d3d12_init_params_t ip = {};
		ip.pApplicationSwapChain = nullptr;
		if (fd.createFlags & FFX_UPSCALE_ENABLE_DEPTH_INVERTED) ip.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
		ip.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
		ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
		xefg_swapchain_properties_t props = {};
		r = g.xess.getProperties(g.xfg, &ip, bd.Width, bd.Height, fmt, &props);
		if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
		{
			if (!g.xfgErrorLogged) { Log("XeSS FG: xefgSwapChainD3D12GetProperties failed: %d.", (int)r); g.xfgErrorLogged = true; }
			g.xfgDisabled = true;
			DestroyXeFg();
			if (ownsTarget && target) DestroyWindow(target);
			return false;
		}
		DXGI_SWAP_CHAIN_DESC1 sd = {};
		sd.Width = bd.Width;
		sd.Height = bd.Height;
		sd.Format = fmt;
		sd.SampleDesc.Count = 1;
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.BufferCount = 2;
		sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		sd.Scaling = DXGI_SCALING_STRETCH;
		r = g.xess.initFromDesc(g.xfg, target, &sd, nullptr, g.queue.Get(), g.factory.Get(), &ip);
		if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
		{
			if (!g.xfgErrorLogged) { Log("XeSS FG: xefgSwapChainD3D12InitFromSwapChainDesc failed: %d (format %d, %ux%u, flags 0x%X).", (int)r, (int)fmt, bd.Width, bd.Height, ip.initFlags); g.xfgErrorLogged = true; }
			g.xfgDisabled = true;
			DestroyXeFg();
			if (ownsTarget && target) DestroyWindow(target);
			return false;
		}
		r = g.xess.getSwapChainPtr(g.xfg, IID_PPV_ARGS(&g.xfgSc));
		if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS || !g.xfgSc)
		{
			if (!g.xfgErrorLogged) { Log("XeSS FG: xefgSwapChainD3D12GetSwapChainPtr failed: %d.", (int)r); g.xfgErrorLogged = true; }
			g.xfgDisabled = true;
			DestroyXeFg();
			if (ownsTarget && target) DestroyWindow(target);
			return false;
		}
		r = g.xess.setEnabled(g.xfg, 1);
		if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) Log("XeSS FG: xefgSwapChainSetEnabled failed: %d.", (int)r);
		g.xfgHwnd = ownsTarget ? target : nullptr;
		g.xfgOwnsWindow = ownsTarget;
		g.xfgTarget = target;
		g.xfgOwner = gameHwnd;
		g.xfgW = bd.Width;
		g.xfgH = bd.Height;
		g.xfgFmt = fmt;
		g.xfgEnabled = true;
		g.xfgSeenIndexMask = 0;
		ResetXeFgState();
		g.stats.fgProviderId = 0x58455353ULL;
		snprintf(g.stats.fgProvider, sizeof g.stats.fgProvider, "XeSS-FG");
		g.stats.fgMemory = 0;
		Log("XeSS FG ready: %ux%u format %d, max interpolated frames %u, descriptors %u, target HWND %p (game %p, owned overlay %d), flags 0x%X.",
			bd.Width, bd.Height, (int)fmt, props.maxSupportedInterpolations, props.requiredDescriptorCount, target, gameHwnd, ownsTarget ? 1 : 0, ip.initFlags);
		return true;
	}

	void FgPrepare(const FrameData& fd, ID3D12GraphicsCommandList* l, uint32_t keyW, uint32_t keyH)
	{
		if (!fd.fg)
		{
			if ((g.fg || g.xfg || g.xell) && WaitIdle("FG off")) { if (g.fg) DestroyFg(); if (g.xfg || g.xell || g.xfgHwnd) DestroyXeFg(); }
			g.fgPending = false;
			g.xfgPending = false;
			ResetXeFgState();
			if (!g.fgOffLogged) { g.fgOffLogged = true; Log("FG off."); }
			return;
		}
		if (fd.fg == 2)
		{
			if (g.fg && WaitIdle("XeSS FG on")) DestroyFg();
			if (g.xfg && !g.xfgEnabled)
			{
				xefg_swapchain_result_t er = g.xess.setEnabled(g.xfg, 1);
				if (er == XEFG_SWAPCHAIN_RESULT_SUCCESS)
				{
					g.xfgEnabled = true;
					g.xfgRawLogged = false;
					Log("XeSS FG: enabled again after the camera/interpolation gap.");
				}
				else Log("XeSS FG: xefgSwapChainSetEnabled(1) after a gap failed: %d.", (int)er);
			}
			g.fgPending = false;
			g.xfgPendingFd = fd;
			g.xfgPending = true;
			g.xfgFrameId++;
			g.stats.fgPrepared++;
			if (!g.fgOffLogged) { g.fgOffLogged = true; Log("XeSS FG selected."); }
			return;
		}
		if (g.xfg || g.xell || g.xfgHwnd)
		{
			if (WaitIdle("FSR FG on")) DestroyXeFg();
			g.xfgPending = false;
		}
		if (!EnsureFg(fd, keyW, keyH)) { g.fgPending = false; return; }
		uint64_t id = ++g.fgFrameId;
		ffxConfigureDescFrameGeneration c = {};
		c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
		c.swapChain = nullptr;
		c.frameGenerationEnabled = true;
		c.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
		c.generationRect = { 0, 0, (int32_t)fd.displayW, (int32_t)fd.displayH };
		c.frameID = id;
		g.fgPendingHud = false;
		if (fd.hudless) MakeShared(g.hudless, fd.displayW, fd.displayH, DXGI_FORMAT_R8G8B8A8_UNORM, false, "hudless", true, -1);
		if (fd.hudless && (fd.direct & DirectHudless) && g.hudless.t12)
		{
			g.fgPendingHud = true;
			if (!g.hudUp || g.hudUpW != g.hudless.w || g.hudUpH != g.hudless.h)
			{
				g.hudUp.Reset();
				D3D12_HEAP_PROPERTIES hp = {};
				hp.Type = D3D12_HEAP_TYPE_DEFAULT;
				D3D12_RESOURCE_DESC td = {};
				td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				td.Width = g.hudless.w;
				td.Height = g.hudless.h;
				td.DepthOrArraySize = td.MipLevels = 1;
				td.Format = g.hudless.fmt;
				td.SampleDesc.Count = 1;
				td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				if (Check(g.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g.hudUp)), "hudless (upright) texture"))
				{ g.hudUpW = g.hudless.w; g.hudUpH = g.hudless.h; g.hudUpState = D3D12_RESOURCE_STATE_COPY_DEST; }
			}
			if (g.hudUp) c.HUDLessColor = ffxApiGetResourceDX12(g.hudUp.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
			else g.fgPendingHud = false;
		}
		ffxReturnCode_t rc = g.fx.Configure(&g.fg, &c.header);
		if (rc != FFX_API_RETURN_OK) { if (++g.fgErrors <= 3) Log("FG configure failed: %u (frame %llu).", rc, (unsigned long long)id); g.fgPending = false; return; }
		ffxDispatchDescFrameGenerationPrepareV2 p = {};
		p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
		p.frameID = id;
		p.flags = c.flags;
		p.commandList = l;
		p.renderSize = { fd.renderW, fd.renderH };
		p.jitterOffset = { fd.jitterX, fd.jitterY };
		p.motionVectorScale = { fd.mvScaleX, fd.mvScaleY };
		p.frameTimeDelta = fd.frameTimeMs;
		p.reset = fd.reset != 0;
		p.cameraNear = fd.cameraNear;
		p.cameraFar = fd.cameraFar;
		p.cameraFovAngleVertical = fd.fovV;
		p.viewSpaceToMetersFactor = 1.0f;
		p.depth = ffxApiGetResourceDX12(g.depth.t12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		p.motionVectors = ffxApiGetResourceDX12(g.motion.t12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		memcpy(p.cameraPosition, fd.camPos, sizeof p.cameraPosition);
		memcpy(p.cameraUp, fd.camUp, sizeof p.cameraUp);
		memcpy(p.cameraRight, fd.camRight, sizeof p.cameraRight);
		memcpy(p.cameraForward, fd.camFwd, sizeof p.cameraForward);
		rc = g.fx.Dispatch(&g.fg, &p.header);
		if (rc != FFX_API_RETURN_OK) { if (++g.fgErrors <= 3) Log("FG prepare failed: %u (frame %llu).", rc, (unsigned long long)id); g.fgPending = false; return; }
		g.stats.fgPrepared++;
		g.fgPending = true;
		g.fgPendingReset = fd.reset != 0;
		if (g.fgOffLogged) { g.fgOffLogged = false; Log("FG on: frames prepared after the upscale, generated at the game's Present (hook %s).", PresentHooked() ? "in place" : "NOT in place: nothing is shown until it is"); }
	}

	void Pace(LONGLONG from, double ms)
	{
		LARGE_INTEGER f, now;
		QueryPerformanceFrequency(&f);
		LONGLONG until = from + (LONGLONG)(ms * f.QuadPart / 1000.0);
		for (;;)
		{
			QueryPerformanceCounter(&now);
			LONGLONG left = until - now.QuadPart;
			if (left <= 0) return;
			if (left * 1000.0 / f.QuadPart > 1.5) Sleep(1);
			else YieldProcessor();
		}
	}

	void Upscale(const FrameData& handed)
	{
		if (!g.loaded || g.failed || !handed.color || !handed.depth || !handed.motion || !handed.output) return;
		FrameData fd = handed;
		float exposure = !g.exposureRequired || !(handed.exposure > 0) ? 0.0f : handed.exposure;
		if (exposure > 0) fd.createFlags &= ~(uint32_t)FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
		float preExposure = 1.0f;
		// expStep only ever fed a log line that isn't in this build, it's dead weight now.
		float expStep = exposure > 0 ? floorf(log2f(exposure) * 4.0f + 0.5f) : -1000.0f;
		(void)expStep;

		ComPtr<ID3D11Device> dev;
		((ID3D11Resource*)fd.color)->GetDevice(&dev);
		if (g.d12 && dev.Get() != g.d11Base) Teardown("the game's D3D11 device changed");
		if (!g.d12 && !InitDevices((ID3D11Resource*)fd.color)) { Teardown("could not start"); Fail("the D3D12 side could not be made (above)."); return; }
		if (!EnsureShared(g.color, (ID3D11Texture2D*)fd.color, false, "color", true)
			|| !EnsureShared(g.depth, (ID3D11Texture2D*)fd.depth, false, "depth", false)
			|| !EnsureShared(g.motion, (ID3D11Texture2D*)fd.motion, false, "motion vectors", true)
			|| !EnsureShared(g.output, (ID3D11Texture2D*)fd.output, true, "output", true)) { Fail("shared textures (above)."); return; }
		if (!EnsureContext(fd)) { Fail("no FSR context (above)."); return; }

		int slot = (int)(g.submits % Slots);
		if (!WaitOut(g.allocFence[slot], FrameWaitMs, "command allocator reuse")) { Fail("the GPU stopped making progress (above)."); return; }
		ReadTimestamps(slot);
		ID3D12GraphicsCommandList* l = g.list[slot].Get();
		if (!Check(g.alloc[slot]->Reset(), "command allocator Reset") || !Check(l->Reset(g.alloc[slot].Get(), nullptr), "command list Reset"))
			{ Fail("command list (above)."); return; }

		if (!(fd.direct & DirectColor)) g.ctx->CopyResource(g.color.t11.Get(), (ID3D11Resource*)fd.color);
		g.ctx->CopyResource(g.depth.t11.Get(), (ID3D11Resource*)fd.depth);
		if (!(fd.direct & DirectMotion)) g.ctx->CopyResource(g.motion.t11.Get(), (ID3D11Resource*)fd.motion);
		if (fd.direct) g.stats.directFrames++;
		TimingMark(3);
		uint64_t ready = ++g.inValue;
		if (!Check(g.ctx->Signal(g.in11.Get(), ready), "D3D11 Signal")) { l->Close(); Fail("fence (above)."); return; }
		LARGE_INTEGER f0, f1, ff;
		QueryPerformanceCounter(&f0);
		g.ctx->Flush();
		QueryPerformanceCounter(&f1);
		QueryPerformanceFrequency(&ff);
		Average(g.stats.flushMs, (f1.QuadPart - f0.QuadPart) * 1000.0 / ff.QuadPart);

		D3D12_RESOURCE_BARRIER in[4], out[4];
		const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		Barrier(g.color.t12.Get(), D3D12_RESOURCE_STATE_COMMON, read, in[0]);
		Barrier(g.depth.t12.Get(), D3D12_RESOURCE_STATE_COMMON, read, in[1]);
		Barrier(g.motion.t12.Get(), D3D12_RESOURCE_STATE_COMMON, read, in[2]);
		Barrier(g.output.t12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, in[3]);
		l->ResourceBarrier(4, in);

		ffxDispatchDescUpscale d = {};
		d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
		d.commandList = l;
		d.color = ffxApiGetResourceDX12(g.color.t12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		d.depth = ffxApiGetResourceDX12(g.depth.t12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		d.motionVectors = ffxApiGetResourceDX12(g.motion.t12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		d.output = ffxApiGetResourceDX12(g.output.t12.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
		d.jitterOffset = { fd.jitterX, fd.jitterY };
		d.motionVectorScale = { fd.mvScaleX, fd.mvScaleY };
		d.renderSize = { fd.renderW, fd.renderH };
		d.upscaleSize = { fd.displayW, fd.displayH };
		d.enableSharpening = fd.sharpness > 0.0f;
		d.sharpness = fd.sharpness;
		d.frameTimeDelta = fd.frameTimeMs;
		d.preExposure = preExposure;
		if (exposure > 0)
		{
			if (!EnsureExposure(l, slot, exposure)) { l->Close(); Fail("exposure input (above)."); return; }
			d.exposure = ffxApiGetResourceDX12(g.expTex.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		}
		d.reset = fd.reset != 0;
		d.cameraNear = fd.cameraNear;
		d.cameraFar = fd.cameraFar;
		d.cameraFovAngleVertical = fd.fovV;
		d.viewSpaceToMetersFactor = 1.0f;
		d.flags = fd.dispatchFlags;
		l->EndQuery(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
		ffxReturnCode_t rc = g.fx.Dispatch(&g.fsr, &d.header);
		l->EndQuery(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
		g.stats.lastResult = (int32_t)rc;
		{
			bool dynamic = (fd.createFlags & FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION) != 0;
			uint32_t keyW = dynamic ? (fd.maxRenderW > fd.renderW ? fd.maxRenderW : fd.renderW) : fd.renderW;
			uint32_t keyH = dynamic ? (fd.maxRenderH > fd.renderH ? fd.maxRenderH : fd.renderH) : fd.renderH;
			FgPrepare(fd, l, keyW, keyH);
		}

		for (int i = 0; i < 4; i++)
		{
			out[i] = in[i];
			std::swap(out[i].Transition.StateBefore, out[i].Transition.StateAfter);
		}
		l->ResourceBarrier(4, out);
		l->ResolveQueryData(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, g.readback.Get(), slot * 2 * sizeof(uint64_t));
		if (!Check(l->Close(), "command list Close")) { Fail("command list (above)."); return; }

		if (!Check(g.queue->Wait(g.in12.Get(), ready), "queue Wait")) { Fail("fence (above)."); return; }
		ID3D12CommandList* lists[] = { l };
		g.queue->ExecuteCommandLists(1, lists);
		uint64_t done = ++g.outValue;
		if (!Check(g.queue->Signal(g.out12.Get(), done), "queue Signal")) { Fail("fence (above)."); return; }
		g.allocFence[slot] = done;
		g.slotTimed[slot] = true;
		g.submits++;

		if (!Check(g.ctx->Wait(g.out11.Get(), done), "D3D11 Wait")) { Fail("fence (above)."); return; }
		TimingMark(4);
		if (rc != FFX_API_RETURN_OK)
		{
			Log("ffxDispatch failed: %u (frame %llu).", rc, (unsigned long long)g.stats.frames);
			CheckRemoved();
			if (deviceLost || ++g.errors >= 10) Fail(deviceLost ? "device lost." : "ten failed dispatches.");
			return;
		}
		if (!(fd.direct & DirectOutput)) g.ctx->CopyResource((ID3D11Resource*)fd.output, g.output.t11.Get());
		g.stats.frames++;
	}

	void Release()
	{
		if (!g.d12) return;
		if (!WaitIdle("release")) { Teardown("the queue was not idle at release"); return; }
		ReleaseShared();
		// Stop() in Upscaler sends this event instead of a frame with Fg=0.
		// Keep the XeFG swap chain alive across a camera change: the proxy keeps
		// presenting raw game frames through it while no interpolated frame is
		// pending, instead of tearing down and rebuilding it for every switch.
		if (g.xfg)
		{
			if (g.xfgEnabled && g.xess.setEnabled)
			{
				xefg_swapchain_result_t er = g.xess.setEnabled(g.xfg, 0);
				if (er != XEFG_SWAPCHAIN_RESULT_SUCCESS) Log("XeSS FG: xefgSwapChainSetEnabled(0) failed: %d.", (int)er);
			}
			g.xfgEnabled = false;
		}
		g.xfgPending = false;
		ResetXeFgState();
		Log("Bridge released its shared textures; XeSS FG swap chain kept for camera changes (device and FSR context kept).");
	}

	const int TCodes = 48;
	// Does nothing in this build. The calls stay cos stripping them out wasn't worth touching the render event for.
	void TimingMark(int) {}

	void __stdcall OnRenderEvent(int eventId, void* data)
	{
		__try
		{
			if (g.teardownDue) { g.teardownDue = false; Teardown("after an exception"); }
			if (eventId == 1 && data)
			{
				LARGE_INTEGER t0, t1, f;
				QueryPerformanceCounter(&t0);
				uint64_t before = g.stats.frames;
				made = false;
				TimingMark(1);
				// XeSS FG works without latency markers; OptiScaler only sets XeLL up for latency reduction.
				constexpr bool useXellMarkers = false;
				uint32_t xeMark = 0;
				if (useXellMarkers && g.xfg && g.xell && g.xess.xellSleep && g.xess.xellAddMarker)
				{
					xeMark = g.xfgFrameId + 1;
					g.xess.xellSleep(g.xell, xeMark);
					g.xess.xellAddMarker(g.xell, xeMark, XELL_SIMULATION_START);
					g.xess.xellAddMarker(g.xell, xeMark, XELL_SIMULATION_END);
					g.xess.xellAddMarker(g.xell, xeMark, XELL_RENDERSUBMIT_START);
				}
				Upscale(*(const FrameData*)data);
				if (xeMark && g.xell && g.xess.xellAddMarker) g.xess.xellAddMarker(g.xell, xeMark, XELL_RENDERSUBMIT_END);
				TimingMark(2);
				QueryPerformanceCounter(&t1);
				QueryPerformanceFrequency(&f);
				if (g.stats.frames != before && !made) Average(g.stats.cpuMs, (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
			}
			else if (eventId == 2) Release();
			else if (eventId == 3) g.stats.presented++;
			else if (eventId >= 100 && eventId < 100 + TCodes) TimingMark(eventId - 100);
			else if (eventId == 6)
			{
				if (!TryRegisterDxgiHost()) PresentEvent(eventId);
			}
			else if (eventId >= 4 && eventId <= 5) PresentEvent(eventId);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			DWORD code = GetExceptionCode();
			if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR || code == EXCEPTION_STACK_OVERFLOW) g.fatal = true;
			g.teardownDue = true;
			g.errors = 0;
			g.stats.failures++;
			g.failed = true;
			Log("FSR stopped: exception 0x%08X on the render thread%s.", (unsigned)code, g.fatal ? " (a memory fault: off until the game restarts)" : "");
		}
		Publish();
	}
}

void BridgeLog(const char* fmt, ...)
{
	char buf[1024];
	va_list a;
	va_start(a, fmt);
	vsnprintf(buf, sizeof buf, fmt, a);
	va_end(a);
	Log("%s", buf);
}

ID3D12CommandQueue* BridgeQueue() { return g.queue.Get(); }

bool FgPresentInner(IDXGISwapChain* sc, UINT sync, UINT flags, PresentFn original, HRESULT* hr);

bool FgPresent(IDXGISwapChain* sc, UINT sync, UINT flags, PresentFn original, HRESULT* hr)
{
	__try
	{
		return FgPresentInner(sc, sync, flags, original, hr);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		DWORD code = GetExceptionCode();
		if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR || code == EXCEPTION_STACK_OVERFLOW) g.fatal = true;
		g.teardownDue = true;
		g.stats.failures++;
		g.failed = true;
		Log("FSR stopped: exception 0x%08X in frame generation at present%s.", (unsigned)code, g.fatal ? " (a memory fault: off until the game restarts)" : "");
		return false;
	}
}

bool XeFgPresentInner(IDXGISwapChain* sc, UINT sync, UINT flags, PresentFn original, HRESULT* hr, HWND gameHwnd, bool directTarget)
{
	(void)original;
	if (!g.xfgPending) return false;
	if (g.failed || deviceLost) { g.xfgPending = false; return false; }
	g.xfgPending = false;
	if (!g.xess.loaded || g.xfgDisabled) { g.stats.fgSkipped++; return false; }
	LARGE_INTEGER entry, qf;
	QueryPerformanceCounter(&entry);
	QueryPerformanceFrequency(&qf);
	ComPtr<ID3D11Texture2D> bb;
	if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) { g.stats.fgSkipped++; return false; }
	D3D11_TEXTURE2D_DESC bd;
	bb->GetDesc(&bd);
	DXGI_FORMAT fmt = Typed(bd.Format);
	if (bd.Width != g.xfgPendingFd.displayW || bd.Height != g.xfgPendingFd.displayH) { g.stats.fgSkipped++; return false; }
	if (!g.motion.t12 || !g.depth.t12) { g.stats.fgSkipped++; return false; }
	bool wantHudless = g.xfgPendingFd.hudless != nullptr;
	if (wantHudless)
	{
		if (!g.hudless.t12 || g.hudless.w != bd.Width || g.hudless.h != bd.Height || g.hudless.fmt != fmt)
			MakeShared(g.hudless, bd.Width, bd.Height, fmt, false, "hudless", true, (int)bd.Format);
	}
	bool hudless = wantHudless && g.hudless.t12 && g.hudless.w == bd.Width && g.hudless.h == bd.Height && g.hudless.fmt == fmt;
	if (!hudless && !g.xfgNoHudlessLogged)
	{
		if (wantHudless)
			Log("XeSS FG: HUDless output does not match the game back buffer (%ux%u format %d; HUDless %ux%u format %d); interpolating the back buffer without UI separation.", bd.Width, bd.Height, (int)fmt, g.hudless.w, g.hudless.h, (int)g.hudless.fmt);
		else
			Log("XeSS FG: the game did not provide a HUDless frame; interpolating the back buffer without UI separation.");
		g.xfgNoHudlessLogged = true;
	}
	if (!EnsureShared(g.present, bb.Get(), false, "present colour", false)) { Fail("XeSS FG shared textures (above)."); return false; }
	if (!gameHwnd)
	{
		ComPtr<IDXGISwapChain1> sc1;
		if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1)))) sc1->GetHwnd(&gameHwnd);
	}
	if (!gameHwnd) { g.stats.fgSkipped++; return false; }
	if (!EnsureXeFg(g.xfgPendingFd, sc, bb.Get(), gameHwnd, directTarget ? gameHwnd : nullptr)) { g.stats.fgSkipped++; return false; }
	PositionXeFgOverlay();
	if (!g.xfgPresentLogged)
	{
		BOOL fullscreen = FALSE;
		HRESULT fsh = sc->GetFullscreenState(&fullscreen, nullptr);
		BridgeLog("XeSS FG: first present %ux%u format %d, game swapchain fullscreen=%d (hr 0x%08X), sync=%u flags=0x%X, target=%p owner=%p direct=%d.",
			bd.Width, bd.Height, (int)fmt, (int)fullscreen, (unsigned)fsh, sync, flags, g.xfgTarget, g.xfgOwner, directTarget ? 1 : 0);
		g.xfgPresentLogged = true;
	}
	int slot = (int)(g.submits % Slots);
	if (!WaitOut(g.allocFence[slot], FrameWaitMs, "XeSS FG command allocator reuse")) { Fail("the GPU stopped making progress (above)."); return false; }
	ReadTimestamps(slot);
	ID3D12GraphicsCommandList* l = g.list[slot].Get();
	if (!Check(g.alloc[slot]->Reset(), "XeSS FG command allocator Reset") || !Check(l->Reset(g.alloc[slot].Get(), nullptr), "XeSS FG command list Reset")) { Fail("XeSS FG command list (above)."); return false; }

	g.ctx->CopyResource(g.present.t11.Get(), bb.Get());
	uint64_t ready = ++g.inValue;
	if (!Check(g.ctx->Signal(g.in11.Get(), ready), "D3D11 Signal (XeSS FG)")) { l->Close(); Fail("fence (above)."); return false; }
	g.ctx->Flush();

	ComPtr<ID3D12Resource> xfgBB;
	const UINT xfgIndex = g.xfgSc->GetCurrentBackBufferIndex();
	if (xfgIndex < 32 && (g.xfgSeenIndexMask & (1u << xfgIndex)) == 0)
	{
		g.xfgSeenIndexMask |= 1u << xfgIndex;
		Log("XeSS FG: presenting into proxy back buffer index %u (seen mask 0x%X).", xfgIndex, g.xfgSeenIndexMask);
	}
	if (FAILED(g.xfgSc->GetBuffer(xfgIndex, IID_PPV_ARGS(&xfgBB))) || !xfgBB) { l->Close(); if (++g.fgErrors <= 3) Log("XeSS FG: the proxy back buffer %u could not be obtained.", xfgIndex); g.stats.fgSkipped++; return false; }

	D3D12_RESOURCE_BARRIER in[4], back[4], bbIn, bbOut;
	int nIn = 0, nBack = 0;
	if (hudless) Barrier(g.hudless.t12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, in[nIn++]);
	Barrier(g.motion.t12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, in[nIn++]);
	Barrier(g.depth.t12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, in[nIn++]);
	Barrier(g.present.t12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE, in[nIn++]);
	Barrier(xfgBB.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST, bbIn);
	l->ResourceBarrier(nIn, in);
	l->ResourceBarrier(1, &bbIn);
	l->CopyResource(xfgBB.Get(), g.present.t12.Get());
	Barrier(xfgBB.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT, bbOut);
	l->ResourceBarrier(1, &bbOut);

	uint32_t frameId = g.xfgFrameId;
	auto tag = [&](xefg_swapchain_resource_type_t type, const Shared& s) -> xefg_swapchain_result_t
	{
		xefg_swapchain_d3d12_resource_data_t rd = {};
		rd.type = type;
		rd.validity = XEFG_SWAPCHAIN_RV_ONLY_NOW;
		rd.resourceBase = { 0, 0 };
		rd.resourceSize = { s.w, s.h };
		rd.pResource = s.t12.Get();
		rd.incomingState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		return g.xess.tagFrameResource(g.xfg, l, frameId, &rd);
	};
	xefg_swapchain_result_t tr = XEFG_SWAPCHAIN_RESULT_SUCCESS;
	if (hudless) tr = tag(XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, g.hudless);
	if (tr == XEFG_SWAPCHAIN_RESULT_SUCCESS) tr = tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, g.motion);
	if (tr == XEFG_SWAPCHAIN_RESULT_SUCCESS) tr = tag(XEFG_SWAPCHAIN_RES_DEPTH, g.depth);
	if (tr != XEFG_SWAPCHAIN_RESULT_SUCCESS)
	{
		if (++g.fgErrors <= 3) Log("XeSS FG: TagFrameResource failed: %d (frame %u).", (int)tr, frameId);
		g.stats.fgLastResult = (int32_t)tr;
	}
	if (hudless) Barrier(g.hudless.t12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, back[nBack++]);
	Barrier(g.motion.t12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, back[nBack++]);
	Barrier(g.depth.t12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON, back[nBack++]);
	Barrier(g.present.t12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON, back[nBack++]);
	l->ResourceBarrier(nBack, back);

	xefg_swapchain_frame_constant_data_t cc = {};
	memcpy(cc.viewMatrix, g.xfgPendingFd.viewMatrix, sizeof cc.viewMatrix);
	memcpy(cc.projectionMatrix, g.xfgPendingFd.projectionMatrix, sizeof cc.projectionMatrix);
	cc.jitterOffsetX = g.xfgPendingFd.jitterX;
	cc.jitterOffsetY = g.xfgPendingFd.jitterY;
	cc.motionVectorScaleX = g.xfgPendingFd.mvScaleX;
	cc.motionVectorScaleY = g.xfgPendingFd.mvScaleY;
	cc.resetHistory = g.xfgPendingFd.reset != 0 ? 1u : 0u;
	cc.frameRenderTime = g.xfgPendingFd.frameTimeMs;
	xefg_swapchain_result_t cr = g.xess.tagFrameConstants(g.xfg, frameId, &cc);
	if (cr != XEFG_SWAPCHAIN_RESULT_SUCCESS && ++g.fgErrors <= 3) Log("XeSS FG: TagFrameConstants failed: %d (frame %u).", (int)cr, frameId);

	if (!Check(l->Close(), "XeSS FG command list Close")) { Fail("XeSS FG command list (above)."); return false; }
	if (!Check(g.queue->Wait(g.in12.Get(), ready), "queue Wait (XeSS FG)")) { Fail("fence (above)."); return false; }
	ID3D12CommandList* lists[] = { l };
	g.queue->ExecuteCommandLists(1, lists);
	uint64_t done = ++g.outValue;
	if (!Check(g.queue->Signal(g.out12.Get(), done), "queue Signal (XeSS FG)")) { Fail("fence (above)."); return false; }
	g.allocFence[slot] = done;
	g.slotTimed[slot] = false;
	g.slotFg[slot] = false;
	g.submits++;

	bool useXellMarkers = false;
	if (useXellMarkers && g.xell && g.xess.xellAddMarker) g.xess.xellAddMarker(g.xell, frameId, XELL_PRESENT_START);
	xefg_swapchain_result_t pr = g.xess.setPresentId(g.xfg, frameId);
	if (pr != XEFG_SWAPCHAIN_RESULT_SUCCESS && ++g.fgErrors <= 3) Log("XeSS FG: SetPresentId failed: %d (frame %u).", (int)pr, frameId);
	// The XeFG proxy swap chain is created without ALLOW_TEARING; forwarding
	// that flag from the game's swap chain makes DXGI reject the Present.
	*hr = g.xfgSc->Present(sync, flags & ~(DXGI_PRESENT_TEST | DXGI_PRESENT_ALLOW_TEARING));
	if (FAILED(*hr)) { if (++g.fgErrors <= 3) Log("XeSS FG: proxy Present failed: 0x%08X (frame %u).", (unsigned)*hr, frameId); g.stats.fgSkipped++; return false; }
	if (useXellMarkers && g.xell && g.xess.xellAddMarker) g.xess.xellAddMarker(g.xell, frameId, XELL_PRESENT_END);

	xefg_swapchain_present_status_t st = {};
	if (g.xess.getLastPresentStatus(g.xfg, &st) == XEFG_SWAPCHAIN_RESULT_SUCCESS)
	{
		g.stats.fgLastResult = (int32_t)st.frameGenResult;
		if (st.framesPresented > 1) g.stats.fgGenerated += st.framesPresented - 1;
		g.stats.fgReal++;
		if (!g.xfgShown)
		{
			g.xfgShown = true;
			Log("XeSS FG on: %u frames presented for frame %u, result %d, enabled %u.", st.framesPresented, frameId, (int)st.frameGenResult, st.isFrameGenEnabled);
		}
		if ((g.stats.fgReal % 120) == 0)
			Log("XeSS FG stats: %llu real, %llu generated, %llu skipped; last result %d; frame %u presented %u.", (unsigned long long)g.stats.fgReal, (unsigned long long)g.stats.fgGenerated, (unsigned long long)g.stats.fgSkipped, (int)st.frameGenResult, frameId, st.framesPresented);
	}
	else { g.stats.fgGenerated++; g.stats.fgReal++; }
	LARGE_INTEGER t1;
	QueryPerformanceCounter(&t1);
	Average(g.stats.fgHookMs, (t1.QuadPart - entry.QuadPart) * 1000.0 / qf.QuadPart);
	Publish();
	return true;
}

bool XeFgPresentRaw(IDXGISwapChain* sc, UINT sync, UINT flags, HRESULT* hr)
{
	if (!sc || !hr || !g.xfg || !g.xfgSc || g.failed || deviceLost || g.xfgDisabled) return false;
	ComPtr<ID3D11Texture2D> bb;
	if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return false;
	D3D11_TEXTURE2D_DESC bd;
	bb->GetDesc(&bd);
	if (bd.Width != g.xfgW || bd.Height != g.xfgH || Typed(bd.Format) != g.xfgFmt) return false;
	if (g.xfgEnabled)
	{
		if (g.xess.setEnabled)
		{
			xefg_swapchain_result_t er = g.xess.setEnabled(g.xfg, 0);
			if (er != XEFG_SWAPCHAIN_RESULT_SUCCESS) Log("XeSS FG: xefgSwapChainSetEnabled(0) for raw present failed: %d.", (int)er);
		}
		g.xfgEnabled = false;
	}
	if (!EnsureShared(g.present, bb.Get(), false, "present colour", false)) return false;
	int slot = (int)(g.submits % Slots);
	if (!WaitOut(g.allocFence[slot], FrameWaitMs, "XeSS FG raw allocator reuse")) return false;
	ID3D12GraphicsCommandList* l = g.list[slot].Get();
	if (!Check(g.alloc[slot]->Reset(), "XeSS FG raw allocator Reset") || !Check(l->Reset(g.alloc[slot].Get(), nullptr), "XeSS FG raw command list Reset")) return false;
	g.ctx->CopyResource(g.present.t11.Get(), bb.Get());
	uint64_t ready = ++g.inValue;
	if (!Check(g.ctx->Signal(g.in11.Get(), ready), "D3D11 Signal (XeSS FG raw)")) { l->Close(); return false; }
	g.ctx->Flush();
	ComPtr<ID3D12Resource> xfgBB;
	const UINT xfgIndex = g.xfgSc->GetCurrentBackBufferIndex();
	if (FAILED(g.xfgSc->GetBuffer(xfgIndex, IID_PPV_ARGS(&xfgBB))) || !xfgBB) { l->Close(); return false; }
	D3D12_RESOURCE_BARRIER in[2], back[2];
	Barrier(g.present.t12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE, in[0]);
	Barrier(xfgBB.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST, in[1]);
	l->ResourceBarrier(2, in);
	l->CopyResource(xfgBB.Get(), g.present.t12.Get());
	Barrier(xfgBB.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT, back[0]);
	Barrier(g.present.t12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON, back[1]);
	l->ResourceBarrier(2, back);
	if (!Check(l->Close(), "XeSS FG raw command list Close")) return false;
	if (!Check(g.queue->Wait(g.in12.Get(), ready), "queue Wait (XeSS FG raw)")) return false;
	ID3D12CommandList* lists[] = { l };
	g.queue->ExecuteCommandLists(1, lists);
	uint64_t done = ++g.outValue;
	if (!Check(g.queue->Signal(g.out12.Get(), done), "queue Signal (XeSS FG raw)")) return false;
	g.allocFence[slot] = done;
	g.slotTimed[slot] = false;
	g.slotFg[slot] = false;
	g.submits++;
	*hr = g.xfgSc->Present(sync, flags & ~(DXGI_PRESENT_TEST | DXGI_PRESENT_ALLOW_TEARING));
	if (FAILED(*hr)) { Log("XeSS FG: raw proxy Present failed: 0x%08X.", (unsigned)*hr); return false; }
	if (!g.xfgRawLogged)
	{
		g.xfgRawLogged = true;
		Log("XeSS FG: presenting game frames through the kept XeFG swap chain while no interpolated frame is pending.");
	}
	return true;
}

bool HostEnsureImpl(ID3D11Device* device, IDXGISwapChain* hidden, HWND gameHwnd, HWND hiddenHwnd, const DXGI_SWAP_CHAIN_DESC1* desc)
{
	(void)device;
	(void)hiddenHwnd;
	(void)desc;
	if (!hidden || !gameHwnd || !g.xfgPending) return false;
	ComPtr<ID3D11Texture2D> bb;
	if (FAILED(hidden->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return false;
	return EnsureXeFg(g.xfgPendingFd, hidden, bb.Get(), gameHwnd, gameHwnd);
}

BOOL WINAPI HostEnsure(void* user, ID3D11Device* device, IDXGISwapChain* hidden, HWND gameHwnd, HWND hiddenHwnd, const DXGI_SWAP_CHAIN_DESC1* desc)
{
	(void)user;
	__try
	{
		return HostEnsureImpl(device, hidden, gameHwnd, hiddenHwnd, desc) ? TRUE : FALSE;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		DWORD code = GetExceptionCode();
		if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR || code == EXCEPTION_STACK_OVERFLOW) g.fatal = true;
		g.teardownDue = true;
		g.stats.failures++;
		g.failed = true;
		Log("FSR stopped: exception 0x%08X in the DXGI proxy ensure callback%s.", (unsigned)code, g.fatal ? " (a memory fault: off until the game restarts)" : "");
		return FALSE;
	}
}

BOOL WINAPI HostPresent(void* user, IDXGISwapChain* hidden, UINT sync, UINT flags, HRESULT* outHr)
{
	(void)user;
	if (!hidden || !outHr) return FALSE;
	*outHr = S_OK;
	if (!g.xfgPending)
	{
		if (XeFgPresentRaw(hidden, sync, flags, outHr)) return TRUE;
		*outHr = S_FALSE;
		return TRUE;
	}
	__try
	{
		// The swap chain handed to us is the proxy's hidden D3D11 swap chain, so
		// its OutputWindow is the hidden proxy window, not the game's window.
		// EnsureXeFg cached the real game HWND when the host was ensured.
		HWND gameHwnd = g.xfgOwner;
		if (!gameHwnd)
		{
			DXGI_SWAP_CHAIN_DESC d = {};
			if (SUCCEEDED(hidden->GetDesc(&d))) gameHwnd = d.OutputWindow;
		}
		return XeFgPresentInner(hidden, sync, flags, nullptr, outHr, gameHwnd, true) ? TRUE : FALSE;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		DWORD code = GetExceptionCode();
		if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR || code == EXCEPTION_STACK_OVERFLOW) g.fatal = true;
		g.teardownDue = true;
		g.stats.failures++;
		g.failed = true;
		Log("FSR stopped: exception 0x%08X in the DXGI proxy present callback%s.", (unsigned)code, g.fatal ? " (a memory fault: off until the game restarts)" : "");
		return FALSE;
	}
}

void WINAPI HostResize(void* user, UINT width, UINT height, DXGI_FORMAT format)
{
	(void)user;
	(void)width;
	(void)height;
	(void)format;
	if (g.xfg || g.xell || g.xfgHwnd)
	{
		if (WaitIdle("XeSS FG host resize")) DestroyXeFg();
	}
	g.xfgPending = false;
	ResetXeFgState();
}

void WINAPI HostDestroy(void* user)
{
	(void)user;
	if (g.xfg || g.xell || g.xfgHwnd)
	{
		if (WaitIdle("XeSS FG host destroy")) DestroyXeFg();
	}
	g.xfgPending = false;
	ResetXeFgState();
}

uint32_t WINAPI HostState(void* user)
{
	(void)user;
	if (!g.xess.loaded || g.failed || deviceLost) return FSR4_DXGI_HOST_ERROR;
	if (g.xfgDisabled) return FSR4_DXGI_HOST_ERROR;
	if (!g.xfgPending) return FSR4_DXGI_HOST_IDLE;
	return FSR4_DXGI_HOST_READY;
}

bool TryRegisterDxgiHost()
{
	static bool registered = false;
	if (registered) return true;
	HMODULE mod = GetModuleHandleW(L"dxgi.dll");
	auto reg = mod ? (void (__stdcall *)(const FSR4DxgiHostCallbacks*))GetProcAddress(mod, "FSR4Dxgi_RegisterHost") : nullptr;
	if (!reg) return false;
	static FSR4DxgiHostCallbacks cb = {};
	cb.size = sizeof cb;
	cb.user = nullptr;
	cb.ensure = HostEnsure;
	cb.present = HostPresent;
	cb.resize = HostResize;
	cb.destroy = HostDestroy;
	cb.state = HostState;
	reg(&cb);
	registered = true;
	Log("DXGI swap-chain proxy host registered: ensure=%p present=%p resize=%p destroy=%p.", (void*)HostEnsure, (void*)HostPresent, (void*)HostResize, (void*)HostDestroy);
	return true;
}

bool FgPresentInner(IDXGISwapChain* sc, UINT sync, UINT flags, PresentFn original, HRESULT* hr)
{
	if (g.xfgPending) return XeFgPresentInner(sc, sync, flags, original, hr, nullptr, false);
	if (!g.fg || !g.fgPending || g.failed || deviceLost) return false;
	g.fgPending = false;
	LARGE_INTEGER entry, qf;
	QueryPerformanceCounter(&entry);
	QueryPerformanceFrequency(&qf);
	if (g.fgLastEntry)
	{
		double dt = (double)(entry.QuadPart - g.fgLastEntry);
		if (dt > 0 && dt < qf.QuadPart) g.fgIntervalTicks = g.fgIntervalTicks == 0 ? dt : g.fgIntervalTicks + (dt - g.fgIntervalTicks) / 8.0;
	}
	g.fgLastEntry = entry.QuadPart;
	g.stats.fgIntervalMs = (float)(g.fgIntervalTicks * 1000.0 / qf.QuadPart);
	if (g.fgRefreshFrames++ % 600 == 0)
	{
		ComPtr<IDXGISwapChain1> sc1;
		HWND hwnd = nullptr;
		if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1)))) sc1->GetHwnd(&hwnd);
		MONITORINFOEXW mi = {};
		mi.cbSize = sizeof mi;
		DEVMODEW dm = {};
		dm.dmSize = sizeof dm;
		if (hwnd && GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
			g.stats.fgRefreshHz = (float)dm.dmDisplayFrequency;
	}
	double refreshMs = g.stats.fgRefreshHz > 1 ? 1000.0 / g.stats.fgRefreshHz : 0.0;
	double intervalMs = g.fgIntervalTicks * 1000.0 / qf.QuadPart;
	if (refreshMs > 0 && intervalMs > 0 && intervalMs < 2.0 * refreshMs * 0.98)
	{
		g.stats.fgNotNeeded++;
		g.fgHavePrevious = false;
		return false;
	}

	ComPtr<ID3D11Texture2D> bb;
	if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) { g.stats.fgSkipped++; return false; }
	D3D11_TEXTURE2D_DESC bd;
	bb->GetDesc(&bd);
	if (bd.Width != g.fgDisplayW || bd.Height != g.fgDisplayH) { g.stats.fgSkipped++; return false; }
	bool showGenerated = !g.fgPendingReset && g.fgHavePrevious;
	bool ok = EnsureShared(g.present, bb.Get(), false, "present colour", false) && EnsureShared(g.gen, bb.Get(), true, "generated frame", false);
	if (!ok) { Fail("FG shared textures (above)."); return false; }

	int slot = (int)(g.submits % Slots);
	if (!WaitOut(g.allocFence[slot], FrameWaitMs, "FG command allocator reuse")) { Fail("the GPU stopped making progress (above)."); return false; }
	ReadTimestamps(slot);
	ID3D12GraphicsCommandList* l = g.list[slot].Get();
	if (!Check(g.alloc[slot]->Reset(), "FG command allocator Reset") || !Check(l->Reset(g.alloc[slot].Get(), nullptr), "FG command list Reset")) { Fail("FG command list (above)."); return false; }

	g.ctx->CopyResource(g.present.t11.Get(), bb.Get());
	bool hud = g.fgPendingHud && g.hudless.t11;
	uint64_t ready = ++g.inValue;
	if (!Check(g.ctx->Signal(g.in11.Get(), ready), "D3D11 Signal (FG)")) { l->Close(); Fail("fence (above)."); return false; }
	g.ctx->Flush();

	D3D12_RESOURCE_BARRIER in[3], out[3];
	int nb = hud ? 3 : 2;
	Barrier(g.present.t12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, in[0]);
	Barrier(g.gen.t12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, in[1]);
	bool flip = hud && EnsureFlip();
	if (hud) Barrier(g.hudless.t12.Get(), D3D12_RESOURCE_STATE_COMMON, flip ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE, in[2]);
	l->ResourceBarrier(nb, in);
	if (hud && flip)
	{
		D3D12_RESOURCE_BARRIER hb;
		if (g.hudUpState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) { Barrier(g.hudUp.Get(), g.hudUpState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, hb); l->ResourceBarrier(1, &hb); }
		D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.flipHeap->GetCPUDescriptorHandleForHeapStart();
		D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.flipHeap->GetGPUDescriptorHandleForHeapStart();
		cpu.ptr += (SIZE_T)slot * 2 * g.flipInc;
		gpu.ptr += (UINT64)slot * 2 * g.flipInc;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
		sv.Format = g.hudless.fmt;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Texture2D.MipLevels = 1;
		g.d12->CreateShaderResourceView(g.hudless.t12.Get(), &sv, cpu);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {};
		uv.Format = g.hudless.fmt;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		D3D12_CPU_DESCRIPTOR_HANDLE cpuUav = cpu;
		cpuUav.ptr += g.flipInc;
		g.d12->CreateUnorderedAccessView(g.hudUp.Get(), nullptr, &uv, cpuUav);
		ID3D12DescriptorHeap* heaps[] = { g.flipHeap.Get() };
		l->SetDescriptorHeaps(1, heaps);
		l->SetComputeRootSignature(g.flipRs.Get());
		l->SetPipelineState(g.flipPso.Get());
		l->SetComputeRootDescriptorTable(0, gpu);
		l->Dispatch((g.hudUpW + 7) / 8, (g.hudUpH + 7) / 8, 1);
		Barrier(g.hudUp.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, hb);
		l->ResourceBarrier(1, &hb);
		g.hudUpState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		g.flipDispatches++;
	}
	else if (hud)
	{
		D3D12_RESOURCE_BARRIER hb;
		if (g.hudUpState != D3D12_RESOURCE_STATE_COPY_DEST) { Barrier(g.hudUp.Get(), g.hudUpState, D3D12_RESOURCE_STATE_COPY_DEST, hb); l->ResourceBarrier(1, &hb); }
		D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
		dst.pResource = g.hudUp.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.pResource = g.hudless.t12.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		for (UINT y = 0; y < g.hudUpH; y++)
		{
			D3D12_BOX box = { 0, y, 0, g.hudUpW, y + 1, 1 };
			l->CopyTextureRegion(&dst, 0, g.hudUpH - 1 - y, 0, &src, &box);
		}
		Barrier(g.hudUp.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, hb);
		l->ResourceBarrier(1, &hb);
		g.hudUpState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		g.flipRowCopies++;
	}
	ffxDispatchDescFrameGeneration d = {};
	d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
	d.commandList = l;
	d.presentColor = ffxApiGetResourceDX12(g.present.t12.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
	d.outputs[0] = ffxApiGetResourceDX12(g.gen.t12.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
	d.numGeneratedFrames = 1;
	d.reset = g.fgPendingReset || !g.fgHavePrevious;
	d.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
	d.minMaxLuminance[0] = 0.0f;
	d.minMaxLuminance[1] = 1.0f;
	d.generationRect = { 0, 0, (int32_t)g.fgDisplayW, (int32_t)g.fgDisplayH };
	d.frameID = g.fgFrameId;
	l->EndQuery(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
	ffxReturnCode_t rc = g.fx.Dispatch(&g.fg, &d.header);
	l->EndQuery(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
	g.stats.fgLastResult = (int32_t)rc;
	for (int i = 0; i < nb; i++) { out[i] = in[i]; std::swap(out[i].Transition.StateBefore, out[i].Transition.StateAfter); }
	l->ResourceBarrier(nb, out);
	l->ResolveQueryData(g.timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, g.readback.Get(), slot * 2 * sizeof(uint64_t));
	if (!Check(l->Close(), "FG command list Close")) { Fail("FG command list (above)."); return false; }
	if (!Check(g.queue->Wait(g.in12.Get(), ready), "queue Wait (FG)")) { Fail("fence (above)."); return false; }
	ID3D12CommandList* lists[] = { l };
	g.queue->ExecuteCommandLists(1, lists);
	uint64_t done = ++g.outValue;
	if (!Check(g.queue->Signal(g.out12.Get(), done), "queue Signal (FG)")) { Fail("fence (above)."); return false; }
	g.allocFence[slot] = done;
	g.slotTimed[slot] = true;
	g.slotFg[slot] = true;
	g.submits++;
	if (!Check(g.ctx->Wait(g.out11.Get(), done), "D3D11 Wait (FG)")) { Fail("fence (above)."); return false; }
	if (rc != FFX_API_RETURN_OK)
	{
		if (++g.fgErrors <= 3) Log("FG dispatch failed: %u (frame %llu).", rc, (unsigned long long)g.fgFrameId);
		g.stats.fgSkipped++;
		g.fgHavePrevious = false;
		CheckRemoved();
		return false;
	}
	g.fgHavePrevious = !g.fgPendingReset;
	if (!showGenerated) { g.stats.fgSkipped++; return false; }

	g.ctx->CopyResource(bb.Get(), g.gen.t11.Get());
	*hr = original(sc, sync, flags);
	g.stats.fgGenerated++;
	if (hud) g.stats.fgHudless++;
	LARGE_INTEGER t1;
	QueryPerformanceCounter(&t1);
	double half = intervalMs * 0.5;
	if (half > 0 && (sync == 0 || refreshMs == 0 || half > refreshMs)) Pace(entry.QuadPart, half);
	LARGE_INTEGER t2;
	QueryPerformanceCounter(&t2);
	Average(g.stats.fgPaceMs, (t2.QuadPart - t1.QuadPart) * 1000.0 / qf.QuadPart);
	ComPtr<ID3D11Texture2D> bb2;
	if (SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&bb2))) && bb2)
	{
		g.ctx->CopyResource(bb2.Get(), g.present.t11.Get());
		*hr = original(sc, sync, flags);
		g.stats.fgReal++;
	}
	LARGE_INTEGER t3;
	QueryPerformanceCounter(&t3);
	Average(g.stats.fgHookMs, (t3.QuadPart - entry.QuadPart) * 1000.0 / qf.QuadPart);
	Publish();
	return true;
}

EXPORT int FSR4_Load(const wchar_t* dir)
{
	if (g.loaded) return 1;
	std::wstring d(dir);
	if (!d.empty() && d.back() != L'\\') d += L'\\';
	g.upscalerDll = LoadLibraryExW((d + L"amd_fidelityfx_upscaler_dx12.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!g.upscalerDll) { Log("Could not load amd_fidelityfx_upscaler_dx12.dll: error %lu.", GetLastError()); return 0; }
	g.fgDll = LoadLibraryExW((d + L"amd_fidelityfx_framegeneration_dx12.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!g.fgDll) Log("Could not load amd_fidelityfx_framegeneration_dx12.dll: error %lu (frame generation unavailable).", GetLastError());
	timeBeginPeriod(1);
	g.loaderDll = LoadLibraryExW((d + L"amd_fidelityfx_loader_dx12.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!g.loaderDll) { Log("Could not load amd_fidelityfx_loader_dx12.dll: error %lu.", GetLastError()); return 0; }
	ffxLoadFunctions(&g.fx, g.loaderDll);
	if (!g.fx.CreateContext || !g.fx.Dispatch || !g.fx.Query || !g.fx.DestroyContext) { Log("The FSR loader lacks its entry points."); return 0; }
	if (!LoadXessApi(d)) Log("XeSS frame generation is unavailable (above).");
	g.loaded = true;
	return 1;
}

EXPORT void* FSR4_GetRenderEventFunc() { return (void*)&OnRenderEvent; }

EXPORT int FSR4_PollLog(char* buf, int cap)
{
	std::lock_guard<std::mutex> l(g_logLock);
	if (cap <= 0) return 0;
	if (g_log.empty())
	{
		if (g_logDropped == g_logDroppedReported) return 0;
		int n = snprintf(buf, cap, "(%llu bridge log lines lost: the log was not read in time.)", (unsigned long long)(g_logDropped - g_logDroppedReported));
		g_logDroppedReported = g_logDropped;
		return n < 0 ? 0 : min(n, cap - 1);
	}
	int n = (int)min((size_t)(cap - 1), g_log.front().size());
	memcpy(buf, g_log.front().data(), n);
	buf[n] = 0;
	g_log.pop_front();
	return n;
}

EXPORT void FSR4_GetStats(Stats* out)
{
	if (!out) return;
	{
		std::lock_guard<std::mutex> l(g_statsLock);
		*out = g_published;
	}
	out->failed = g.failed ? 1 : 0;
	std::lock_guard<std::mutex> l(g_logLock);
	out->logDropped = g_logDropped;
}

EXPORT int FSR4_LayoutField(int which, int i, const char** name, uint32_t* offset)
{
	if (!name || !offset || which < 0 || which > 1) return 0;
	const LayoutField* f = which == 0 ? kFrameFields : kStatsFields;
	int n = which == 0 ? (int)(sizeof kFrameFields / sizeof *kFrameFields) : (int)(sizeof kStatsFields / sizeof *kStatsFields);
	if (i == -1) { *name = which == 0 ? "FrameData" : "Stats"; *offset = which == 0 ? (uint32_t)sizeof(FrameData) : (uint32_t)sizeof(Stats); return 1; }
	if (i < 0 || i >= n) return 0;
	*name = f[i].name;
	*offset = f[i].offset;
	return 1;
}

EXPORT int FSR4_Failed() { return g.fatal ? 2 : g.failed ? 1 : 0; }
EXPORT int FSR4_HasDxgiHost()
{
	HMODULE mod = GetModuleHandleW(L"dxgi.dll");
	return (mod && GetProcAddress(mod, "FSR4Dxgi_RegisterHost")) ? 1 : 0;
}

EXPORT int FSR4_ExposureWanted() { return g.exposureRequired ? 1 : 0; }

EXPORT uint64_t FSR4_GetViews(void** color, void** motion, void** output)
{
	std::lock_guard<std::mutex> l(g_viewLock);
	*color = g.color.srv.Get(); *motion = g.motion.srv.Get(); *output = g.output.srv.Get();
	return *color && *motion && *output ? g_viewGen : 0;
}

EXPORT uint64_t FSR4_GetHudlessView(void** hudless)
{
	std::lock_guard<std::mutex> l(g_viewLock);
	*hudless = g.hudless.srv.Get();
	return *hudless ? g_viewGen : 0;
}

EXPORT void FSR4_ViewsInUse(uint64_t gen)
{
	std::lock_guard<std::mutex> l(g_viewLock);
	g_viewTicks++;
	for (size_t i = 0; i < g_retired.size();)
	{
		Retired& r = g_retired[i];
		if (gen != 0 && r.gen >= gen) { r.unusedSince = 0; i++; continue; }
		if (!r.unusedSince) r.unusedSince = g_viewTicks;
		if (g_viewTicks - r.unusedSince >= 3) g_retired.erase(g_retired.begin() + i);
		else i++;
	}
}

EXPORT void FSR4_ClearFailure() { if (!g.fatal) g.failed = false; }
