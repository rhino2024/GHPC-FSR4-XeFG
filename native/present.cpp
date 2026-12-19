#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

void BridgeLog(const char* fmt, ...);
ID3D12CommandQueue* BridgeQueue();
typedef HRESULT(STDMETHODCALLTYPE* PresentFn)(IDXGISwapChain*, UINT, UINT);
bool FgPresent(IDXGISwapChain* sc, UINT sync, UINT flags, PresentFn original, HRESULT* hr);

namespace
{
	typedef HRESULT(STDMETHODCALLTYPE* Present1Fn)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

	PresentFn g_present = nullptr;
	Present1Fn g_present1 = nullptr;
	PresentFn g_cleanPresent = nullptr;
	Present1Fn g_cleanPresent1 = nullptr;
	std::atomic<void*> g_anchor{ nullptr };
	bool g_hooked = false, g_tried = false;
	DWORD g_renderThread = 0;
	std::atomic<uint64_t> g_presents{ 0 };
	bool g_inHook = false;

	const char* EffectName(DXGI_SWAP_EFFECT e)
	{
		switch (e)
		{
		case DXGI_SWAP_EFFECT_DISCARD: return "DISCARD (bitblt)";
		case DXGI_SWAP_EFFECT_SEQUENTIAL: return "SEQUENTIAL (bitblt)";
		case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "FLIP_SEQUENTIAL";
		case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "FLIP_DISCARD";
		default: return "?";
		}
	}

	// The first instructions of dxgi.dll!Present and dxgi.dll!Present1 on Windows 10 build 19045.
	// Both run to an instruction boundary without touching RIP-relative data, so a clean copy of the
	// entry can run before jumping back past any inline hook (Steam's overlay hooks Present in place;
	// calling through that hook from inside our own Present hook calls right back into us and recurses).
	const unsigned char kPresentPrologue[] = {
		0x48,0x89,0x5C,0x24,0x10, 0x48,0x89,0x74,0x24,0x20, 0x55, 0x57, 0x41,0x56,
		0x48,0x8D,0x6C,0x24,0x90, 0x48,0x81,0xEC,0x70,0x01,0x00,0x00
	};
	const unsigned char kPresent1Prologue[] = {
		0x48,0x89,0x5C,0x24,0x10, 0x55, 0x56, 0x57, 0x41,0x56, 0x41,0x57,
		0x48,0x8D,0x6C,0x24,0xC9, 0x48,0x81,0xEC,0xA0,0x00,0x00,0x00
	};

	bool InDxgi(void* address)
	{
		HMODULE module = nullptr;
		if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)address, &module) || !module) return false;
		wchar_t path[MAX_PATH];
		DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
		if (!n || n >= MAX_PATH) return false;
		const wchar_t* name = path;
		for (const wchar_t* c = path; *c; ++c) if (*c == L'\\' || *c == L'/') name = c + 1;
		return _wcsicmp(name, L"dxgi.dll") == 0;
	}

	void* MakeTrampoline(void* target, const unsigned char* prologue, size_t n)
	{
		void* mem = VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if (!mem) { BridgeLog("Present hook: could not allocate a clean Present trampoline (error %lu).", GetLastError()); return nullptr; }
		unsigned char* p = (unsigned char*)mem;
		memcpy(p, prologue, n);
		p[n] = 0x48; p[n + 1] = 0xB8;                 // mov rax, target + n
		uintptr_t to = (uintptr_t)target + n;
		memcpy(p + n + 2, &to, sizeof to);
		p[n + 10] = 0xFF; p[n + 11] = 0xE0;           // jmp rax
		FlushInstructionCache(GetCurrentProcess(), p, n + 12);
		return p;
	}

	void BuildCleanOriginals()
	{
		if (g_present && InDxgi((void*)g_present))
			g_cleanPresent = (PresentFn)MakeTrampoline((void*)g_present, kPresentPrologue, sizeof kPresentPrologue);
		if (g_present1 && InDxgi((void*)g_present1))
			g_cleanPresent1 = (Present1Fn)MakeTrampoline((void*)g_present1, kPresent1Prologue, sizeof kPresent1Prologue);
		BridgeLog("Present hook: clean originals Present %p, Present1 %p (direct dxgi entry past overlay hooks).", g_cleanPresent, g_cleanPresent1);
	}

	HRESULT STDMETHODCALLTYPE PresentHook(IDXGISwapChain* sc, UINT sync, UINT flags)
	{
		HRESULT hr;
		bool ours = false;
		PresentFn original = g_cleanPresent ? g_cleanPresent : g_present;
		if (!g_inHook && GetCurrentThreadId() == g_renderThread)
		{
			g_inHook = true;
			ours = FgPresent(sc, sync, flags, original, &hr);
			g_inHook = false;
			g_presents++;
		}
		if (!ours) hr = original(sc, sync, flags);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE Present1Hook(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p)
	{
		HRESULT hr;
		bool ours = false;
		PresentFn original3 = g_cleanPresent ? g_cleanPresent : g_present;
		Present1Fn original = g_cleanPresent1 ? g_cleanPresent1 : g_present1;
		if (!g_inHook && GetCurrentThreadId() == g_renderThread)
		{
			g_inHook = true;
			ours = FgPresent(sc, sync, flags, original3, &hr);
			g_inHook = false;
			g_presents++;
		}
		if (!ours) hr = original(sc, sync, flags, p);
		return hr;
	}

	bool Patch(void** slot, void* hook, void** original)
	{
		DWORD was = 0;
		if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &was)) { BridgeLog("Present hook: VirtualProtect failed (error %lu).", GetLastError()); return false; }
		*original = *slot;
		*slot = hook;
		VirtualProtect(slot, sizeof(void*), was, &was);
		return true;
	}

	void Hook()
	{
		if (g_tried) return;
		g_tried = true;
		g_renderThread = GetCurrentThreadId();
		ID3D11Resource* any = (ID3D11Resource*)g_anchor.load();
		if (!any) { BridgeLog("Present hook: no anchor texture."); return; }
		ComPtr<ID3D11Device> dev;
		any->GetDevice(&dev);
		ComPtr<IDXGIDevice> xd;
		ComPtr<IDXGIAdapter> ad;
		ComPtr<IDXGIFactory2> factory;
		if (FAILED(dev.As(&xd)) || FAILED(xd->GetAdapter(&ad)) || FAILED(ad->GetParent(IID_PPV_ARGS(&factory)))) { BridgeLog("Present hook: no IDXGIFactory2 from the game's device."); return; }
		ComPtr<IDXGIFactory5> f5;
		BOOL tearing = FALSE;
		if (SUCCEEDED(factory.As(&f5))) f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing);
		WNDCLASSW wc = {};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"FSR4PresentHook";
		RegisterClassW(&wc);
		HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"FSR4 present hook", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
		if (!hwnd) { BridgeLog("Present hook: CreateWindowExW failed (error %lu).", GetLastError()); return; }
		DXGI_SWAP_CHAIN_DESC1 d = {};
		d.Width = 64; d.Height = 64;
		d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d.SampleDesc.Count = 1;
		d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		d.BufferCount = 2;
		d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		ComPtr<IDXGISwapChain1> dummy;
		HRESULT hr = factory->CreateSwapChainForHwnd(dev.Get(), hwnd, &d, nullptr, nullptr, &dummy);
		if (FAILED(hr))
		{
			d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
			d.BufferCount = 1;
			hr = factory->CreateSwapChainForHwnd(dev.Get(), hwnd, &d, nullptr, nullptr, &dummy);
		}
		if (FAILED(hr)) { BridgeLog("Present hook: dummy swap chain failed: 0x%08X.", (unsigned)hr); DestroyWindow(hwnd); return; }
		void** vt = *(void***)dummy.Get();
		bool ok = Patch(&vt[8], (void*)&PresentHook, (void**)&g_present) && Patch(&vt[22], (void*)&Present1Hook, (void**)&g_present1);
		g_hooked = ok;
		if (ok) BuildCleanOriginals();
		BridgeLog("Present hook: %s (dummy chain %s, vtable %p, Present %p, Present1 %p; tearing support %d; render thread %lu).",
			ok ? "Present and Present1 hooked through the vtable" : "hooking FAILED", EffectName(d.SwapEffect), (void*)vt, g_present, g_present1, tearing, g_renderThread);
		dummy.Reset();
		DestroyWindow(hwnd);
	}
}

void PresentEvent(int eventId)
{
	if (eventId == 6) Hook();
}

bool PresentHooked() { return g_hooked; }
uint64_t PresentsSeen() { return g_presents.load(); }

extern "C" __declspec(dllexport) void FSR4_HookPresent(void* texture) { g_anchor = texture; }
