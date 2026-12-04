// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.

#include <d3d9.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <utility>
#include <vector>

#include "imgui.h"
#include "backends/imgui_impl_win32.h"

#include "../../res/resource.h"
#include "../core/game.h"
#include "../core/ini.h"
#include "../core/patch.h"
#include "../core/plugin.h"
#include "../fixes/registry.h"
#include "../fixes/samp/material_font_cache.h"
#include "../profilers/profilers.h"
#include "menu.h"
#include "render_dx9.h"
#include "theme.h"
#include "ui.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

UiConfig g_ui;
FrameStats g_frames;
UiFonts g_fonts;
IDirect3DTexture9 *g_background;
int g_backgroundW, g_backgroundH;
bool g_captureKey;

static const DWORD kDevicePtr = 0xC97C28; // RwD3D9 device (what GTA calls)
static const DWORD kWindowPtr = 0xC97C1C; // RsGlobal.ps->window
static const int   kVtReset   = 16;
static const int   kVtPresent = 17;

enum { CURSOR_NONE = 0, CURSOR_LOCKCAMANDCONTROL = 2 };

typedef HRESULT(__stdcall *Reset_t)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
typedef HRESULT(__stdcall *Present_t)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);

// Per-vtable dispatch table owned strictly by the GTA main thread.
// Eliminates background-thread vtable patching races, freed-proxy UAF on unhook, and `this`-pointer
// mismatches when a late proxy (SA-MP / SAMPFUNCS / ENB / Arizona) wraps an already-hooked device.
struct HookedVt {
	void     **vt;
	Present_t  origPresent;
	Present_t  baseOrigPresent;     // first clean Present seen on this vtable (never overwritten by 3rd-party re-hook)
	Present_t  knownChainedPresent; // 3rd-party Present hook that already proved it chains into hkPresentOuter
	Reset_t    origReset;
	uint32_t   lastPresentCalls;    // incremented inside hkPresentOuter
	uint32_t   lastSeenCalls;       // snapshot observed by PollDeviceOnMainThread
	uint32_t   missedShowRaster;    // consecutive visible frames without hkPresentOuter
	bool       isReal;
};
static constexpr int kMaxHookedVts = 32;
static HookedVt g_vtTable[kMaxHookedVts];
static int g_vtCount;

static IDirect3DDevice9 *g_outerDevice;
static void **g_outerVt;
static HookedVt *g_outerEntry;
static uint32_t g_resetEpoch;
static bool g_realHooked, g_singleHook, g_realThrashing;
static IDirect3DDevice9 *g_realDevice;
static thread_local int g_presentDepth;
static thread_local bool g_frameDrawn, g_realSeen;
static bool g_useOuter;
static DWORD g_realResetWinStart;
static int g_realResetCount, g_pathLogCount;
static volatile DWORD g_lastFrameTick;
static bool g_hwThreadStarted;

static HWND g_window;
static WNDPROC g_prevProc;
static bool g_isUnicodeWnd;
static bool g_open;
static float g_openAnim;
static bool g_imgui, g_imguiFailed, g_overlayFaulted, g_cjkLoaded;
static thread_local const char *g_overlayStage = "idle";
static DWORD g_overlayExceptionCode, g_overlayExceptionEip, g_overlayExceptionAccess;
static void *g_overlayExceptionAddress, *g_overlayExceptionTarget;

static int CaptureOverlayException(EXCEPTION_POINTERS *info)
{
	if (info && info->ExceptionRecord) {
		g_overlayExceptionCode = info->ExceptionRecord->ExceptionCode;
		g_overlayExceptionAddress = info->ExceptionRecord->ExceptionAddress;
		if (info->ExceptionRecord->NumberParameters >= 2) {
			g_overlayExceptionAccess = (DWORD)info->ExceptionRecord->ExceptionInformation[0];
			g_overlayExceptionTarget = (void *)info->ExceptionRecord->ExceptionInformation[1];
		}
	}
	if (info && info->ContextRecord) g_overlayExceptionEip = info->ContextRecord->Eip;
	return EXCEPTION_EXECUTE_HANDLER;
}
static IDirect3DDevice9 *g_imguiDevice;
static int g_cursorMode = CURSOR_NONE;
static DWORD g_cursorAt;
static bool g_sampCursor;
static bool g_spLocked;
static bool g_spSaved;
static BYTE g_spOrig541DF5[5], g_spOrig53F417[5], g_spOrig53F41F[4], g_spOrig6194A0[1];

static void GreetInChat();
static void SetSingleplayerCursor(bool lock);

// ---------------------------------------------------------------- input

// Input reaches the menu before anything else in the game: a WH_GETMESSAGE hook sees every posted
// keyboard/mouse message as it leaves the queue, before SA-MP, SAMPFUNCS, MoonLoader or GTA get it
// (some of them subclass the window after us, so a WndProc alone let keys through: T opened the chat).
// While the menu is open such messages go to ImGui only and become WM_NULL for the game.
// Typed characters come from ToUnicodeEx on WM_KEYDOWN, not WM_CHAR: GTA's ANSI message loop turns
// Cyrillic into '?' when the system code page is not 1251.
static HHOOK g_msgHook;
static bool g_keyPollDown;
static DWORD g_lastKeyToggleAt;

static bool IsInput(UINT m)
{
	return (m >= WM_KEYFIRST && m <= WM_KEYLAST) || (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST);
}

static void TypeChars(WPARAM vk, LPARAM lp)
{
	BYTE keys[256];
	if (!GetKeyboardState(keys)) return;
	if ((keys[VK_CONTROL] & 0x80) && !(keys[VK_MENU] & 0x80)) return; // Ctrl+C/V/A are shortcuts
	wchar_t buf[8];
	int n = ToUnicodeEx((UINT)vk, (UINT)(lp >> 16) & 0xFF, keys, buf, 8, 4 /* keep dead-key state */, GetKeyboardLayout(0));
	for (int k = 0; k < n; k++)
		if (buf[k] >= 32 && buf[k] != 127) ImGui::GetIO().AddInputCharacterUTF16(buf[k]);
}

static bool IsOverlayAlive()
{
	if (g_overlayFaulted || g_imguiFailed) return false;
	DWORD last = g_lastFrameTick;
	return last != 0 && (GetTickCount() - last) < 1500;
}

// true: the message is the menu's
static bool MenuInput(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	if (g_ui.disableUi) {
		if (g_open) {
			g_open = false;
			if (g_spLocked) SetSingleplayerCursor(false);
		}
		return false;
	}
	if (!IsOverlayAlive()) {
		if (g_open) {
			g_open = false;
			if (g_spLocked) SetSingleplayerCursor(false);
		}
		if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && (int)wp == g_ui.key && !(lp & (1 << 29)) && !(lp & (1 << 30)))
			Log("Menu: key 0x%02X ignored (Present hook not receiving frames yet)", g_ui.key);
		return false;
	}
	if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
		if (g_open && g_captureKey) {
			if (wp != VK_ESCAPE) {
				g_ui.key = (int)wp;
				SaveUiConfig();
			}
			g_captureKey = false;
			return true;
		}
		// Ignore Alt+key combos (bit 29 = KF_ALTDOWN) so NVIDIA ShadowPlay Alt+F9/Alt+F10 never toggle our menu
		if ((int)wp == g_ui.key && !(lp & (1 << 29))) {
			if (!(lp & (1 << 30))) {
				DWORD now = GetTickCount();
				// Debounce against the Present() GetAsyncKeyState fallback: if poll already handled
				// this exact keystroke milliseconds earlier, do not immediately toggle the menu back!
				if (now - g_lastKeyToggleAt >= 150u) {
					g_open = !g_open;
					g_lastKeyToggleAt = now;
					Log("Menu: key 0x%02X, %s", g_ui.key, g_open ? "open" : "closed");
					if (g_imgui) ImGui::GetIO().ClearInputKeys(); // keys held across the switch are not stuck in the menu
				}
				g_keyPollDown = true;
			}
			return true;
		}
		if (g_open && wp == VK_ESCAPE) {
			g_open = false;
			if (g_imgui) ImGui::GetIO().ClearInputKeys();
			return true;
		}
	}
	if ((m == WM_KEYUP || m == WM_SYSKEYUP) && (int)wp == g_ui.key && !(lp & (1 << 29))) return true;
	// releases always reach the game: a key held while the menu opened would stay pressed for it
	if (m == WM_KEYUP || m == WM_SYSKEYUP) {
		if (g_open && g_imgui) ImGui_ImplWin32_WndProcHandler(w, m, wp, lp);
		return false;
	}
	if (!g_open || !IsInput(m)) return false;
	if (g_imgui) {
		if (m != WM_CHAR && m != WM_SYSCHAR && m != WM_DEADCHAR && m != WM_SYSDEADCHAR) ImGui_ImplWin32_WndProcHandler(w, m, wp, lp);
		if (m == WM_KEYDOWN && ImGui::GetIO().WantTextInput) TypeChars(wp, lp);
	}
	return true;
}

static LRESULT CALLBACK MsgHook(int code, WPARAM wp, LPARAM lp)
{
	MSG *msg = (MSG *)lp;
	if (code == HC_ACTION && wp == PM_REMOVE && g_window &&
	    (msg->hwnd == g_window || IsChild(g_window, msg->hwnd)) &&
	    MenuInput(msg->hwnd, msg->message, msg->wParam, msg->lParam))
		msg->message = WM_NULL;
	return CallNextHookEx(g_msgHook, code, wp, lp);
}

static void NotifyDeviceLost()
{
	RenderOnLostDevice();
	MaterialFontCachePurge();
}

static LRESULT CALLBACK WndProc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	// Prevent rapid Alt / Alt+Enter from trapping the game window in DefWindowProc's modal menu loop
	// (SC_KEYMENU with lp == 0 freezes rendering until Alt or Esc is pressed a second time).
	if (m == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_KEYMENU && lp == 0)
		return 0;
	// Release all D3DPOOL_DEFAULT resources (ImGui state blocks, cached material fonts) BEFORE
	// Alt+Enter / resize / display-mode transitions invoke IDirect3DDevice9::Reset(), even when a
	// third-party D3D9 proxy bypasses our hkReset hook.
	if (m == WM_SYSKEYDOWN && wp == VK_RETURN && (lp & (1 << 29))) {
		if (g_outerEntry) g_outerEntry->missedShowRaster = 0;
		if (GetCurrentThreadId() == g_mainThread)
			NotifyDeviceLost();
	}
	if (m == WM_ACTIVATEAPP) {
		if (g_outerEntry) g_outerEntry->missedShowRaster = 0;
		if (wp == FALSE) {
			if (GetCurrentThreadId() == g_mainThread)
				NotifyDeviceLost();
			if (g_imgui)
				ImGui::GetIO().ClearInputKeys();
		}
	} else if (m == WM_SIZE || m == WM_EXITSIZEMOVE || m == WM_DISPLAYCHANGE) {
		if (g_outerEntry) g_outerEntry->missedShowRaster = 0;
		if (GetCurrentThreadId() == g_mainThread)
			NotifyDeviceLost();
	}
	if (g_open && !g_sampCursor && m == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
		SetCursor(nullptr); // ImGui draws the cursor in singleplayer; avoid a duplicate OS cursor
		return TRUE;
	}
	if (IsInput(m)) {
		if (MenuInput(w, m, wp, lp)) return 0; // sent, not posted: the hook did not see it
	} else if (g_open && g_imgui) {
		ImGui_ImplWin32_WndProcHandler(w, m, wp, lp); // focus, keyboard layout, ...
	}
	return g_isUnicodeWnd ? CallWindowProcW(g_prevProc, w, m, wp, lp) : CallWindowProcA(g_prevProc, w, m, wp, lp);
}

static bool SetSampCursor(int mode)
{
	void **gameVar = (void **)SampAt(S_GAME);
	BYTE *setMode = SampAt(S_SET_CURSOR_MODE);
	if (!gameVar || !IsReadableRange(gameVar, sizeof(void *)) || !*gameVar || !setMode || !IsReadableRange(setMode, 4))
		return false;
	((void(__thiscall *)(void *, int, BOOL))setMode)(*gameVar, mode, mode == CURSOR_NONE);
	return true;
}

static void SetDiMouseAcquired(bool acquire)
{
	if (!IsGta10US() || !IsReadableRange((void *)0xC17054, sizeof(void *))) return;
	BYTE *psGlobal = *(BYTE **)0xC17054;
	if (!psGlobal || !IsReadableRange(psGlobal + 0x1C, sizeof(void *))) return;
	void *mouse = *(void **)(psGlobal + 0x1C);
	if (!mouse || !IsReadableRange(mouse, sizeof(void *))) return;
	void **vt = *(void ***)mouse;
	const int slot = acquire ? (0x1C / 4) : (0x20 / 4); // IDirectInputDevice8::Acquire / Unacquire
	if (!vt || !IsReadableRange(vt + slot, sizeof(void *)) || !vt[slot]) return;
	((HRESULT(__stdcall *)(void *))vt[slot])(mouse);
}

// Singleplayer / non-SA-MP cursor & input lock (mirrors SA-MP CGame::SetCursorMode on GTA SA 1.0 US,
// releases exclusive DirectInput mouse so Win32 cursor moves freely, and lets ImGui render the cursor
// reliably in both windowed and exclusive fullscreen / DXVK modes).
static void SetSingleplayerCursor(bool lock)
{
	if (lock == g_spLocked) return;
	if (!IsGta10US()) {
		g_spLocked = lock;
		return;
	}
	if (lock) {
		if (!g_spSaved) {
			if (!SafeReadBytes((void *)0x541DF5, g_spOrig541DF5, 5) ||
			    !SafeReadBytes((void *)0x53F417, g_spOrig53F417, 5) ||
			    !SafeReadBytes((void *)0x53F41F, g_spOrig53F41F, 4) ||
			    !SafeReadBytes((void *)0x6194A0, g_spOrig6194A0, 1))
				return;
			g_spSaved = true;
		}
		static const BYTE kNop5[5]  = { 0x90, 0x90, 0x90, 0x90, 0x90 };
		static const BYTE kSkip4[4] = { 0x33, 0xC0, 0x0F, 0x84 }; // xor eax, eax; jz ...
		static const BYTE kRet1[1]  = { 0xC3 };
		PatchBytes(0x541DF5, nullptr, kNop5, 5);
		PatchBytes(0x53F417, nullptr, kNop5, 5);
		PatchBytes(0x53F41F, nullptr, kSkip4, 4);
		PatchBytes(0x6194A0, nullptr, kRet1, 1);
		*(DWORD *)0xB73424 = 0;
		*(DWORD *)0xB73428 = 0;
		((void(__cdecl *)())0x541BD0)(); // CPad::ClearMouseHistory
		((void(__cdecl *)())0x541DD0)(); // CPad::UpdatePads helper
		SetDiMouseAcquired(false);
		ClipCursor(nullptr);
		g_spLocked = true;
	} else {
		if (g_spSaved) {
			PatchBytes(0x541DF5, nullptr, g_spOrig541DF5, 5);
			PatchBytes(0x53F417, nullptr, g_spOrig53F417, 5);
			PatchBytes(0x53F41F, nullptr, g_spOrig53F41F, 4);
			PatchBytes(0x6194A0, nullptr, g_spOrig6194A0, 1);
		}
		*(DWORD *)0xB73424 = 0;
		*(DWORD *)0xB73428 = 0;
		((void(__cdecl *)())0x541BD0)(); // CPad::ClearMouseHistory
		SetDiMouseAcquired(true);
		g_spLocked = false;
	}
}

// SA-MP resets the cursor itself (chat, dialogs): while the menu is open it is set again twice a second.
// In singleplayer (no SA-MP), fall back to SetSingleplayerCursor + ImGui software cursor.
static void UpdateCursor()
{
	const int want = g_open ? CURSOR_LOCKCAMANDCONTROL : CURSOR_NONE;
	if (want == CURSOR_NONE && g_cursorMode == CURSOR_NONE) return;
	DWORD now = GetTickCount();
	if (want != g_cursorMode || (want != CURSOR_NONE && now - g_cursorAt > 500)) {
		if (SetSampCursor(want)) {
			if (g_spLocked) SetSingleplayerCursor(false);
			g_sampCursor = true;
		} else {
			g_sampCursor = false;
			SetSingleplayerCursor(want != CURSOR_NONE);
			SetDiMouseAcquired(want == CURSOR_NONE);
			if (want != CURSOR_NONE) {
				ClipCursor(nullptr);
			}
		}
		g_cursorMode = want;
		g_cursorAt = now;
	}
}

// ---------------------------------------------------------------- hardware telemetry (CPU & 3D GPU)

static volatile LONG g_hwWanted; // 1 while menu or corner HUD is visible

static DWORD WINAPI HwMonitorThread(LPVOID)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

	// Optional PDH loader for exact Windows 10/11 3D GPU utilization (matches Task Manager; works on DXVK/Vulkan & D3D9)
	typedef PDH_STATUS(WINAPI *PdhOpenQueryW_t)(LPCWSTR, DWORD_PTR, PDH_HQUERY *);
	typedef PDH_STATUS(WINAPI *PdhAddEnglishCounterW_t)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER *);
	typedef PDH_STATUS(WINAPI *PdhCollectQueryData_t)(PDH_HQUERY);
	typedef PDH_STATUS(WINAPI *PdhGetFormattedCounterArrayW_t)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W);
	typedef PDH_STATUS(WINAPI *PdhCloseQuery_t)(PDH_HQUERY);

	HMODULE pdh = LoadLibraryA("pdh.dll");
	auto pOpen    = pdh ? (PdhOpenQueryW_t)GetProcAddress(pdh, "PdhOpenQueryW") : nullptr;
	auto pAdd     = pdh ? (PdhAddEnglishCounterW_t)GetProcAddress(pdh, "PdhAddEnglishCounterW") : nullptr;
	auto pCollect = pdh ? (PdhCollectQueryData_t)GetProcAddress(pdh, "PdhCollectQueryData") : nullptr;
	auto pArray   = pdh ? (PdhGetFormattedCounterArrayW_t)GetProcAddress(pdh, "PdhGetFormattedCounterArrayW") : nullptr;
	auto pClose   = pdh ? (PdhCloseQuery_t)GetProcAddress(pdh, "PdhCloseQuery") : nullptr;

	PDH_HQUERY hQuery = nullptr;
	PDH_HCOUNTER hGpu = nullptr;
	bool pdhReady = false;
	if (pOpen && pAdd && pCollect && pArray && pClose &&
	    pOpen(nullptr, 0, &hQuery) == ERROR_SUCCESS &&
	    pAdd(hQuery, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &hGpu) == ERROR_SUCCESS) {
		pCollect(hQuery);
		pdhReady = true;
	}

	auto to64 = [](const FILETIME &ft) -> ULONGLONG {
		return ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
	};
	ULONGLONG prevIdle = 0, prevKern = 0, prevUser = 0;
	FILETIME fi, fk, fu;
	if (GetSystemTimes(&fi, &fk, &fu)) {
		prevIdle = to64(fi);
		prevKern = to64(fk);
		prevUser = to64(fu);
	}

	std::vector<BYTE> buf;
	for (;;) {
		int period = g_ui.overlayRefreshMs;
		if (period < 200) period = 200;
		if (period > 1000) period = 1000;
		Sleep(period);

		if (!InterlockedCompareExchange(&g_hwWanted, 0, 0)) continue;

		if (GetSystemTimes(&fi, &fk, &fu)) {
			ULONGLONG id = to64(fi), kn = to64(fk), us = to64(fu);
			ULONGLONG dIdle = id - prevIdle;
			ULONGLONG dTot  = (kn - prevKern) + (us - prevUser);
			prevIdle = id; prevKern = kn; prevUser = us;
			if (dTot > 0) {
				double pct = (double)(dTot > dIdle ? dTot - dIdle : 0) * 100.0 / (double)dTot;
				if (pct < 0.0) pct = 0.0;
				if (pct > 100.0) pct = 100.0;
				g_frames.sysCpu = (float)pct;
			}
		}

		if (pdhReady && pCollect(hQuery) == ERROR_SUCCESS) {
			DWORD bufSz = 0, cnt = 0;
			PDH_STATUS st = pArray(hGpu, PDH_FMT_DOUBLE, &bufSz, &cnt, nullptr);
			if (st == (PDH_STATUS)PDH_MORE_DATA && bufSz > 0) {
				if (buf.size() < bufSz) buf.resize(bufSz);
				if (pArray(hGpu, PDH_FMT_DOUBLE, &bufSz, &cnt, (PPDH_FMT_COUNTERVALUE_ITEM_W)buf.data()) == ERROR_SUCCESS) {
					double total3d = 0.0;
					auto *items = (const PDH_FMT_COUNTERVALUE_ITEM_W *)buf.data();
					for (DWORD i = 0; i < cnt; i++) {
						if (items[i].FmtValue.CStatus == ERROR_SUCCESS && items[i].FmtValue.doubleValue > 0.0)
							total3d += items[i].FmtValue.doubleValue;
					}
					if (total3d > 100.0) total3d = 100.0;
					g_frames.gpu = (float)total3d;
				}
			}
		}
	}
	if (hQuery && pClose) pClose(hQuery);
	return 0;
}

// ---------------------------------------------------------------- frame timing

static void TrackFrame()
{
	static LONGLONG last, freq, cpuWall, dispWall;
	static ULONGLONG cpuLast;
	static double dispMsSum;
	static int dispFrames;
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	if (!freq) {
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		freq = f.QuadPart;
		dispWall = t.QuadPart;
	}
	if (last) {
		float ms = float(double(t.QuadPart - last) * 1000.0 / freq);
		g_frames.frameMs[g_frames.head] = ms;
		g_frames.head = (g_frames.head + 1) % FrameStats::kHistory;
		if (g_frames.count < FrameStats::kHistory) g_frames.count++;
		dispMsSum += ms;
		dispFrames++;
	}
	last = t.QuadPart;

	// rolling fps / ms over last ~half second (used for internal dt)
	float sum = 0;
	int n = 0;
	for (int i = 1; i <= g_frames.count && sum < 500.0f; i++, n++)
		sum += g_frames.frameMs[(g_frames.head - i + FrameStats::kHistory) % FrameStats::kHistory];
	if (n) {
		g_frames.ms = sum / n;
		g_frames.fps = 1000.0f / g_frames.ms;
	}
	static int lowTick;
	if (++lowTick >= 30 && g_frames.count) {
		lowTick = 0;
		float worst[FrameStats::kHistory];
		memcpy(worst, g_frames.frameMs, sizeof(worst));
		int k = g_frames.count / 100 + 1;
		for (int j = 0; j < k; j++)
			for (int i = j + 1; i < g_frames.count; i++)
				if (worst[i] > worst[j]) std::swap(worst[i], worst[j]);
		float avg = 0;
		for (int j = 0; j < k; j++) avg += worst[j];
		g_frames.low1 = 1000.0f * k / avg;
	}

	// Latched readable readout updated at a calm user-configured cadence (default 500 ms)
	int refreshMs = g_ui.overlayRefreshMs;
	if (refreshMs < 200) refreshMs = 200;
	if (refreshMs > 1000) refreshMs = 1000;
	if (dispFrames > 0 && (t.QuadPart - dispWall) * 1000 >= freq * refreshMs) {
		double avgMs = dispMsSum / dispFrames;
		g_frames.dispMs = (float)avgMs;
		g_frames.dispFps = avgMs > 0.001 ? (float)(1000.0 / avgMs) : 0.0f;
		g_frames.dispLow1 = g_frames.low1;
		dispMsSum = 0.0;
		dispFrames = 0;
		dispWall = t.QuadPart;
	} else if (g_frames.dispFps <= 0.0f && g_frames.fps > 0.0f) {
		g_frames.dispFps = g_frames.fps;
		g_frames.dispMs = g_frames.ms;
		g_frames.dispLow1 = g_frames.low1;
	}

	if (t.QuadPart - cpuWall >= freq) {
		FILETIME c, e, kt, ut;
		if (GetThreadTimes(GetCurrentThread(), &c, &e, &kt, &ut)) {
			ULONGLONG cpu = ((ULONGLONG)kt.dwHighDateTime << 32 | kt.dwLowDateTime) + ((ULONGLONG)ut.dwHighDateTime << 32 | ut.dwLowDateTime);
			if (cpuWall) g_frames.cpu = float(double(cpu - cpuLast) / 1e7 / (double(t.QuadPart - cpuWall) / freq) * 100.0);
			cpuLast = cpu;
		}
		cpuWall = t.QuadPart;
	}
}

// ---------------------------------------------------------------- ImGui

static bool InitImGui(IDirect3DDevice9 *device)
{
	if (g_imgui) {
		if (device == g_imguiDevice) return true;
		if (g_background) { g_background->Release(); g_background = nullptr; }
		RenderResetDevice();
		if (!RenderInit(device)) {
			Log("Menu: ImGui re-init failed on new device %p", device);
			return false;
		}
		g_background = LoadResourceTexture(IDR_BACKGROUND, g_backgroundW, g_backgroundH);
		g_imguiDevice = device;
		Log("Menu: ImGui re-bound to new device %p", device);
		return true;
	}
	if (g_imguiFailed) return false;
	g_imguiFailed = true;
	g_overlayStage = "imgui.create_context";
	ImGui::CreateContext();
	ImGuiIO &io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.ConfigDebugHighlightIdConflicts = false; // a player build: no debug popups over the menu
	io.LogFilename = nullptr;
	io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
	io.MouseDrawCursor = false;
	io.ConfigErrorRecoveryEnableAssert = false; // a UI mistake must not take the game down
	g_overlayStage = "imgui.load_fonts";
	LoadFonts();
	g_cjkLoaded = (g_ui.language == 1);
	g_overlayStage = "imgui.apply_theme";
	ApplyTheme();
	g_overlayStage = "imgui.win32_init";
	if (!ImGui_ImplWin32_Init(g_window)) {
		Log("Menu: Win32 backend init failed (window=%p error=%lu)", g_window, GetLastError());
		ImGui::DestroyContext();
		ZeroMemory(&g_fonts, sizeof(g_fonts));
		return false;
	}
	g_overlayStage = "imgui.d3d9_init";
	if (!RenderInit(device)) {
		Log("Menu: D3D9 renderer init failed (device=%p)", device);
		RenderShutdown();
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext();
		ZeroMemory(&g_fonts, sizeof(g_fonts));
		return false;
	}
	g_overlayStage = "imgui.background";
	g_background = LoadResourceTexture(IDR_BACKGROUND, g_backgroundW, g_backgroundH);
	if (!g_background) Log("Menu: background image not loaded");
	g_imgui = true;
	g_imguiDevice = device;
	g_imguiFailed = false;
	g_overlayStage = "frame.begin_scene";
	Log("Menu: ready (%dx%d background)", g_backgroundW, g_backgroundH);
	return true;
}

static void OnFrame(IDirect3DDevice9 *device)
{
	TrackFrame();
	FixesTickStats();

	if (!g_prevProc) {
		D3DDEVICE_CREATION_PARAMETERS params = {};
		if (SUCCEEDED(device->GetCreationParameters(&params))) g_window = params.hFocusWindow;
		if (!IsWindow(g_window) && IsGta10US() && IsReadableRange((void *)kWindowPtr, sizeof(HWND)))
			g_window = *(HWND *)kWindowPtr;
		if (IsWindow(g_window)) {
			g_isUnicodeWnd = (IsWindowUnicode(g_window) != FALSE);
			g_prevProc = g_isUnicodeWnd
				? (WNDPROC)SetWindowLongPtrW(g_window, GWLP_WNDPROC, (LONG_PTR)WndProc)
				: (WNDPROC)SetWindowLongPtrA(g_window, GWLP_WNDPROC, (LONG_PTR)WndProc);
		}
		if (!g_prevProc) {
			static bool logged;
			if (!logged) Log("Menu: input attach failed (window %p, error %lu)", g_window, GetLastError());
			logged = true;
			return;
		}
		Log("Menu: input attached to window %p", g_window);
		g_msgHook = g_isUnicodeWnd
			? SetWindowsHookExW(WH_GETMESSAGE, MsgHook, nullptr, GetWindowThreadProcessId(g_window, nullptr))
			: SetWindowsHookExA(WH_GETMESSAGE, MsgHook, nullptr, GetWindowThreadProcessId(g_window, nullptr));
		if (!g_msgHook) Log("Menu: message hook failed (%lu), keys reach the game first", GetLastError());
	}
	if (g_ui.disableUi) {
		g_open = false;
		g_openAnim = 0;
		g_overlayStage = "frame.cursor";
		UpdateCursor();
		InterlockedExchange(&g_hwWanted, 0);
		RenderOnLostDevice();
		return;
	}
	// Edge-triggered GetAsyncKeyState fallback for the menu toggle key: catches presses even when
	// SA-MP, CEF, SAMPFUNCS, or fullscreen DirectInput swallows WM_KEYDOWN before our WndProc/MsgHook.
	if (!g_captureKey && g_ui.key > 0 && g_ui.key < 256 && g_window && IsWindow(g_window)) {
		HWND fg = GetForegroundWindow();
		if (fg == g_window || (fg && IsChild(g_window, fg))) {
			const bool down = (GetAsyncKeyState(g_ui.key) & 0x8000) != 0;
			const bool alt  = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
			if (down && !g_keyPollDown && !alt) {
				DWORD now = GetTickCount();
				if (now - g_lastKeyToggleAt >= 150u) {
					g_open = !g_open;
					g_lastKeyToggleAt = now;
					Log("Menu: key 0x%02X (poll), %s", g_ui.key, g_open ? "open" : "closed");
					if (g_imgui) ImGui::GetIO().ClearInputKeys();
				}
			}
			g_keyPollDown = down;
		} else {
			g_keyPollDown = false;
		}
	}
	g_overlayStage = "frame.cursor";
	UpdateCursor();
	g_overlayStage = "frame.chat";
	GreetInChat();

	float dt = g_frames.ms > 0 ? g_frames.ms / 1000.0f : 0.016f;
	// linear in time, eased by the menu: opens in ~0.20 s, closes in ~0.15 s
	g_openAnim = g_open ? min(1.0f, g_openAnim + dt / 0.20f) : max(0.0f, g_openAnim - dt / 0.15f);
	if (!g_open && g_openAnim < 0.01f) g_openAnim = 0;
	const bool visible = (g_openAnim > 0 || g_ui.fpsOverlay);
	const LONG wantHw = visible ? 1 : 0;
	if (g_hwWanted != wantHw) InterlockedExchange(&g_hwWanted, wantHw);
	if (!visible) {
		// Release D3DPOOL_DEFAULT state blocks while idle so normal gameplay holds zero default-pool objects.
		RenderOnLostDevice();
		return;
	}
	// Lazy-start hardware telemetry thread strictly after startup when the overlay/menu is actually shown
	// (avoids calling LoadLibraryA("pdh.dll") under/during DllMain ASI loading).
	if (!g_hwThreadStarted) {
		g_hwThreadStarted = true;
		HANDLE th = CreateThread(nullptr, 0, HwMonitorThread, nullptr, 0, nullptr);
		if (th) CloseHandle(th);
	}
	// Wait until the game has rendered a few frames and the device/window are ready;
	// drawing in Present on frame #1 with fps_overlay=1 can leave a black screen during init.
	if (g_frames.count < 10 || !IsWindow(g_window) || IsIconic(g_window)) {
		RenderOnLostDevice();
		return;
	}
	if (device->TestCooperativeLevel() != D3D_OK) {
		NotifyDeviceLost();
		return;
	}
	if (!InitImGui(device)) return;
	if (g_ui.language == 1 && !g_cjkLoaded) {
		g_overlayStage = "imgui.reload_cjk";
		RenderShutdown();
		ImGui::GetIO().Fonts->Clear();
		LoadFonts();
		if (!RenderInit(device)) return;
		g_cjkLoaded = true;
	}
	g_overlayStage = "frame.begin_scene";
	HRESULT bhr = device->BeginScene();
	if (FAILED(bhr)) {
		static HRESULT lastErr;
		if (bhr != lastErr) {
			lastErr = bhr;
			Log("Menu: BeginScene failed (0x%08lX)", bhr);
		}
		return;
	}

	ImGuiIO &io = ImGui::GetIO();
	io.MouseDrawCursor = (g_open && !g_sampCursor);
	if (g_open) {
		io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
		ImGui_ImplWin32_NewFrame();
	} else {
		// Fast path when menu is closed (only corner telemetry strip is visible):
		// skip ImGui_ImplWin32_NewFrame() to avoid 1600/s GetCursorPos & GetForegroundWindow syscalls!
		io.ConfigFlags |= ImGuiConfigFlags_NoMouse;
		static int s_w, s_h;
		static DWORD s_rectAt;
		static uint32_t s_rectEpoch;
		DWORD now = GetTickCount();
		if (!s_w || s_rectEpoch != g_resetEpoch || now - s_rectAt >= 1000) {
			RECT rc = {};
			if (g_window && GetClientRect(g_window, &rc)) {
				s_w = rc.right - rc.left;
				s_h = rc.bottom - rc.top;
			}
			s_rectAt = now;
			s_rectEpoch = g_resetEpoch;
		}
		if (s_w <= 0 || s_h <= 0) {
			device->EndScene();
			return;
		}
		io.DisplaySize = ImVec2((float)s_w, (float)s_h);
		io.DeltaTime = dt > 0.0001f ? dt : (1.0f / 60.0f);
	}
	g_overlayStage = "frame.new_frame";
	ImGui::NewFrame();
	if (g_ui.fpsOverlay && g_openAnim < 0.5f) DrawFpsOverlay();
	if (g_openAnim > 0) {
		g_menuAnim = g_openAnim;
		bool open = g_open;
		g_overlayStage = "frame.draw_menu";
		DrawMenu(open);
		if (!open) g_open = false;
	}
	g_overlayStage = "frame.end_frame";
	ImGui::EndFrame();
	g_overlayStage = "frame.render";
	ImGui::Render();
	g_overlayStage = "frame.draw_data";
	RenderDrawData(ImGui::GetDrawData());
	g_overlayStage = "frame.end_scene";
	device->EndScene();
	g_overlayStage = "frame.idle";
}

static void OnFrameSafe(IDirect3DDevice9 *device)
{
	g_lastFrameTick = GetTickCount();
	if (g_overlayFaulted || !device) return;
	__try {
		OnFrame(device);
	} __except (CaptureOverlayException(GetExceptionInformation())) {
		g_overlayFaulted = true;
		g_open = false;
		if (g_spLocked) SetSingleplayerCursor(false);
		Log("Menu: exception 0x%08lX at %p (EIP=%p access=%lu target=%p stage=%s) - menu disabled, FPS fixes keep running",
		    g_overlayExceptionCode, g_overlayExceptionAddress, (void *)g_overlayExceptionEip,
		    g_overlayExceptionAccess, g_overlayExceptionTarget, g_overlayStage);
	}
}

// ---------------------------------------------------------------- chat

// One line in the SA-MP chat a few seconds after the chat exists. The chat takes cp1251 text.
static void GreetInChat()
{
	// 3 s after SA-MP's "Connected to <server>", once per connection.
	// Throttled to 1-2 Hz so steady-state frames execute zero VirtualQuery syscalls here.
	static bool done;
	static DWORD connectedAt;
	static DWORD lastCheckAt;
	if (!g_samp) return;
	DWORD now = GetTickCount();
	if (lastCheckAt && (now - lastCheckAt) < (done ? 1000u : 500u)) return;
	lastCheckAt = now;
	BYTE **net = (BYTE **)SampAt(S_NETGAME);
	bool connected = net && IsReadableRange(net, sizeof(BYTE *)) && *net &&
	                 IsReadableRange(*net + g_sl.netState, sizeof(int)) &&
	                 *(int *)(*net + g_sl.netState) == g_sl.netConnected;
	if (!connected) {
		done = false;
		connectedAt = 0;
		return;
	}
	if (done) return;
	if (!connectedAt) connectedAt = now;
	if (now - connectedAt < 3000) return;
	void **chatVar = (void **)SampAt(S_CHAT);
	BYTE *addMessage = SampAt(S_CHAT_ADD_MESSAGE);
	void *chat = (chatVar && IsReadableRange(chatVar, sizeof(void *))) ? *chatVar : nullptr;
	if (!chat || !addMessage || !IsReadableRange(addMessage, 4)) return;
	done = true;

	char keyName[64] = "F10";
	if (g_ui.key >= VK_F1 && g_ui.key <= VK_F24)
		sprintf_s(keyName, "F%d", g_ui.key - VK_F1 + 1);
	else if (!GetKeyNameTextA(MapVirtualKeyA(g_ui.key, MAPVK_VK_TO_VSC) << 16, keyName, sizeof(keyName)))
		sprintf_s(keyName, "0x%02X", g_ui.key);

	char msg[256];
	sprintf_s(msg, "{FF6EC7}<" PLUGIN_NAME "> {FFFFFF}by {FF6EC7}" PLUGIN_AUTHOR " {FFFFFF}loaded! Press %s {CCCCCC}(tg: softik_inquisitor)", keyName);
	((void(__thiscall *)(void *, D3DCOLOR, const char *))addMessage)(chat, 0xFFFFFFFF, msg);
}

// ---------------------------------------------------------------- Present hooks (100% main-thread)

static HRESULT __stdcall hkPresentOuter(IDirect3DDevice9 *dev, const RECT *a, const RECT *b, HWND w, const RGNDATA *r);
static HRESULT __stdcall hkPresent(IDirect3DDevice9 *dev, const RECT *a, const RECT *b, HWND w, const RGNDATA *r);
static HRESULT __stdcall hkReset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp);

static HookedVt *FindVt(void **vt)
{
	for (int i = 0; i < g_vtCount; ++i)
		if (g_vtTable[i].vt == vt) return &g_vtTable[i];
	return nullptr;
}

static HookedVt *GetOrAddVt(void **vt)
{
	if (HookedVt *e = FindVt(vt)) return e;
	if (g_vtCount >= kMaxHookedVts) return nullptr;
	HookedVt &e = g_vtTable[g_vtCount++];
	e = {};
	e.vt = vt;
	return &e;
}

static bool IsOurPresent(void *fn)
{
	return fn == (void *)hkPresentOuter || fn == (void *)hkPresent;
}

// Writes a 4-byte vtable slot cleanly on the main thread; skips VirtualProtect entirely when
// the vtable lives on an already-writable heap page (e.g. Windows d3d9.dll CD3DHal inline vtable).
static bool PatchVtableSlot(void **slot, void *val)
{
	if (!slot) return false;
	MEMORY_BASIC_INFORMATION mbi = {};
	if (!VirtualQuery(slot, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
		return false;
	const bool writable = (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) != 0;
	if (writable) {
		*slot = val;
		return true;
	}
	DWORD old = 0;
	if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) return false;
	*slot = val;
	VirtualProtect(slot, sizeof(void *), old, &old);
	return true;
}

// Windows d3d9.dll keeps a writable copy of the device vtable inside CD3DHal (this+0x2F5C) and
// overwrites it back to clean d3d9 functions on Reset() / mode switch / Alt-Tab. Re-applying the
// vtable entries on the main thread keeps hkPresent alive across every Reset with zero races.
static bool EnsureRealHooks(IDirect3DDevice9 *dev, bool singleHook, bool logRestore)
{
	void **vt = (dev && IsReadableRange(dev, sizeof(void *))) ? *(void ***)dev : nullptr;
	if (!vt || !IsReadableRange(vt, (kVtPresent + 1) * sizeof(void *))) return false;
	void *wantPresent = singleHook ? (void *)hkPresentOuter : (void *)hkPresent;
	if (!singleHook && vt == g_outerVt)
		return false;

	HookedVt *entry = GetOrAddVt(vt);
	if (!entry) return false;
	if (!singleHook) entry->isReal = true;

	bool restoredPresent = false;
	if (vt[kVtPresent] != wantPresent) {
		void *cur = vt[kVtPresent];
		// On restore checks, only re-apply if d3d9.dll reset the vtable back to our saved original
		// Present. Never stomp or re-wrap an active third-party hook (avoids vtable fighting / recursion).
		if (logRestore && entry->origPresent && cur != (void *)entry->origPresent)
			return false;
		if (!IsOurPresent(cur) && (!logRestore || !entry->origPresent)) {
			entry->origPresent = (Present_t)cur;
			if (!entry->baseOrigPresent) entry->baseOrigPresent = entry->origPresent;
		}
		if (!entry->origPresent) return false;
		if (!PatchVtableSlot(&vt[kVtPresent], wantPresent))
			return false;
		restoredPresent = true;
	}
	if (vt[kVtReset] != (void *)hkReset) {
		void *cur = vt[kVtReset];
		if (!logRestore || (entry->origReset && cur == (void *)entry->origReset)) {
			if (cur != (void *)hkReset && (!logRestore || !entry->origReset))
				entry->origReset = (Reset_t)cur;
			if (entry->origReset)
				PatchVtableSlot(&vt[kVtReset], (void *)hkReset);
		}
	}
	if (restoredPresent && logRestore && g_pathLogCount < 4) {
		++g_pathLogCount;
		Log("Menu: real device Present restored after vtable reset (vt %p)", vt);
	}
	return true;
}

static HRESULT __stdcall hkReset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp)
{
	NotifyDeviceLost();
	void **vt = (dev && IsReadableRange(dev, sizeof(void *))) ? *(void ***)dev : nullptr;
	HookedVt *entry = vt ? FindVt(vt) : nullptr;
	Reset_t orig = entry ? entry->origReset : nullptr;
	if (!orig) return D3DERR_INVALIDCALL;
	HRESULT hr = orig(dev, pp);
	if (SUCCEEDED(hr)) {
		++g_resetEpoch;
	} else {
		static HRESULT s_lastResetErr;
		if (hr != s_lastResetErr) {
			s_lastResetErr = hr;
			Log("Menu: IDirect3DDevice9::Reset(%p) failed (0x%08lX)", dev, hr);
		}
	}
	if (!g_realThrashing && (dev == g_realDevice || (g_singleHook && dev == g_outerDevice)))
		EnsureRealHooks(dev, g_singleHook, true);
	return hr;
}

static HRESULT __stdcall hkPresent(IDirect3DDevice9 *dev, const RECT *a, const RECT *b, HWND w, const RGNDATA *r)
{
	if (!dev) return D3D_OK;
	void **vt = *(void ***)dev;
	HookedVt *entry = vt ? FindVt(vt) : nullptr;
	Present_t orig = entry ? entry->origPresent : nullptr;
	if (g_presentDepth > 0) {
		g_realSeen = true;
		if (!g_frameDrawn) {
			g_frameDrawn = true;
			OnFrameSafe(dev);
		}
		HRESULT hr = orig ? orig(dev, a, b, w, r) : D3D_OK;
		if (hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET)
			NotifyDeviceLost();
		return hr;
	}
	OnFrameSafe(dev);
	SpikePresentBegin();
	HRESULT hr = orig ? orig(dev, a, b, w, r) : D3D_OK;
	SpikePresentEnd(g_openAnim > 0);
	if (hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET)
		NotifyDeviceLost();
	return hr;
}

static IDirect3DDevice9 *ResolveRealDevice(IDirect3DDevice9 *outer)
{
	IDirect3DSwapChain9 *chain = nullptr;
	IDirect3DDevice9 *real = nullptr;
	if (SUCCEEDED(outer->GetSwapChain(0, &chain)) && chain) {
		chain->GetDevice(&real);
		chain->Release();
	}
	if (real) real->Release(); // the game keeps it alive
	return real;
}

static void HookRealPresent(IDirect3DDevice9 *outer)
{
	IDirect3DDevice9 *real = ResolveRealDevice(outer);
	void **vt = (real && IsReadableRange(real, sizeof(void *))) ? *(void ***)real : nullptr;
	if (!vt || vt == g_outerVt) {
		g_singleHook = true;
		g_realDevice = real ? real : outer;
		EnsureRealHooks(g_realDevice, true, false);
		Log("Menu: no proxy in front of the device, drawing in its Present");
		return;
	}
	if (!EnsureRealHooks(real, false, false)) {
		g_singleHook = true;
		Log("Menu: real device Present not hooked, drawing under SA-MP");
		return;
	}
	g_realDevice = real;
	Log("Menu: drawing in the real device's Present (proxy %p, real %p)", outer, real);
}

static HRESULT __stdcall hkPresentOuter(IDirect3DDevice9 *dev, const RECT *a, const RECT *b, HWND w, const RGNDATA *r)
{
	if (!dev) return D3D_OK;
	void **vt = *(void ***)dev;
	HookedVt *entry = vt ? FindVt(vt) : nullptr;
	Present_t orig = entry ? entry->origPresent : nullptr;
	if (!orig) return D3D_OK;

	// Nested Present call (e.g. a newer outer proxy forwarding down into a previously-hooked proxy/device):
	// forward cleanly through this device's own saved original without re-entering outer bookkeeping.
	// If we re-entered the SAME outer vtable (a third-party hook looped back into hkPresentOuter), break
	// the cycle immediately by restoring and calling baseOrigPresent so Present is never swallowed!
	if (g_presentDepth > 0) {
		if (entry && entry == g_outerEntry) {
			Present_t base = entry->baseOrigPresent;
			if (base && base != orig) {
				entry->origPresent = base;
				Log("Menu: broke Present recursion loop on vt %p (restored base original)", vt);
				return base(dev, a, b, w, r);
			}
			return D3D_OK;
		}
		if ((dev == g_realDevice || (entry && entry->isReal)) && !g_frameDrawn) {
			g_realSeen = true;
			g_frameDrawn = true;
			OnFrameSafe(dev);
		}
		return orig(dev, a, b, w, r);
	}

	if (entry) {
		++entry->lastPresentCalls;
		void *slotFn = vt[kVtPresent];
		if (slotFn && !IsOurPresent(slotFn))
			entry->knownChainedPresent = (Present_t)slotFn;
	}

	if (!g_realHooked) {
		g_realHooked = true;
		HookRealPresent(dev);
	}
	if (!g_singleHook && g_realDevice && !g_realThrashing) {
		// hkReset already restores real hooks immediately after Reset(); run the defensive
		// VirtualQuery watchdog at 4 Hz (or immediately while in outer fallback) instead of per frame.
		static DWORD s_lastRealCheckAt = 0;
		DWORD now = GetTickCount();
		if (g_useOuter || !s_lastRealCheckAt || (now - s_lastRealCheckAt) >= 250) {
			s_lastRealCheckAt = now;
			if (IsReadableRange(g_realDevice, sizeof(void *))) {
				void **rvt = *(void ***)g_realDevice;
				HookedVt *re = rvt ? FindVt(rvt) : nullptr;
				if (re && rvt && IsReadableRange(rvt, (kVtPresent + 1) * sizeof(void *)) &&
				    ((re->origPresent && rvt[kVtPresent] == (void *)re->origPresent) ||
				     (re->origReset && rvt[kVtReset] == (void *)re->origReset))) {
					if (!g_realResetWinStart || (now - g_realResetWinStart) > 2000u) {
						g_realResetWinStart = now;
						g_realResetCount = 1;
					} else {
						++g_realResetCount;
					}
					if (g_realResetCount >= 4) {
						g_realThrashing = true;
						g_useOuter = true;
						Log("Menu: real device vtable resets repeatedly (vt %p) - staying on outer Present", rvt);
					} else {
						EnsureRealHooks(g_realDevice, false, true);
					}
				}
			}
		}
	}

	++g_presentDepth;
	g_frameDrawn = false;
	g_realSeen = false;
	if (g_singleHook || g_useOuter) {
		g_frameDrawn = true;
		OnFrameSafe((!g_realThrashing && g_realDevice) ? g_realDevice : dev);
	}
	SpikePresentBegin();
	HRESULT hr = orig(dev, a, b, w, r);
	SpikePresentEnd(g_openAnim > 0);
	if (hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET)
		NotifyDeviceLost();
	if (!g_singleHook && !g_realThrashing) {
		if (!g_realSeen) {
			IDirect3DDevice9 *curReal = ResolveRealDevice(dev);
			if (curReal && curReal != g_realDevice && EnsureRealHooks(curReal, false, false)) {
				g_realDevice = curReal;
				g_useOuter = false;
				Log("Menu: re-attached to new real device %p", curReal);
			} else if (!g_useOuter) {
				g_useOuter = true;
				if (g_pathLogCount < 4) {
					++g_pathLogCount;
					Log("Menu: render path outer Present fallback");
				}
			}
		} else if (g_useOuter) {
			g_useOuter = false;
			if (g_pathLogCount < 4) {
				++g_pathLogCount;
				Log("Menu: render path real device Present");
			}
		}
	}
	--g_presentDepth;
	return hr;
}

// Runs strictly on the GTA main thread right before RwCameraShowRaster -> IDirect3DDevice9::Present.
// Zero background threads, zero cross-thread VirtualProtect races, zero freed-vtable unhooking.
static void PollDeviceOnMainThread()
{
	if (g_overlayFaulted) return;
	IDirect3DDevice9 *curOuter = *(IDirect3DDevice9 **)kDevicePtr;
	if (!curOuter) return;

	// Steady-state fast path: already-validated device & vtable with Present + Reset installed (0 syscalls/frame)
	if (curOuter == g_outerDevice) {
		void **curVt = *(void ***)curOuter;
		if (curVt == g_outerVt && curVt[kVtPresent] == (void *)hkPresentOuter &&
		    (!g_outerEntry || !g_outerEntry->origReset || curVt[kVtReset] != (void *)g_outerEntry->origReset))
			return;
	}

	if (!IsReadableRange(curOuter, sizeof(void *))) return;

	// Wait 1s and >=15 frames after the D3D9 device first appears so SA-MP / SAMPFUNCS / ENB / launcher
	// proxies finish wrapping kDevicePtr before we hook its Present/Reset slots.
	static DWORD s_devFirstTick = 0;
	static uint32_t s_devFrames = 0;
	if (!g_outerDevice) {
		DWORD now = GetTickCount();
		if (!s_devFirstTick) s_devFirstTick = now;
		++s_devFrames;
		if (s_devFrames < 15 || (now - s_devFirstTick) < 1000) return;
	}

	void **curVt = *(void ***)curOuter;
	if (!curVt || !IsReadableRange(curVt, (kVtPresent + 1) * sizeof(void *))) return;
	void *curPresent = curVt[kVtPresent];
	void *curReset   = curVt[kVtReset];
	if (!curPresent) return;

	if (curOuter != g_outerDevice || curVt != g_outerVt) {
		const bool firstHook = (g_outerDevice == nullptr);
		HookedVt *entry = GetOrAddVt(curVt);
		if (!entry) return;
		if (!entry->origPresent && !IsOurPresent(curPresent)) {
			entry->origPresent = (Present_t)curPresent;
			if (!entry->baseOrigPresent) entry->baseOrigPresent = entry->origPresent;
		}
		if (!entry->origPresent) return;
		entry->lastSeenCalls = entry->lastPresentCalls;
		entry->missedShowRaster = 0;
		if (!entry->origReset && curReset && curReset != (void *)hkReset)
			entry->origReset = (Reset_t)curReset;

		g_outerDevice = curOuter;
		g_outerVt = curVt;
		g_outerEntry = entry;
		g_realHooked = false;
		g_singleHook = false;
		g_realThrashing = false;
		g_realResetCount = 0;
		g_realResetWinStart = 0;
		g_realDevice = nullptr;
		g_useOuter = false;

		if (entry->origReset && curReset == (void *)entry->origReset)
			PatchVtableSlot(&curVt[kVtReset], (void *)hkReset);

		if (curPresent == (void *)entry->origPresent) {
			if (PatchVtableSlot(&curVt[kVtPresent], (void *)hkPresentOuter)) {
				if (firstHook)
					Log("Menu: Present/Reset hooked, key 0x%02X opens the menu", g_ui.key);
				else
					Log("Menu: Present/Reset re-hooked after device/vtable change (dev %p, vt %p)", curOuter, curVt);
			}
		} else {
			Log("Menu: Present/Reset re-bound on existing hooked vtable (dev %p, vt %p)", curOuter, curVt);
		}
		return;
	}

	HookedVt *entry = FindVt(curVt);
	if (entry && entry->origReset && curReset == (void *)entry->origReset) {
		if (PatchVtableSlot(&curVt[kVtReset], (void *)hkReset))
			Log("Menu: Reset hook restored after vtable reset (vt %p)", curVt);
	}
	if (entry && entry->origPresent && curPresent == (void *)entry->origPresent) {
		if (PatchVtableSlot(&curVt[kVtPresent], (void *)hkPresentOuter))
			Log("Menu: Present hook restored after vtable reset (vt %p)", curVt);
		return;
	}

	if (!IsOurPresent(curPresent) && entry) {
		// If a third-party hook (MoonLoader/ImGui/CEF/SAMPFUNCS/OBS) wrapped our hkPresentOuter,
		// NEVER overwrite entry->origPresent with it: doing so creates a Present->3rdParty->Present
		// recursion cycle after Alt-Tab/minimize (where Present pauses for >2s), leaving a permanent
		// black screen on restore!
		if (entry->knownChainedPresent == (Present_t)curPresent) {
			entry->missedShowRaster = 0;
			entry->lastSeenCalls = entry->lastPresentCalls;
			return;
		}
		if (entry->lastPresentCalls != entry->lastSeenCalls) {
			entry->knownChainedPresent = (Present_t)curPresent;
			entry->lastSeenCalls = entry->lastPresentCalls;
			entry->missedShowRaster = 0;
			return;
		}
		if (g_window && (IsIconic(g_window) || GetForegroundWindow() != g_window)) {
			entry->missedShowRaster = 0;
			return;
		}
		// Only re-hook if 120+ consecutive visible foreground frames passed through RwCameraShowRaster
		// without a single call reaching hkPresentOuter (meaning the 3rd-party hook genuinely bypassed us).
		if (++entry->missedShowRaster >= 120u) {
			entry->missedShowRaster = 0;
			entry->origPresent = (Present_t)curPresent;
			if (PatchVtableSlot(&curVt[kVtPresent], (void *)hkPresentOuter))
				Log("Menu: Present re-hooked after bypassed third-party hook (vt %p)", curVt);
		}
	}
}

typedef void *(__cdecl *RwCameraShowRaster_t)(void *camera, void *dev, DWORD flags);
static RwCameraShowRaster_t g_origShowRaster;
static void *__cdecl hkRwCameraShowRaster(void *camera, void *dev, DWORD flags)
{
	PollDeviceOnMainThread();
	return g_origShowRaster(camera, dev, flags);
}

typedef void *(__cdecl *RsCameraShowRaster_t)(void *camera);
static RsCameraShowRaster_t g_origRsShowRaster;
static void *__cdecl hkRsCameraShowRaster(void *camera)
{
	PollDeviceOnMainThread();
	return g_origRsShowRaster(camera);
}

static bool HookMainThreadFrameSite()
{
	// Primary: psCameraShowRaster -> call RwCameraShowRaster (0x00745265 -> 0x007EE370).
	// Runs strictly on the GTA main thread right before Present on every frame (gameplay, menus, loading, SA-MP).
	// Chains cleanly over any existing E8 hook without touching function prologues.
	auto tryHookCall = [](DWORD site, void *detour, void **origOut) -> bool {
		BYTE *p = (BYTE *)(uintptr_t)site;
		if (!IsReadableRange(p, 5) || p[0] != 0xE8) return false;
		int32_t oldRel = 0;
		memcpy(&oldRel, p + 1, 4);
		void *target = p + 5 + oldRel;
		if (!IsReadableRange(target, 4)) return false;
		*origOut = target;
		return RedirectCall(p, detour);
	};
	if (tryHookCall(0x00745265, (void *)hkRwCameraShowRaster, (void **)&g_origShowRaster))
		return true;
	if (tryHookCall(0x0053EC01, (void *)hkRsCameraShowRaster, (void **)&g_origRsShowRaster))
		return true;
	return false;
}

void SaveUiConfig()
{
	g_ini.SetInt("Menu", "key", g_ui.key);
	g_ini.SetInt("Menu", "dim", g_ui.dim);
	g_ini.SetInt("Menu", "fps_overlay", g_ui.fpsOverlay ? 1 : 0);
	g_ini.SetInt("Menu", "overlay_refresh_ms", g_ui.overlayRefreshMs);
	g_ini.SetInt("Menu", "language", g_ui.language);
	g_ini.SetInt("Menu", "disable_ui", g_ui.disableUi ? 1 : 0);
}

void MenuStart(const Ini &ini)
{
	g_ui.key = ini.Int("Menu", "key", VK_F10);
	g_ui.dim = ini.Int("Menu", "dim", 30);
	g_ui.fpsOverlay = ini.Bool("Menu", "fps_overlay", false);
	g_ui.overlayRefreshMs = ini.Int("Menu", "overlay_refresh_ms", 500);
	g_ui.language = ini.Int("Menu", "language", -1);
	g_ui.disableUi = ini.Bool("Menu", "disable_ui", false);
	if (g_ui.overlayRefreshMs < 200) g_ui.overlayRefreshMs = 200;
	if (g_ui.overlayRefreshMs > 1000) g_ui.overlayRefreshMs = 1000;
	if (g_ui.language < 0 || g_ui.language > 2) g_ui.language = g_english ? 2 : 0;
	if (g_ui.language != 1 && g_english != (g_ui.language == 2)) g_ini.SetLanguage(g_ui.language == 2);
	ini.SetInt("Menu", "language", g_ui.language);
	ini.SetInt("Menu", "disable_ui", g_ui.disableUi ? 1 : 0);
	if (g_ui.disableUi || !ini.Bool("Menu", "enabled", true)) {
		Log("Menu: disabled (disable_ui=%d, enabled=%d)", g_ui.disableUi ? 1 : 0, ini.Bool("Menu", "enabled", true) ? 1 : 0);
		return;
	}
	SpikeProfilerInit();
	if (ini.Bool("SpikeProfiler", "enabled", false)) SpikeProfilerStart();
	if (!IsGta10US() || !HookMainThreadFrameSite()) {
		Log("Menu: gta_sa.exe is not 1.0 US or frame site mismatch - menu overlay skipped");
		return;
	}
}
