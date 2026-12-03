// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [HighPollingMouseFix] Offloads mouse input from DINPUT8.dll to a dedicated Raw Input thread with
// RIDEV_NOLEGACY and throttled 500 Hz legacy cursor synthesis. Eliminates 150-370 ms freezes on
// 2000/4000/8000 Hz polling-rate mice caused by DINPUT8.dll + win32kfull/CoreMessaging flooding
// GTA:SA's main thread message pump.

#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <new>
#include <stdint.h>
#include <string.h>
#include <type_traits>

#include "../registry.h"

namespace {

static const DWORD kDelayIatDirectInput8Create = 0x008E3EC4;
static const DWORD kDelayThunkDirectInput8Create = 0x00817508;

static const GUID kGuidSysMouse =
    { 0x6F1D2B60, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
static const GUID kIidDirectInput8A =
    { 0xBF798030, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
static const GUID kIidDirectInput8W =
    { 0xBF798031, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
static const GUID kIidDirectInputDevice8A =
    { 0x54D41080, 0xDC15, 0x4833, { 0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x7F } };
static const GUID kIidDirectInputDevice8W =
    { 0x54D41081, 0xDC15, 0x4833, { 0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x7F } };

typedef HRESULT(WINAPI *DirectInput8Create_t)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);
static DirectInput8Create_t oDirectInput8Create = nullptr;
static DirectInput8Create_t g_hotpatchOrig = nullptr;
static volatile LONG g_dinputHotpatched = 0;
static volatile LONG g_hotpatchedViaLdr = 0;
static PVOID g_ldrCookie = nullptr;
static thread_local int t_inDirectInputCreate = 0;

struct LdrUnicodeString {
	USHORT Length;
	USHORT MaximumLength;
	PWSTR  Buffer;
};
struct LdrDllLoadedData {
	ULONG Flags;
	const LdrUnicodeString *FullDllName;
	const LdrUnicodeString *BaseDllName;
	PVOID DllBase;
	ULONG SizeOfImage;
};
typedef VOID(CALLBACK *LdrDllNotifyFn)(ULONG reason, const LdrDllLoadedData *data, PVOID ctx);
typedef LONG(NTAPI *LdrRegisterDllNotification_t)(ULONG flags, LdrDllNotifyFn fn, PVOID ctx, PVOID *cookie);
static const ULONG kLdrDllLoaded = 1;

constexpr int      kMaxSlots = 8;
constexpr int      kMouseButtons = 5;
constexpr UINT_PTR kMaintTimerId = 1;
constexpr UINT     kMaintTimerMs = 100;
constexpr UINT     kMsgSyncTarget = WM_APP + 1;
constexpr LONGLONG kCursorPostUs = 4000; // 250 Hz max legacy WM_MOUSEMOVE synthesis when RIDEV_NOLEGACY is active
constexpr LONGLONG kFgCheckUs    = 8000;
constexpr int      kHighPollingHzThreshold = 1400; // >1000 Hz mice (2K/4K/8K Hz)
constexpr int      kMaxRawDrainPerIter = 64;
static const DWORD kRsGlobalPsPtr  = 0x00C17054; // RsGlobal.ps -> offset 0 is HWND window (GTA:SA 1.0 US)
static const DWORD kForegroundApp  = 0x008D621C; // RsGlobal.foregroundApp
static const DWORD kGtaMenuActive  = 0x00BA67A4; // FrontEndMenuManager.m_bMenuActive
static const DWORD kPadUpdateMouse = 0x00541DF5; // NOPed (0x90) by SA-MP/SAMPFUNCS/ImGui when cursor UI is active
static const DWORD kRsMouseSetPos  = 0x006194A0; // patched to RET (0xC3) when cursor UI is active
static const wchar_t kRawClassName[] = L"ModernFpsBoostRawMouse";
static const wchar_t kNvOverlayClass[] = L"{F54CC444-0903-46F8-AF1E-105BE5E18F46}";

struct Accumulator {
	volatile LONG active;
	volatile LONG x;
	volatile LONG y;
	volatile LONG wheel;
	volatile LONG buttonsDown;
	volatile LONG buttonsLatched;
};

static Accumulator g_slots[kMaxSlots] = {};
static volatile LONG g_rawStarted = 0;
static HANDLE g_rawThread = nullptr;
static HANDLE g_rawReadyEv = nullptr;
static HWND   g_rawWnd = nullptr;
static bool   g_rawReady = false;
static volatile LONG g_targetHwndAtomic = 0;
static volatile LONG g_notifyEvAtomic = 0;
static volatile LONG g_lastPollTick = 0;
static volatile LONG g_fallbackToReal = 0;
static LONGLONG g_qpcFreq = 0;
static volatile LONG g_packetsTotal = 0;

// Accessed strictly on RawInputThread:
static bool     g_legacySuppressed = false;
static bool     g_loggedSuppressOn = false;
static bool     g_loggedRegFail = false;
static bool     g_loggedSteal = false;
static bool     g_isForeground = false;
static LONGLONG g_lastFgQpc = 0;
static bool     g_highPollingDetected = false;
static LONGLONG g_rateWinStart = 0;
static int      g_rateWinPkts = 0;
static DWORD    g_stealWinStart = 0;
static int      g_stealCount = 0;
static bool     g_haveAbs = false;
static LONG     g_lastAbsX = 0, g_lastAbsY = 0;
static LONG     g_clientW = 0, g_clientH = 0;
static LONG     g_lastPostedX = -1, g_lastPostedY = -1;
static LONGLONG g_lastPostQpc = 0;
static bool     g_wantDblClk = false;
static DWORD    g_dblClkMs = 500;
static LONG     g_dblClkW = 4, g_dblClkH = 4;
static DWORD    g_lastBtnTick[kMouseButtons] = {};
static POINT    g_lastBtnPos[kMouseButtons] = {};
static WPARAM   g_mkFlags = 0;

static inline LONGLONG QpcNow()
{
	LARGE_INTEGER q = {};
	QueryPerformanceCounter(&q);
	return q.QuadPart;
}

static inline LONGLONG MicrosSince(LONGLONG prev, LONGLONG *nowOut)
{
	LONGLONG now = QpcNow();
	if (nowOut) *nowOut = now;
	if (!prev || !g_qpcFreq) return -1;
	return ((now - prev) * 1000000LL) / g_qpcFreq;
}

static inline HWND GetTargetHwnd()
{
	return reinterpret_cast<HWND>((intptr_t)InterlockedCompareExchange(&g_targetHwndAtomic, 0, 0));
}

static void RefreshTargetMetrics()
{
	HWND w = GetTargetHwnd();
	if (!w || !IsWindow(w)) return;
	RECT rc = {};
	if (GetClientRect(w, &rc)) {
		g_clientW = rc.right - rc.left;
		g_clientH = rc.bottom - rc.top;
	}
	g_wantDblClk = (GetClassLongPtrW(w, GCL_STYLE) & CS_DBLCLKS) != 0;
	g_dblClkMs = GetDoubleClickTime();
	g_dblClkW = GetSystemMetrics(SM_CXDOUBLECLK);
	g_dblClkH = GetSystemMetrics(SM_CYDOUBLECLK);
}

static void SetTargetHwnd(HWND w)
{
	if (!w || !IsWindow(w)) return;
	HWND prev = GetTargetHwnd();
	InterlockedExchange(&g_targetHwndAtomic, (LONG)(intptr_t)w);
	if (prev != w && g_rawWnd)
		PostMessageW(g_rawWnd, kMsgSyncTarget, 0, 0);
}

static void EnsureTargetHwndFallback()
{
	if (GetTargetHwnd()) return;
	void *ps = nullptr;
	HWND w = nullptr;
	if (SafeReadBytes((const void *)kRsGlobalPsPtr, &ps, sizeof(ps)) && ps &&
	    SafeReadBytes(ps, &w, sizeof(w)) && w && IsWindow(w))
		SetTargetHwnd(w);
}

static bool IsTargetForeground(HWND fg)
{
	HWND target = GetTargetHwnd();
	if (!target || !fg || !IsWindow(target)) return false;
	HWND root = GetAncestor(target, GA_ROOT);
	return fg == (root ? root : target);
}

// True only when GTA:SA is actively polling DirectInput mouse for 3D camera control and no UI/cursor
// (ESC pause menu, SA-MP dialog/TextDraw/scoreboard, MoonLoader ImGui/mimgui, SAMPFUNCS, F10 menu) is open.
static bool IsPure3DGameplay()
{
	int fgApp = 0;
	if (!SafeReadBytes((const void *)kForegroundApp, &fgApp, sizeof(fgApp)) || !fgApp)
		return false;

	BYTE menuActive = 0;
	if (!SafeReadBytes((const void *)kGtaMenuActive, &menuActive, 1) || menuActive != 0)
		return false;

	// SA-MP CGame::SetCursorMode, SAMPFUNCS, MoonLoader ImGui/mimgui, and our own F10 menu all patch
	// 0x541DF5 (NOP) and/or 0x6194A0 (RET) to unlock the cursor even while the OS cursor is hidden.
	BYTE bUpdate = 0, bMousePos = 0;
	if (SafeReadBytes((const void *)kPadUpdateMouse, &bUpdate, 1) && bUpdate == 0x90)
		return false;
	if (SafeReadBytes((const void *)kRsMouseSetPos, &bMousePos, 1) && bMousePos == 0xC3)
		return false;

	CURSORINFO ci = {};
	ci.cbSize = sizeof(ci);
	if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0)
		return false;

	DWORD lastPoll = (DWORD)InterlockedCompareExchange(&g_lastPollTick, 0, 0);
	if (!lastPoll || (GetTickCount() - lastPoll) > 150u)
		return false;

	return true;
}

static bool ShouldSuppressLegacy(HWND fg)
{
	return g_highPollingDetected && IsTargetForeground(fg) && IsPure3DGameplay();
}

static bool HeldByVisibleNvidiaOverlay(HWND target)
{
	if (!target || !IsWindow(target) || !IsWindowVisible(target) || !GetModuleHandleW(L"nvspcap.dll"))
		return false;
	wchar_t cls[64] = {};
	GetClassNameW(target, cls, 64);
	return lstrcmpW(cls, kNvOverlayClass) == 0;
}

static void DescribeHwndOwner(HWND hwnd, wchar_t *clsOut, int clsCap, char *modOut, int modCap)
{
	clsOut[0] = 0;
	modOut[0] = 0;
	if (hwnd && IsWindow(hwnd)) {
		GetClassNameW(hwnd, clsOut, clsCap);
		LONG_PTR wp = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
		HMODULE hm = nullptr;
		if (wp && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                             (LPCSTR)wp, &hm) && hm) {
			char path[MAX_PATH] = {};
			if (GetModuleFileNameA(hm, path, MAX_PATH)) {
				const char *base = strrchr(path, '\\');
				lstrcpynA(modOut, base ? base + 1 : path, modCap);
			}
		}
	}
	if (!clsOut[0]) lstrcpynW(clsOut, L"?", clsCap);
	if (!modOut[0]) lstrcpynA(modOut, "unknown", modCap);
}

static bool RegisterRawMouse(HWND wnd, bool suppressLegacy)
{
	RAWINPUTDEVICE rid = {};
	rid.usUsagePage = 0x01;
	rid.usUsage = 0x02;
	rid.dwFlags = RIDEV_INPUTSINK | (suppressLegacy ? RIDEV_NOLEGACY : 0u);
	rid.hwndTarget = wnd;
	if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
		DWORD err = GetLastError();
		if (!g_loggedRegFail) {
			g_loggedRegFail = true;
			Log("HighPollingMouseFix: RegisterRawInputDevices(suppress=%d) failed err=%lu", (int)suppressLegacy, err);
		}
		return false;
	}
	g_legacySuppressed = suppressLegacy;
	if (suppressLegacy && !g_loggedSuppressOn) {
		g_loggedSuppressOn = true;
		Log("HighPollingMouseFix: RIDEV_NOLEGACY active during 3D gameplay (target=0x%p)", GetTargetHwnd());
	}
	return true;
}

static void EnsureRawRegistration(HWND wnd)
{
	if (InterlockedCompareExchange(&g_fallbackToReal, 0, 0) != 0)
		return;

	const bool wantSuppress = ShouldSuppressLegacy(GetForegroundWindow());
	bool alreadyOk = false;
	HWND stolenBy = nullptr;

	UINT count = 0;
	if (GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE)) != (UINT)-1 && count > 0 && count <= 32) {
		RAWINPUTDEVICE devs[32] = {};
		UINT cap = 32;
		UINT actual = GetRegisteredRawInputDevices(devs, &cap, sizeof(RAWINPUTDEVICE));
		if (actual != (UINT)-1) {
			if (actual > 32) actual = 32;
			for (UINT i = 0; i < actual; ++i) {
				if (devs[i].usUsagePage == 0x01 && devs[i].usUsage == 0x02) {
					if (devs[i].hwndTarget == wnd) {
						const bool hasSink = (devs[i].dwFlags & RIDEV_INPUTSINK) != 0;
						const bool hasNoLegacy = (devs[i].dwFlags & RIDEV_NOLEGACY) != 0;
						if (hasSink && hasNoLegacy == wantSuppress)
							alreadyOk = true;
					} else if (HeldByVisibleNvidiaOverlay(devs[i].hwndTarget)) {
						return; // Let visible NVIDIA App overlay keep mouse while open
					} else {
						stolenBy = devs[i].hwndTarget;
					}
				}
			}
		}
	}

	if (stolenBy != nullptr) {
		DWORD now = GetTickCount();
		if (!g_stealWinStart || (now - g_stealWinStart) > 5000u) {
			g_stealWinStart = now;
			g_stealCount = 1;
		} else {
			++g_stealCount;
		}
		wchar_t cls[64];
		char mod[64];
		DescribeHwndOwner(stolenBy, cls, 64, mod, 64);
		if (!g_loggedSteal) {
			g_loggedSteal = true;
			Log("HighPollingMouseFix: Raw Input mouse was taken by %s (hwnd=0x%p class=%ls) - reclaiming", mod, stolenBy, cls);
		}
		// If another mod/overlay keeps stealing mouse Raw Input (>=3 times in 5s), stop fighting and
		// cleanly fall back to real DirectInput8 so the mouse never enters a dead/alive loop.
		if (g_stealCount >= 3) {
			g_legacySuppressed = false;
			InterlockedExchange(&g_fallbackToReal, 1);
			Log("HighPollingMouseFix: active Raw Input conflict with %s (class=%ls) - yielding cleanly to DirectInput8", mod, cls);
			return;
		}
	}

	if (!alreadyOk)
		RegisterRawMouse(wnd, wantSuppress);
	else
		g_legacySuppressed = wantSuppress;
}

static void ClearAllSlotButtons()
{
	for (int i = 0; i < kMaxSlots; ++i) {
		if (!g_slots[i].active) continue;
		InterlockedExchange(&g_slots[i].buttonsDown, 0);
		InterlockedExchange(&g_slots[i].buttonsLatched, 0);
	}
	g_mkFlags = 0;
}

static bool CheckGameForeground()
{
	LONGLONG now = 0;
	LONGLONG us = MicrosSince(g_lastFgQpc, &now);
	const LONGLONG cacheUs = g_isForeground ? kFgCheckUs : 2000;
	if (g_lastFgQpc && us >= 0 && us < cacheUs)
		return g_isForeground;
	g_lastFgQpc = now;

	HWND fg = GetForegroundWindow();
	DWORD pid = 0;
	bool curFg = (fg != nullptr && GetWindowThreadProcessId(fg, &pid) != 0 && pid == GetCurrentProcessId());
	if (!curFg && g_isForeground)
		ClearAllSlotButtons();
	g_isForeground = curFg;
	if (g_rawWnd && ShouldSuppressLegacy(fg) != g_legacySuppressed)
		EnsureRawRegistration(g_rawWnd);
	return g_isForeground;
}

static inline WPARAM CurrentKeyFlags()
{
	WPARAM f = g_mkFlags;
	if (GetAsyncKeyState(VK_SHIFT) < 0)   f |= MK_SHIFT;
	if (GetAsyncKeyState(VK_CONTROL) < 0) f |= MK_CONTROL;
	return f;
}

static bool ReadClientCursor(HWND w, POINT &out, bool requireInsideClient)
{
	POINT pt = {};
	if (!GetCursorPos(&pt) || !ScreenToClient(w, &pt)) return false;
	if (g_clientW <= 0 || g_clientH <= 0) RefreshTargetMetrics();
	if (g_clientW > 0 && g_clientH > 0) {
		if (requireInsideClient && (pt.x < 0 || pt.y < 0 || pt.x >= g_clientW || pt.y >= g_clientH))
			return false;
		if (pt.x < 0) pt.x = 0;
		else if (pt.x >= g_clientW) pt.x = g_clientW - 1;
		if (pt.y < 0) pt.y = 0;
		else if (pt.y >= g_clientH) pt.y = g_clientH - 1;
	}
	out = pt;
	return true;
}

static void PostLegacyMouseMove()
{
	HWND w = GetTargetHwnd();
	if (!w) return;
	LONGLONG now = 0;
	LONGLONG us = MicrosSince(g_lastPostQpc, &now);
	if (g_lastPostQpc && us >= 0 && us < kCursorPostUs) return;
	g_lastPostQpc = now;

	// During pure 3D gameplay (no ESC menu, no SA-MP/ImGui/SAMPFUNCS cursor lock, OS cursor hidden),
	// GTA:SA reads mouse strictly from DirectInput; skip synthetic WM_MOUSEMOVE.
	if (IsPure3DGameplay())
		return;

	POINT pt = {};
	if (!ReadClientCursor(w, pt, true)) return;
	if (pt.x == g_lastPostedX && pt.y == g_lastPostedY) return;
	g_lastPostedX = pt.x;
	g_lastPostedY = pt.y;
	PostMessageA(w, WM_MOUSEMOVE, CurrentKeyFlags(), MAKELPARAM(pt.x, pt.y));
}

static void PostLegacyButton(HWND w, int idx, bool down, UINT downMsg, UINT upMsg, UINT dblMsg, WPARAM mkBit, WORD xBtn)
{
	POINT pt = {};
	if (!ReadClientCursor(w, pt, down)) return;
	LPARAM lp = MAKELPARAM(pt.x, pt.y);
	// Always sync cursor position before posting a button press so UIs relying on WM_MOUSEMOVE hover match.
	if (down && (pt.x != g_lastPostedX || pt.y != g_lastPostedY))
		PostMessageA(w, WM_MOUSEMOVE, CurrentKeyFlags(), lp);
	g_lastPostedX = pt.x;
	g_lastPostedY = pt.y;

	if (down) {
		g_mkFlags |= mkBit;
		UINT msg = downMsg;
		DWORD tick = GetTickCount();
		if (g_wantDblClk && g_lastBtnTick[idx] != 0 && (tick - g_lastBtnTick[idx]) <= g_dblClkMs) {
			LONG dx = pt.x - g_lastBtnPos[idx].x; if (dx < 0) dx = -dx;
			LONG dy = pt.y - g_lastBtnPos[idx].y; if (dy < 0) dy = -dy;
			if (dx <= g_dblClkW / 2 && dy <= g_dblClkH / 2) {
				msg = dblMsg;
				g_lastBtnTick[idx] = 0;
			} else {
				g_lastBtnTick[idx] = tick;
				g_lastBtnPos[idx] = pt;
			}
		} else {
			g_lastBtnTick[idx] = tick;
			g_lastBtnPos[idx] = pt;
		}
		WPARAM wp = CurrentKeyFlags();
		if (xBtn) wp = MAKEWPARAM((WORD)wp, xBtn);
		PostMessageA(w, msg, wp, lp);
	} else {
		g_mkFlags &= ~mkBit;
		WPARAM wp = CurrentKeyFlags();
		if (xBtn) wp = MAKEWPARAM((WORD)wp, xBtn);
		PostMessageA(w, upMsg, wp, lp);
	}
}

static void PostLegacyButtonsAndWheel(USHORT flags, LONG wheel)
{
	HWND w = GetTargetHwnd();
	if (!w) return;
	if (flags & RI_MOUSE_LEFT_BUTTON_DOWN)   PostLegacyButton(w, 0, true,  WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, MK_LBUTTON, 0);
	if (flags & RI_MOUSE_LEFT_BUTTON_UP)     PostLegacyButton(w, 0, false, WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, MK_LBUTTON, 0);
	if (flags & RI_MOUSE_RIGHT_BUTTON_DOWN)  PostLegacyButton(w, 1, true,  WM_RBUTTONDOWN, WM_RBUTTONUP, WM_RBUTTONDBLCLK, MK_RBUTTON, 0);
	if (flags & RI_MOUSE_RIGHT_BUTTON_UP)    PostLegacyButton(w, 1, false, WM_RBUTTONDOWN, WM_RBUTTONUP, WM_RBUTTONDBLCLK, MK_RBUTTON, 0);
	if (flags & RI_MOUSE_MIDDLE_BUTTON_DOWN) PostLegacyButton(w, 2, true,  WM_MBUTTONDOWN, WM_MBUTTONUP, WM_MBUTTONDBLCLK, MK_MBUTTON, 0);
	if (flags & RI_MOUSE_MIDDLE_BUTTON_UP)   PostLegacyButton(w, 2, false, WM_MBUTTONDOWN, WM_MBUTTONUP, WM_MBUTTONDBLCLK, MK_MBUTTON, 0);
	if (flags & RI_MOUSE_BUTTON_4_DOWN)      PostLegacyButton(w, 3, true,  WM_XBUTTONDOWN, WM_XBUTTONUP, WM_XBUTTONDBLCLK, MK_XBUTTON1, XBUTTON1);
	if (flags & RI_MOUSE_BUTTON_4_UP)        PostLegacyButton(w, 3, false, WM_XBUTTONDOWN, WM_XBUTTONUP, WM_XBUTTONDBLCLK, MK_XBUTTON1, XBUTTON1);
	if (flags & RI_MOUSE_BUTTON_5_DOWN)      PostLegacyButton(w, 4, true,  WM_XBUTTONDOWN, WM_XBUTTONUP, WM_XBUTTONDBLCLK, MK_XBUTTON2, XBUTTON2);
	if (flags & RI_MOUSE_BUTTON_5_UP)        PostLegacyButton(w, 4, false, WM_XBUTTONDOWN, WM_XBUTTONUP, WM_XBUTTONDBLCLK, MK_XBUTTON2, XBUTTON2);
	if (wheel != 0) {
		POINT scr = {};
		if (GetCursorPos(&scr))
			PostMessageA(w, WM_MOUSEWHEEL, MAKEWPARAM((WORD)CurrentKeyFlags(), (WORD)(SHORT)wheel), MAKELPARAM(scr.x, scr.y));
	}
}

static inline void AccumButton(Accumulator &s, USHORT flags, USHORT downF, USHORT upF, int bit)
{
	if (flags & downF) {
		InterlockedOr(&s.buttonsDown, 1L << bit);
		InterlockedOr(&s.buttonsLatched, 1L << bit);
	}
	if (flags & upF)
		InterlockedAnd(&s.buttonsDown, ~(1L << bit));
}

static inline void ReleaseButtonsOnly(USHORT flags)
{
	if (!flags) return;
	LONG clearMask = 0;
	if (flags & RI_MOUSE_LEFT_BUTTON_UP)   clearMask |= (1L << 0);
	if (flags & RI_MOUSE_RIGHT_BUTTON_UP)  clearMask |= (1L << 1);
	if (flags & RI_MOUSE_MIDDLE_BUTTON_UP) clearMask |= (1L << 2);
	if (flags & RI_MOUSE_BUTTON_4_UP)      clearMask |= (1L << 3);
	if (flags & RI_MOUSE_BUTTON_5_UP)      clearMask |= (1L << 4);
	if (!clearMask) return;
	for (int i = 0; i < kMaxSlots; ++i) {
		if (!g_slots[i].active) continue;
		InterlockedAnd(&g_slots[i].buttonsDown, ~clearMask);
	}
}

static void TrackPollingRate()
{
	if (g_highPollingDetected) return;
	LONGLONG now = QpcNow();
	if (!g_rateWinStart) {
		g_rateWinStart = now;
		g_rateWinPkts = 1;
		return;
	}
	LONGLONG dtUs = ((now - g_rateWinStart) * 1000000LL) / g_qpcFreq;
	if (dtUs > 250000LL || dtUs < 0) {
		g_rateWinStart = now;
		g_rateWinPkts = 1;
		return;
	}
	++g_rateWinPkts;
	if (dtUs >= 100000LL) {
		int hz = (int)((g_rateWinPkts * 1000000LL) / dtUs);
		if (hz >= kHighPollingHzThreshold) {
			g_highPollingDetected = true;
			Log("HighPollingMouseFix: detected high-polling mouse (~%d Hz) - enabling RIDEV_NOLEGACY during 3D gameplay", hz);
			if (g_rawWnd)
				EnsureRawRegistration(g_rawWnd);
		}
		g_rateWinStart = now;
		g_rateWinPkts = 0;
	}
}

static void HandleRawMouse(const RAWMOUSE &m)
{
	if (InterlockedCompareExchange(&g_fallbackToReal, 0, 0) != 0)
		return;
	USHORT flags = m.usButtonFlags;
	// Capture whether Windows suppressed legacy messages when THIS packet was generated,
	// before CheckGameForeground() potentially transitions RIDEV_NOLEGACY for future packets.
	const bool wasSuppressed = g_legacySuppressed;
	if (!CheckGameForeground()) {
		ReleaseButtonsOnly(flags);
		return;
	}
	InterlockedIncrement(&g_packetsTotal);
	TrackPollingRate();

	LONG dx = 0, dy = 0;
	if (m.usFlags & MOUSE_MOVE_ABSOLUTE) {
		bool vd = (m.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
		int sw = GetSystemMetrics(vd ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
		int sh = GetSystemMetrics(vd ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
		LONG ax = MulDiv(m.lLastX, sw, 65535);
		LONG ay = MulDiv(m.lLastY, sh, 65535);
		if (g_haveAbs) { dx = ax - g_lastAbsX; dy = ay - g_lastAbsY; }
		g_lastAbsX = ax; g_lastAbsY = ay; g_haveAbs = true;
	} else {
		g_haveAbs = false;
		dx = m.lLastX;
		dy = m.lLastY;
	}

	LONG wheel = (flags & RI_MOUSE_WHEEL) ? (SHORT)m.usButtonData : 0;

	for (int i = 0; i < kMaxSlots; ++i) {
		Accumulator &s = g_slots[i];
		if (!s.active) continue;
		if (dx) InterlockedExchangeAdd(&s.x, dx);
		if (dy) InterlockedExchangeAdd(&s.y, dy);
		if (wheel) InterlockedExchangeAdd(&s.wheel, wheel);
		if (flags) {
			AccumButton(s, flags, RI_MOUSE_LEFT_BUTTON_DOWN,   RI_MOUSE_LEFT_BUTTON_UP,   0);
			AccumButton(s, flags, RI_MOUSE_RIGHT_BUTTON_DOWN,  RI_MOUSE_RIGHT_BUTTON_UP,  1);
			AccumButton(s, flags, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, 2);
			AccumButton(s, flags, RI_MOUSE_BUTTON_4_DOWN,      RI_MOUSE_BUTTON_4_UP,      3);
			AccumButton(s, flags, RI_MOUSE_BUTTON_5_DOWN,      RI_MOUSE_BUTTON_5_UP,      4);
		}
	}

	if (wasSuppressed) {
		if (dx || dy) PostLegacyMouseMove();
		if (flags || wheel) PostLegacyButtonsAndWheel(flags, wheel);
	}
}

static void ProcessRawHandle(HRAWINPUT hRaw)
{
	alignas(8) BYTE buf[sizeof(RAWINPUT) + 16] = {};
	UINT sz = sizeof(buf);
	UINT got = GetRawInputData(hRaw, RID_INPUT, buf, &sz, sizeof(RAWINPUTHEADER));
	if (got == (UINT)-1 || got < sizeof(RAWINPUTHEADER)) return;
	const auto *ri = reinterpret_cast<const RAWINPUT *>(buf);
	if (ri->header.dwType == RIM_TYPEMOUSE)
		HandleRawMouse(ri->data.mouse);
}

static LRESULT CALLBACK RawWndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_INPUT) {
		ProcessRawHandle(reinterpret_cast<HRAWINPUT>(lp));
		return DefWindowProcW(wnd, msg, wp, lp);
	}
	if (msg == kMsgSyncTarget) {
		g_lastPostedX = -1;
		g_lastPostedY = -1;
		RefreshTargetMetrics();
		EnsureRawRegistration(wnd);
		return 0;
	}
	if (msg == WM_TIMER && wp == kMaintTimerId) {
		EnsureRawRegistration(wnd);
		RefreshTargetMetrics();
		return 0;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

static DWORD WINAPI RawInputThread(LPVOID)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

	WNDCLASSEXW wc = {};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = RawWndProc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = kRawClassName;
	RegisterClassExW(&wc);

	g_rawWnd = CreateWindowExW(0, kRawClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
	if (!g_rawWnd) {
		SetEvent(g_rawReadyEv);
		return 0;
	}
	if (!RegisterRawMouse(g_rawWnd, false)) {
		DestroyWindow(g_rawWnd);
		g_rawWnd = nullptr;
		SetEvent(g_rawReadyEv);
		return 0;
	}
	SetTimer(g_rawWnd, kMaintTimerId, kMaintTimerMs, nullptr);
	g_rawReady = true;
	SetEvent(g_rawReadyEv);

	MSG msg = {};
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (msg.message == WM_INPUT) {
			ProcessRawHandle(reinterpret_cast<HRAWINPUT>(msg.lParam));
			DefWindowProcW(msg.hwnd, msg.message, msg.wParam, msg.lParam);
			MSG q = {};
			int drained = 0;
			while (drained < kMaxRawDrainPerIter && PeekMessageW(&q, nullptr, WM_INPUT, WM_INPUT, PM_REMOVE)) {
				ProcessRawHandle(reinterpret_cast<HRAWINPUT>(q.lParam));
				DefWindowProcW(q.hwnd, q.message, q.wParam, q.lParam);
				++drained;
			}
			HANDLE ev = reinterpret_cast<HANDLE>((intptr_t)InterlockedCompareExchange(&g_notifyEvAtomic, 0, 0));
			if (ev) SetEvent(ev);
			continue;
		}
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	return 0;
}

static bool EnsureRawThread()
{
	if (InterlockedCompareExchange(&g_rawStarted, 1, 0) != 0)
		return g_rawReady;
	LARGE_INTEGER f = {};
	QueryPerformanceFrequency(&f);
	g_qpcFreq = f.QuadPart ? f.QuadPart : 10000000LL;
	g_rawReadyEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!g_rawReadyEv) return false;
	g_rawThread = CreateThread(nullptr, 0, RawInputThread, nullptr, 0, nullptr);
	if (!g_rawThread) return false;
	WaitForSingleObject(g_rawReadyEv, 3000);
	return g_rawReady;
}

static int AcquireSlot()
{
	for (int i = 0; i < kMaxSlots; ++i) {
		if (InterlockedCompareExchange(&g_slots[i].active, 1, 0) == 0) {
			InterlockedExchange(&g_slots[i].x, 0);
			InterlockedExchange(&g_slots[i].y, 0);
			InterlockedExchange(&g_slots[i].wheel, 0);
			InterlockedExchange(&g_slots[i].buttonsDown, 0);
			InterlockedExchange(&g_slots[i].buttonsLatched, 0);
			return i;
		}
	}
	return -1;
}

static void ReleaseSlot(int slot)
{
	if (slot >= 0 && slot < kMaxSlots)
		InterlockedExchange(&g_slots[slot].active, 0);
}

static void ResetSlot(int slot)
{
	if (slot < 0 || slot >= kMaxSlots) return;
	InterlockedExchange(&g_slots[slot].x, 0);
	InterlockedExchange(&g_slots[slot].y, 0);
	InterlockedExchange(&g_slots[slot].wheel, 0);
	InterlockedExchange(&g_slots[slot].buttonsLatched, 0);
}

struct MouseSample {
	LONG x, y, wheel;
	ULONG buttons;
};

static void TakeSlot(int slot, MouseSample &out)
{
	out = {};
	if (slot < 0 || slot >= kMaxSlots) return;
	Accumulator &s = g_slots[slot];
	out.x = InterlockedExchange(&s.x, 0);
	out.y = InterlockedExchange(&s.y, 0);
	out.wheel = InterlockedExchange(&s.wheel, 0);
	LONG held = InterlockedCompareExchange(&s.buttonsDown, 0, 0);
	LONG latched = InterlockedExchange(&s.buttonsLatched, 0);
	out.buttons = (ULONG)(held | latched);
}

// ---------------------------------------------------------------- COM proxies

template <typename BaseDev>
class RawMouseDevice8 final : public BaseDev {
	using DevCaps = DIDEVCAPS;
	using ObjInst = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                          DIDEVICEOBJECTINSTANCEW, DIDEVICEOBJECTINSTANCEA>::type;
	using DevInst = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                          DIDEVICEINSTANCEW, DIDEVICEINSTANCEA>::type;
	using EffInfo = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                          DIEFFECTINFOW, DIEFFECTINFOA>::type;
	using ActFmt  = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                          DIACTIONFORMATW, DIACTIONFORMATA>::type;
	using ImgInfo = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                          DIDEVICEIMAGEINFOHEADERW, DIDEVICEIMAGEINFOHEADERA>::type;
	using StrPtr  = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                          LPCWSTR, LPCSTR>::type;
	using EnumObjCb = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                            LPDIENUMDEVICEOBJECTSCALLBACKW, LPDIENUMDEVICEOBJECTSCALLBACKA>::type;
	using EnumEffCb = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                            LPDIENUMEFFECTSCALLBACKW, LPDIENUMEFFECTSCALLBACKA>::type;
	using EnumFileCb = typename std::conditional<std::is_same<BaseDev, IDirectInputDevice8W>::value,
	                                             LPDIENUMEFFECTSINFILECALLBACK, LPDIENUMEFFECTSINFILECALLBACK>::type;

	BaseDev *m_real;
	volatile LONG m_refs = 1;
	int m_slot = -1;
	bool m_acquired = false;
	bool m_haveCoop = false;
	bool m_realReady = false;
	HWND m_coopHwnd = nullptr;
	DWORD m_coopFlags = 0;
	ULONG m_prevButtons = 0;
	DWORD m_seq = 0;

	bool UseRealFallback()
	{
		if (m_slot < 0) return true;
		if (!InterlockedCompareExchange(&g_fallbackToReal, 0, 0)) return false;
		if (!m_realReady && m_real) {
			m_realReady = true;
			if (m_haveCoop)
				m_real->SetCooperativeLevel(m_coopHwnd, m_coopFlags);
			if (m_acquired)
				m_real->Acquire();
		}
		return true;
	}

public:
	explicit RawMouseDevice8(BaseDev *real) : m_real(real)
	{
		if (EnsureRawThread())
			m_slot = AcquireSlot();
	}

	~RawMouseDevice8()
	{
		ReleaseSlot(m_slot);
		if (m_real) m_real->Release();
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID *ppv) override
	{
		if (!ppv) return E_POINTER;
		const GUID &selfIid = std::is_same<BaseDev, IDirectInputDevice8W>::value ? kIidDirectInputDevice8W : kIidDirectInputDevice8A;
		if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, selfIid)) {
			AddRef();
			*ppv = static_cast<BaseDev *>(this);
			return S_OK;
		}
		return m_real ? m_real->QueryInterface(riid, ppv) : E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_refs); }
	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG r = (ULONG)InterlockedDecrement(&m_refs);
		if (r == 0) delete this;
		return r;
	}

	HRESULT STDMETHODCALLTYPE GetCapabilities(LPDIDEVCAPS p) override { return m_real ? m_real->GetCapabilities(p) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE EnumObjects(EnumObjCb cb, LPVOID ref, DWORD f) override { return m_real ? m_real->EnumObjects(cb, ref, f) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE GetProperty(REFGUID g, LPDIPROPHEADER p) override { return m_real ? m_real->GetProperty(g, p) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE SetProperty(REFGUID g, LPCDIPROPHEADER p) override { return m_real ? m_real->SetProperty(g, p) : DI_OK; }

	HRESULT STDMETHODCALLTYPE Acquire() override
	{
		EnsureTargetHwndFallback();
		if (UseRealFallback()) {
			m_acquired = true;
			return m_real ? m_real->Acquire() : DIERR_GENERIC;
		}
		if (!m_acquired) {
			ResetSlot(m_slot);
			m_acquired = true;
		}
		return DI_OK;
	}
	HRESULT STDMETHODCALLTYPE Unacquire() override
	{
		m_acquired = false;
		if (UseRealFallback()) return m_real ? m_real->Unacquire() : DI_OK;
		ResetSlot(m_slot);
		return DI_OK;
	}
	HRESULT STDMETHODCALLTYPE GetDeviceState(DWORD cbData, LPVOID lpvData) override
	{
		if (UseRealFallback()) return m_real ? m_real->GetDeviceState(cbData, lpvData) : DIERR_GENERIC;
		if (!lpvData) return E_POINTER;
		if (!m_acquired) return DIERR_NOTACQUIRED;
		if (cbData != sizeof(DIMOUSESTATE) && cbData != sizeof(DIMOUSESTATE2))
			return DIERR_INVALIDPARAM;

		InterlockedExchange(&g_lastPollTick, (LONG)GetTickCount());
		MouseSample s = {};
		TakeSlot(m_slot, s);
		memset(lpvData, 0, cbData);
		auto *ms = static_cast<DIMOUSESTATE *>(lpvData);
		ms->lX = s.x;
		ms->lY = s.y;
		ms->lZ = s.wheel;
		int maxBtns = (cbData == sizeof(DIMOUSESTATE2)) ? kMouseButtons : 4;
		for (int i = 0; i < maxBtns; ++i)
			ms->rgbButtons[i] = (s.buttons & (1u << i)) ? 0x80 : 0x00;
		return DI_OK;
	}
	HRESULT STDMETHODCALLTYPE GetDeviceData(DWORD cbObjectData, LPDIDEVICEOBJECTDATA rgdod, LPDWORD pdwInOut, DWORD dwFlags) override
	{
		if (UseRealFallback()) return m_real ? m_real->GetDeviceData(cbObjectData, rgdod, pdwInOut, dwFlags) : DIERR_GENERIC;
		if (!pdwInOut) return E_POINTER;
		if (!m_acquired) { *pdwInOut = 0; return DIERR_NOTACQUIRED; }
		if (cbObjectData < sizeof(DIDEVICEOBJECTDATA)) { *pdwInOut = 0; return DIERR_INVALIDPARAM; }

		InterlockedExchange(&g_lastPollTick, (LONG)GetTickCount());

		const DWORD cap = *pdwInOut;
		if (dwFlags & DIGDD_PEEK) {
			Accumulator &a = g_slots[m_slot];
			DWORD cnt = (a.x ? 1 : 0) + (a.y ? 1 : 0) + (a.wheel ? 1 : 0);
			*pdwInOut = (cnt < cap) ? cnt : cap;
			return DI_OK;
		}
		MouseSample s = {};
		TakeSlot(m_slot, s);
		DWORD out = 0;
		DWORD ts = GetTickCount();
		auto push = [&](DWORD ofs, DWORD data) {
			if (rgdod && out < cap) {
				auto *d = reinterpret_cast<DIDEVICEOBJECTDATA *>((BYTE *)rgdod + (size_t)out * cbObjectData);
				d->dwOfs = ofs;
				d->dwData = data;
				d->dwTimeStamp = ts;
				d->dwSequence = ++m_seq;
				d->uAppData = 0;
			}
			++out;
		};
		if (s.x)     push(DIMOFS_X, (DWORD)s.x);
		if (s.y)     push(DIMOFS_Y, (DWORD)s.y);
		if (s.wheel) push(DIMOFS_Z, (DWORD)s.wheel);
		static const DWORD kBtnOfs[kMouseButtons] = { DIMOFS_BUTTON0, DIMOFS_BUTTON1, DIMOFS_BUTTON2, DIMOFS_BUTTON3, DIMOFS_BUTTON4 };
		for (int i = 0; i < kMouseButtons; ++i) {
			bool was = (m_prevButtons & (1u << i)) != 0;
			bool now = (s.buttons & (1u << i)) != 0;
			if (was != now) push(kBtnOfs[i], now ? 0x80u : 0u);
		}
		m_prevButtons = s.buttons;
		*pdwInOut = (out < cap) ? out : cap;
		return (out > cap) ? DI_BUFFEROVERFLOW : DI_OK;
	}
	HRESULT STDMETHODCALLTYPE SetDataFormat(LPCDIDATAFORMAT p) override { return m_real ? m_real->SetDataFormat(p) : DI_OK; }
	HRESULT STDMETHODCALLTYPE SetEventNotification(HANDLE h) override
	{
		InterlockedExchange(&g_notifyEvAtomic, (LONG)(intptr_t)h);
		return DI_OK;
	}
	HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND hwnd, DWORD flags) override
	{
		SetTargetHwnd(hwnd);
		m_coopHwnd = hwnd;
		m_coopFlags = flags;
		m_haveCoop = true;
		if (UseRealFallback())
			return m_real ? m_real->SetCooperativeLevel(hwnd, flags) : DI_OK;
		// Do not forward to m_real: avoids DINPUT8.dll installing its WndProc subclass on the game window for mouse.
		return DI_OK;
	}
	HRESULT STDMETHODCALLTYPE GetObjectInfo(ObjInst *p, DWORD o, DWORD h) override { return m_real ? m_real->GetObjectInfo(p, o, h) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE GetDeviceInfo(DevInst *p) override { return m_real ? m_real->GetDeviceInfo(p) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE RunControlPanel(HWND h, DWORD f) override { return m_real ? m_real->RunControlPanel(h, f) : DI_OK; }
	HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE i, DWORD v, REFGUID g) override { return m_real ? m_real->Initialize(i, v, g) : DI_OK; }
	HRESULT STDMETHODCALLTYPE CreateEffect(REFGUID g, LPCDIEFFECT e, LPDIRECTINPUTEFFECT *o, LPUNKNOWN u) override { return m_real ? m_real->CreateEffect(g, e, o, u) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE EnumEffects(EnumEffCb cb, LPVOID r, DWORD t) override { return m_real ? m_real->EnumEffects(cb, r, t) : DI_OK; }
	HRESULT STDMETHODCALLTYPE GetEffectInfo(EffInfo *p, REFGUID g) override { return m_real ? m_real->GetEffectInfo(p, g) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE GetForceFeedbackState(LPDWORD p) override { return m_real ? m_real->GetForceFeedbackState(p) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE SendForceFeedbackCommand(DWORD f) override { return m_real ? m_real->SendForceFeedbackCommand(f) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE EnumCreatedEffectObjects(LPDIENUMCREATEDEFFECTOBJECTSCALLBACK cb, LPVOID r, DWORD f) override { return m_real ? m_real->EnumCreatedEffectObjects(cb, r, f) : DI_OK; }
	HRESULT STDMETHODCALLTYPE Escape(LPDIEFFESCAPE p) override { return m_real ? m_real->Escape(p) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE Poll() override
	{
		if (UseRealFallback()) return m_real ? m_real->Poll() : DIERR_GENERIC;
		return m_acquired ? DI_OK : DIERR_NOTACQUIRED;
	}
	HRESULT STDMETHODCALLTYPE SendDeviceData(DWORD a, LPCDIDEVICEOBJECTDATA b, LPDWORD c, DWORD d) override { return m_real ? m_real->SendDeviceData(a, b, c, d) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE EnumEffectsInFile(StrPtr f, EnumFileCb cb, LPVOID r, DWORD fl) override { return m_real ? m_real->EnumEffectsInFile(f, cb, r, fl) : DI_OK; }
	HRESULT STDMETHODCALLTYPE WriteEffectToFile(StrPtr f, DWORD e, LPDIFILEEFFECT p, DWORD fl) override { return m_real ? m_real->WriteEffectToFile(f, e, p, fl) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE BuildActionMap(ActFmt *a, StrPtr u, DWORD f) override { return m_real ? m_real->BuildActionMap(a, u, f) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE SetActionMap(ActFmt *a, StrPtr u, DWORD f) override { return m_real ? m_real->SetActionMap(a, u, f) : E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE GetImageInfo(ImgInfo *p) override { return m_real ? m_real->GetImageInfo(p) : E_NOTIMPL; }
};

template <typename BaseDI, typename BaseDev>
class RawDirectInput8 final : public BaseDI {
	using EnumDevCb = typename std::conditional<std::is_same<BaseDI, IDirectInput8W>::value,
	                                            LPDIENUMDEVICESCALLBACKW, LPDIENUMDEVICESCALLBACKA>::type;
	using EnumSemCb = typename std::conditional<std::is_same<BaseDI, IDirectInput8W>::value,
	                                            LPDIENUMDEVICESBYSEMANTICSCBW, LPDIENUMDEVICESBYSEMANTICSCBA>::type;
	using ActFmt    = typename std::conditional<std::is_same<BaseDI, IDirectInput8W>::value,
	                                            DIACTIONFORMATW, DIACTIONFORMATA>::type;
	using CfgParams = typename std::conditional<std::is_same<BaseDI, IDirectInput8W>::value,
	                                            LPDICONFIGUREDEVICESPARAMSW, LPDICONFIGUREDEVICESPARAMSA>::type;
	using StrPtr    = typename std::conditional<std::is_same<BaseDI, IDirectInput8W>::value,
	                                            LPCWSTR, LPCSTR>::type;

	BaseDI *m_real;
	volatile LONG m_refs = 1;

public:
	explicit RawDirectInput8(BaseDI *real) : m_real(real) {}
	~RawDirectInput8() { if (m_real) m_real->Release(); }

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, LPVOID *ppv) override
	{
		if (!ppv) return E_POINTER;
		const GUID &selfIid = std::is_same<BaseDI, IDirectInput8W>::value ? kIidDirectInput8W : kIidDirectInput8A;
		if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, selfIid)) {
			AddRef();
			*ppv = static_cast<BaseDI *>(this);
			return S_OK;
		}
		return m_real ? m_real->QueryInterface(riid, ppv) : E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_refs); }
	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG r = (ULONG)InterlockedDecrement(&m_refs);
		if (r == 0) delete this;
		return r;
	}

	HRESULT STDMETHODCALLTYPE CreateDevice(REFGUID rguid, BaseDev **lplpDevice, LPUNKNOWN pUnkOuter) override
	{
		HRESULT hr = m_real ? m_real->CreateDevice(rguid, lplpDevice, pUnkOuter) : DIERR_GENERIC;
		if (SUCCEEDED(hr) && lplpDevice && *lplpDevice && pUnkOuter == nullptr && IsEqualGUID(rguid, kGuidSysMouse)) {
			auto *proxy = new (std::nothrow) RawMouseDevice8<BaseDev>(*lplpDevice);
			if (proxy) {
				*lplpDevice = proxy;
				Log("HighPollingMouseFix: DirectInput8 SysMouse offloaded to Raw Input thread (auto RIDEV_NOLEGACY >=1400 Hz)");
			}
		}
		return hr;
	}
	HRESULT STDMETHODCALLTYPE EnumDevices(DWORD a, EnumDevCb b, LPVOID c, DWORD d) override { return m_real ? m_real->EnumDevices(a, b, c, d) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE GetDeviceStatus(REFGUID g) override { return m_real ? m_real->GetDeviceStatus(g) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE RunControlPanel(HWND h, DWORD f) override { return m_real ? m_real->RunControlPanel(h, f) : DI_OK; }
	HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE i, DWORD v) override { return m_real ? m_real->Initialize(i, v) : DI_OK; }
	HRESULT STDMETHODCALLTYPE FindDevice(REFGUID g, StrPtr n, LPGUID o) override { return m_real ? m_real->FindDevice(g, n, o) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE EnumDevicesBySemantics(StrPtr u, ActFmt *a, EnumSemCb c, LPVOID r, DWORD f) override { return m_real ? m_real->EnumDevicesBySemantics(u, a, c, r, f) : DIERR_GENERIC; }
	HRESULT STDMETHODCALLTYPE ConfigureDevices(LPDICONFIGUREDEVICESCALLBACK c, CfgParams p, DWORD f, LPVOID r) override { return m_real ? m_real->ConfigureDevices(c, p, f, r) : DIERR_GENERIC; }
};

static HRESULT WINAPI hkDirectInput8Create(HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID *ppvOut, LPUNKNOWN punkOuter);

static bool TryHotpatchDInput8Export(void *fnAddr, bool fromLdrNotify)
{
	if (!fnAddr) return false;
	if (InterlockedCompareExchange(&g_dinputHotpatched, 1, 0) != 0)
		return true;

	BYTE *p = (BYTE *)fnAddr;
	static const BYTE kPrologue[5] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC };
	if (!SafeMemMatch(p, kPrologue, 5)) {
		InterlockedExchange(&g_dinputHotpatched, 0);
		return false;
	}
	BYTE pad[5] = {};
	if (!SafeReadBytes(p - 5, pad, 5)) {
		InterlockedExchange(&g_dinputHotpatched, 0);
		return false;
	}
	for (int i = 0; i < 5; ++i) {
		if (pad[i] != 0x90 && pad[i] != 0xCC) {
			InterlockedExchange(&g_dinputHotpatched, 0);
			return false;
		}
	}

	g_hotpatchOrig = (DirectInput8Create_t)(p + 2);
	if (!oDirectInput8Create)
		oDirectInput8Create = g_hotpatchOrig;

	BYTE jmp5[5] = { 0xE9 };
	int32_t rel = (int32_t)((uintptr_t)&hkDirectInput8Create - (uintptr_t)p);
	memcpy(jmp5 + 1, &rel, 4);
	BYTE shortJmp[2] = { 0xEB, 0xF9 };
	if (PatchBytes((DWORD)(p - 5), pad, jmp5, 5) && PatchBytes((DWORD)p, kPrologue, shortJmp, 2)) {
		if (fromLdrNotify)
			InterlockedExchange(&g_hotpatchedViaLdr, 1);
		else
			Log("HighPollingMouseFix: hotpatched dinput8!DirectInput8Create");
		return true;
	}

	g_hotpatchOrig = nullptr;
	InterlockedExchange(&g_dinputHotpatched, 0);
	return false;
}

static bool IsDInput8BaseName(const LdrUnicodeString *name)
{
	if (!name || !name->Buffer || name->Length != 11 * sizeof(wchar_t))
		return false;
	static const wchar_t kTarget[11] = { L'd', L'i', L'n', L'p', L'u', L't', L'8', L'.', L'd', L'l', L'l' };
	for (int i = 0; i < 11; ++i) {
		wchar_t c = name->Buffer[i];
		if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
		if (c != kTarget[i]) return false;
	}
	return true;
}

static const wchar_t *FindConflictingPollingMod()
{
	static const wchar_t *const kMods[] = {
		L"HighPollingRateFix.asi",
		L"HighPollingRateFix_by_SR_team.asi",
		L"RawInput.asi",
		L"RawInputMouse.asi",
		L"MouseFixRawInput.asi",
	};
	for (const wchar_t *m : kMods) {
		if (GetModuleHandleW(m))
			return m;
	}
	return nullptr;
}

static bool IsDirectInput8CreateAlreadyHooked(void *fnAddr)
{
	if (!fnAddr) return false;
	BYTE b[2] = {};
	if (!SafeReadBytes(fnAddr, b, 2)) return false;
	if (b[0] == 0xE9 || b[0] == 0xEB) return true;
	if (b[0] == 0xFF && b[1] == 0x25) return true;
	return false;
}

static VOID CALLBACK OnDllNotify(ULONG reason, const LdrDllLoadedData *data, PVOID)
{
	if (reason != kLdrDllLoaded || !data || !data->DllBase) return;
	if (!IsDInput8BaseName(data->BaseDllName)) return;
	if (FindConflictingPollingMod()) return;
	void *fn = (void *)GetProcAddress((HMODULE)data->DllBase, "DirectInput8Create");
	if (fn && !IsDirectInput8CreateAlreadyHooked(fn))
		TryHotpatchDInput8Export(fn, true);
}

static HRESULT WINAPI hkDirectInput8Create(HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID *ppvOut, LPUNKNOWN punkOuter)
{
	// Reentrancy guard: if another mod hooked 0x8E3EC4 and forwards to dinput8!DirectInput8Create,
	// let the inner call pass straight to the real export without double-wrapping.
	if (t_inDirectInputCreate > 0) {
		DirectInput8Create_t raw = g_hotpatchOrig ? g_hotpatchOrig : oDirectInput8Create;
		return raw ? raw(hinst, dwVersion, riidltf, ppvOut, punkOuter) : E_FAIL;
	}

	DirectInput8Create_t target = g_hotpatchOrig ? g_hotpatchOrig : oDirectInput8Create;
	if (!target) {
		HMODULE hm = LoadLibraryA("dinput8.dll");
		void *fn = hm ? (void *)GetProcAddress(hm, "DirectInput8Create") : nullptr;
		if (!fn) return E_FAIL;
		oDirectInput8Create = (DirectInput8Create_t)fn;
		TryHotpatchDInput8Export(fn, false);
		target = g_hotpatchOrig ? g_hotpatchOrig : oDirectInput8Create;
	}
	if (InterlockedExchange(&g_hotpatchedViaLdr, 0) != 0)
		Log("HighPollingMouseFix: hotpatched dinput8!DirectInput8Create (via LdrNotify)");

	t_inDirectInputCreate++;
	HRESULT hr = target(hinst, dwVersion, riidltf, ppvOut, punkOuter);
	t_inDirectInputCreate--;

	if (FAILED(hr) || !ppvOut || !*ppvOut || punkOuter != nullptr)
		return hr;
	if (FindConflictingPollingMod())
		return hr;

	if (IsEqualIID(riidltf, kIidDirectInput8A)) {
		auto *w = new (std::nothrow) RawDirectInput8<IDirectInput8A, IDirectInputDevice8A>(static_cast<IDirectInput8A *>(*ppvOut));
		if (w) *ppvOut = w;
	} else if (IsEqualIID(riidltf, kIidDirectInput8W)) {
		auto *w = new (std::nothrow) RawDirectInput8<IDirectInput8W, IDirectInputDevice8W>(static_cast<IDirectInput8W *>(*ppvOut));
		if (w) *ppvOut = w;
	}
	return hr;
}

static void Load(const Ini &) {}

static void Apply()
{
	if (const wchar_t *conflict = FindConflictingPollingMod()) {
		char nameA[128] = {};
		WideCharToMultiByte(CP_UTF8, 0, conflict, -1, nameA, (int)sizeof(nameA), nullptr, nullptr);
		Log("HighPollingMouseFix: skipped (conflicting mod %s already loaded)", nameA);
		return;
	}

	// Check if dinput8!DirectInput8Create is already detoured by another mod (e.g. external polling fix).
	HMODULE hmDInput = nullptr;
	wchar_t sysPath[MAX_PATH] = {};
	UINT sysLen = GetSystemDirectoryW(sysPath, MAX_PATH);
	if (sysLen > 0 && sysLen + 14 < MAX_PATH) {
		lstrcatW(sysPath, L"\\dinput8.dll");
		hmDInput = GetModuleHandleW(sysPath);
	}
	if (!hmDInput)
		hmDInput = GetModuleHandleW(L"dinput8.dll");
	void *dinputFn = hmDInput ? (void *)GetProcAddress(hmDInput, "DirectInput8Create") : nullptr;
	if (IsDirectInput8CreateAlreadyHooked(dinputFn)) {
		Log("HighPollingMouseFix: skipped (dinput8!DirectInput8Create already hooked by another plugin)");
		return;
	}

	void *cur = nullptr;
	if (SafeReadBytes((const void *)kDelayIatDirectInput8Create, &cur, 4) && cur) {
		if (cur != (void *)kDelayThunkDirectInput8Create && cur != dinputFn) {
			Log("HighPollingMouseFix: skipped (DirectInput8Create delay-IAT already hooked at %p)", cur);
			return;
		}
		// Safe inside DllMain: only patches GTA:SA's delay-load IAT slot (no LoadLibrary under loader lock).
		void *hook = (void *)&hkDirectInput8Create;
		if (cur != (void *)kDelayThunkDirectInput8Create)
			oDirectInput8Create = (DirectInput8Create_t)cur;
		g_fixHighPollingMouseFix.active = PatchBytes(kDelayIatDirectInput8Create, &cur, &hook, 4);
	}

	// Hotpatch system dinput8.dll immediately if already mapped (e.g. dinput8 ASI loader or earlier plugin),
	// and register an LdrDllNotification so any later load (SilentPatchSA.asi, SAMPFUNCS, samp.dll, etc.)
	// is hotpatched synchronously before DirectInput8Create can ever be called.
	bool hotNow = dinputFn ? TryHotpatchDInput8Export(dinputFn, false) : false;

	bool ldrOk = false;
	if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
		auto regFn = (LdrRegisterDllNotification_t)GetProcAddress(ntdll, "LdrRegisterDllNotification");
		if (regFn && regFn(0, OnDllNotify, nullptr, &g_ldrCookie) == 0)
			ldrOk = true;
	}
	if (hotNow || ldrOk)
		g_fixHighPollingMouseFix.active = true;

	Log("HighPollingMouseFix: ready (delayIAT=%d, hotpatchNow=%d, ldrNotify=%d)",
	    (int)(cur != nullptr), (int)hotNow, (int)ldrOk);
}

static void Report(std::string &out, double secs)
{
	LONG pkts = InterlockedExchange(&g_packetsTotal, 0);
	if (pkts > 0 && secs > 0.0)
		Appendf(out, Tr("HighPollingMouseFix: %.0f пакетов мыши/с вне главного потока\n",
		                "HighPollingMouseFix: %.0f mouse packets/s off main thread\n"),
		        pkts / secs);
}

} // namespace

Fix g_fixHighPollingMouseFix = {
	.section = "HighPollingMouseFix",
	.title = "Фикс фризов мышей 2000–8000 Гц (Raw Input)",
	.gain = "убирает фризы 150–370 мс",
	.summary = "Убирает жёсткие фризы при движении мыши 2000/4000/8000 Гц в GTA:SA и SA-MP.",
	.details = "На мышах с частотой опроса 2000–8000 Гц стандартный DirectInput8 (DINPUT8.dll) и поток "
	           "устаревших WM_MOUSEMOVE/CoreMessaging забивают главный поток GTA:SA — один вызов PeekMessageA "
	           "зависает в ядре Windows на 150–370 мс на каждый взмах мышкой.\n\n"
	           "Фикс переносит чтение мыши в отдельный фоновый поток Raw Input с флагом RIDEV_NOLEGACY и "
	           "отдаёт дельты игре за наносекунды через атомарные счётчики, а для меню/чата/ImGui шлёт "
	           "аккуратный WM_MOUSEMOVE не чаще 500 Гц. Чувствительность и клики не меняются.",
	.load = Load,
	.gta = true,
	.atStart = Apply,
	.report = Report,
};
