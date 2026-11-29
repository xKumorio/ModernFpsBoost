// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [AudioSleepFix] BASS_ChannelPlay (bass.dll, called by moonloader scripts for every sound - gun
// shot, hit) waits for its mixer with Sleep(1) on the calling thread, which is the game's main thread:
// a timer tick, ~1.5 ms per sound, two per shot. On the main thread, short Sleeps whose caller is
// bass.dll become SwitchToThread: the same wait loop, re-checked as soon as the mixer has run instead
// of a tick later. KernelBase!Sleep is hot-patchable (5 x int3 + mov edi, edi): the 2-byte jump goes
// to a long jump.
// That shortens the wait but cannot end it: starting a sound still waits for the mixer thread to take
// it, and when the output has gone quiet that is 10-15 ms of the frame. So MoonLoader's BASS_ChannelPlay
// itself is taken off the game thread: the call is queued, a worker makes it, the script gets TRUE at
// once. A stop, pause or free of a channel whose play is still queued drops the queued play first, and
// "is it active" answers "playing" for it, so a script sees what it would have seen.

#include <intrin.h>

#include "../registry.h"

static DWORD g_sleepCont; // KernelBase!Sleep + 2 (after mov edi, edi)
static BYTE *g_bassLo, *g_bassHi;

static __declspec(noinline) void __stdcall SleepFromCaller(DWORD ms, BYTE *ra)
{
	if (ms - 1 < 5 && GetCurrentThreadId() == g_mainThread) {
		if (!g_bassLo)
			if (HMODULE b = GetModuleHandleA("bass.dll")) {
				g_bassHi = ModuleEnd(b);
				g_bassLo = (BYTE *)b;
			}
		if (ra >= g_bassLo && ra < g_bassHi) {
			SwitchToThread();
			return;
		}
	}
	((void(WINAPI *)(DWORD))g_sleepCont)(ms);
}

static void WINAPI hkSleep(DWORD ms)
{
	SleepFromCaller(ms, (BYTE *)_ReturnAddress());
}

// ---- BASS_ChannelPlay + BASS_Set3DPosition / BASS_Apply3D on a worker thread

struct BassVec3 { float x, y, z; };

static BOOL(WINAPI *oChannelPlay)(DWORD handle, BOOL restart);
static BOOL(WINAPI *oChannelStop)(DWORD handle);
static BOOL(WINAPI *oChannelPause)(DWORD handle);
static BOOL(WINAPI *oStreamFree)(DWORD handle);
static DWORD(WINAPI *oChannelIsActive)(DWORD handle);
static BOOL(WINAPI *oSet3DPosition)(const BassVec3 *pos, const BassVec3 *vel, const BassVec3 *front, const BassVec3 *top);
static void(WINAPI *oApply3D)();
static BOOL(WINAPI *oBassFree)();

struct QueuedPlay {
	DWORD handle;
	BOOL restart;
};
struct Pending3D {
	bool hasPos, hasVel, hasFront, hasTop;
	bool needApply;
	BassVec3 pos, vel, front, top;
};
static CRITICAL_SECTION g_playLock;
static QueuedPlay g_plays[64];
static int g_playN;
static volatile DWORD g_playingNow; // the channel the worker is starting right now
static volatile LONG  g_workerBusy3D;
static Pending3D g_pending3D;
static HANDLE g_playEvent;
static DWORD g_queued, g_queued3D;

static DWORD WINAPI PlayThread(LPVOID)
{
	for (;;) {
		WaitForSingleObject(g_playEvent, INFINITE);
		for (;;) {
			QueuedPlay play = {};
			bool havePlay = false;
			Pending3D p3d = {};
			bool have3d = false;
			EnterCriticalSection(&g_playLock);
			if (g_playN > 0) {
				play = g_plays[0];
				memmove(g_plays, g_plays + 1, --g_playN * sizeof(QueuedPlay));
				g_playingNow = play.handle;
				havePlay = true;
			} else if (g_pending3D.hasPos || g_pending3D.hasVel || g_pending3D.hasFront ||
			           g_pending3D.hasTop || g_pending3D.needApply) {
				p3d = g_pending3D;
				g_pending3D = {};
				InterlockedExchange(&g_workerBusy3D, 1);
				have3d = true;
			}
			LeaveCriticalSection(&g_playLock);
			if (!havePlay && !have3d) break;
			if (havePlay) {
				__try {
					if (oChannelPlay) oChannelPlay(play.handle, play.restart);
				} __except (EXCEPTION_EXECUTE_HANDLER) {}
				g_playingNow = 0;
			} else {
				__try {
					if (oSet3DPosition && (p3d.hasPos || p3d.hasVel || p3d.hasFront || p3d.hasTop)) {
						oSet3DPosition(p3d.hasPos ? &p3d.pos : nullptr,
						               p3d.hasVel ? &p3d.vel : nullptr,
						               p3d.hasFront ? &p3d.front : nullptr,
						               p3d.hasTop ? &p3d.top : nullptr);
					}
					if (oApply3D && p3d.needApply) oApply3D();
				} __except (EXCEPTION_EXECUTE_HANDLER) {}
				InterlockedExchange(&g_workerBusy3D, 0);
			}
		}
	}
	return 0;
}

static bool IsQueued(DWORD handle)
{
	bool queued = g_playingNow == handle;
	EnterCriticalSection(&g_playLock);
	for (int i = 0; i < g_playN; i++) queued |= g_plays[i].handle == handle;
	LeaveCriticalSection(&g_playLock);
	return queued;
}

// before anything that ends a channel: its play must not arrive after it
static void DropQueued(DWORD handle)
{
	EnterCriticalSection(&g_playLock);
	int kept = 0;
	for (int i = 0; i < g_playN; i++)
		if (g_plays[i].handle != handle) g_plays[kept++] = g_plays[i];
	g_playN = kept;
	LeaveCriticalSection(&g_playLock);
	while (g_playingNow == handle) SwitchToThread();
}

static BOOL WINAPI hkChannelPlay(DWORD handle, BOOL restart)
{
	if (GetCurrentThreadId() == g_mainThread) {
		EnterCriticalSection(&g_playLock);
		bool room = g_playN < (int)(sizeof(g_plays) / sizeof(g_plays[0]));
		if (room) g_plays[g_playN++] = { handle, restart };
		LeaveCriticalSection(&g_playLock);
		if (room) {
			g_queued++;
			SetEvent(g_playEvent);
			return TRUE;
		}
	}
	return oChannelPlay(handle, restart);
}

static BOOL WINAPI hkChannelStop(DWORD handle)
{
	DropQueued(handle);
	return oChannelStop(handle);
}

static BOOL WINAPI hkChannelPause(DWORD handle)
{
	DropQueued(handle);
	return oChannelPause(handle);
}

static BOOL WINAPI hkStreamFree(DWORD handle)
{
	DropQueued(handle);
	return oStreamFree(handle);
}

static DWORD WINAPI hkChannelIsActive(DWORD handle)
{
	if (IsQueued(handle)) return 1; // BASS_ACTIVE_PLAYING
	return oChannelIsActive(handle);
}

static BOOL WINAPI hkSet3DPosition(const BassVec3 *pos, const BassVec3 *vel, const BassVec3 *front, const BassVec3 *top)
{
	if (GetCurrentThreadId() == g_mainThread && oSet3DPosition) {
		EnterCriticalSection(&g_playLock);
		if (pos)   { g_pending3D.pos = *pos;     g_pending3D.hasPos = true; }
		if (vel)   { g_pending3D.vel = *vel;     g_pending3D.hasVel = true; }
		if (front) { g_pending3D.front = *front; g_pending3D.hasFront = true; }
		if (top)   { g_pending3D.top = *top;     g_pending3D.hasTop = true; }
		LeaveCriticalSection(&g_playLock);
		g_queued3D++;
		if (!oApply3D) SetEvent(g_playEvent);
		return TRUE;
	}
	return oSet3DPosition ? oSet3DPosition(pos, vel, front, top) : FALSE;
}

static void WINAPI hkApply3D()
{
	if (GetCurrentThreadId() == g_mainThread && oApply3D) {
		EnterCriticalSection(&g_playLock);
		g_pending3D.needApply = true;
		LeaveCriticalSection(&g_playLock);
		SetEvent(g_playEvent);
		return;
	}
	if (oApply3D) oApply3D();
}

static BOOL WINAPI hkBassFree()
{
	EnterCriticalSection(&g_playLock);
	g_playN = 0;
	g_pending3D = {};
	LeaveCriticalSection(&g_playLock);
	while (g_playingNow || InterlockedCompareExchange(&g_workerBusy3D, 0, 0)) SwitchToThread();
	return oBassFree ? oBassFree() : TRUE;
}

static void PlayOffTheGameThread()
{
	HMODULE ml = GetModuleHandleA("MoonLoader.asi");
	if (!ml) return;
	g_playEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
	if (!g_playEvent) return;
	InitializeCriticalSection(&g_playLock);
	// the hooks that keep the order go in first; the play hook last, once the worker exists
	if (!PatchIat(ml, "bass.dll", "BASS_ChannelStop", (void *)hkChannelStop, (void **)&oChannelStop) ||
	    !PatchIat(ml, "bass.dll", "BASS_ChannelPause", (void *)hkChannelPause, (void **)&oChannelPause) ||
	    !PatchIat(ml, "bass.dll", "BASS_StreamFree", (void *)hkStreamFree, (void **)&oStreamFree) ||
	    !PatchIat(ml, "bass.dll", "BASS_ChannelIsActive", (void *)hkChannelIsActive, (void **)&oChannelIsActive)) {
		Log("AudioSleepFix: MoonLoader's BASS imports were not found - sounds start on the game thread as before");
		return;
	}
	PatchIat(ml, "bass.dll", "BASS_Free", (void *)hkBassFree, (void **)&oBassFree);
	HANDLE thread = CreateThread(nullptr, 0, PlayThread, nullptr, 0, nullptr);
	if (!thread) return;
	CloseHandle(thread);
	if (PatchIat(ml, "bass.dll", "BASS_ChannelPlay", (void *)hkChannelPlay, (void **)&oChannelPlay))
		Log("AudioSleepFix: script sounds are started off the game thread");
	bool off3d = PatchIat(ml, "bass.dll", "BASS_Set3DPosition", (void *)hkSet3DPosition, (void **)&oSet3DPosition);
	if (off3d) {
		PatchIat(ml, "bass.dll", "BASS_Apply3D", (void *)hkApply3D, (void **)&oApply3D);
		Log("AudioSleepFix: MoonLoader BASS 3D listener updates offloaded off the game thread");
	}
}

static void Report(std::string &out, double secs)
{
	if (g_queued || g_queued3D)
		Appendf(out, Tr("AudioSleepFix: звуков скриптов %.1f/с, 3D-обновлений %.0f/с вынесено вне потока игры\n", "AudioSleepFix: %.1f script sounds/s, %.0f 3D updates/s offloaded off main thread\n"), g_queued / secs, g_queued3D / secs);
	g_queued = g_queued3D = 0;
}

static bool Apply(BYTE *)
{
	PlayOffTheGameThread();
	HMODULE kb = GetModuleHandleA("kernelbase.dll");
	BYTE *f = kb ? (BYTE *)GetProcAddress(kb, "Sleep") : nullptr;
	if (!f || !IsReadableRange(f - 5, 10) ||
	    f[0] != 0x8B || f[1] != 0xFF || f[2] != 0x55 || f[3] != 0x8B || f[4] != 0xEC) {
		Log("AudioSleepFix: KernelBase!Sleep is not hot-patchable - skipped");
		return true;
	}
	for (int i = -5; i < 0; i++) {
		if (f[i] != 0xCC && f[i] != 0x90) {
			Log("AudioSleepFix: KernelBase!Sleep padding mismatch - skipped");
			return true;
		}
	}
	g_sleepCont = (DWORD)f + 2;
	BYTE jmp[5] = { 0xE9 };
	*(int32_t *)(jmp + 1) = Rel32(f - 5, hkSleep);
	bool patched = false;
	__try {
		DWORD old = 0;
		if (VirtualProtect(f - 5, 7, PAGE_EXECUTE_READWRITE, &old)) {
			memcpy(f - 5, jmp, 5);
			FlushInstructionCache(GetCurrentProcess(), f - 5, 5);
			const short prev = _InterlockedCompareExchange16((volatile short *)f, (short)0xF9EB, (short)0xFF8B);
			VirtualProtect(f - 5, 7, old, &old);
			FlushInstructionCache(GetCurrentProcess(), f - 5, 7);
			patched = (prev == (short)0xFF8B);
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		patched = false;
	}
	if (!patched) {
		Log("AudioSleepFix: KernelBase!Sleep hotpatch failed - skipped");
		return true;
	}
	g_fixAudioSleepFix.active = true;
	Log("AudioSleepFix: BASS waits on the game thread no longer sleep a timer tick");
	return true;
}

Fix g_fixAudioSleepFix = {
	.section = "AudioSleepFix",
	.title = "Звуки скриптов",
	.gain = "без подлагов",
	.summary = "Звуки из Lua (выстрелы, хитсаунды) запускаются вне потока игры и не замораживают кадр.",
	.details = "BASS при запуске каждого звука ждёт свой поток через Sleep(1) прямо в потоке игры, а это минимум тик таймера Windows. В перестрелке кадр прыгает с 6.7 до 13 мс.\n\nВ потоке игры короткие ожидания BASS не спят тик, а сразу перепроверяют готовность. Звук тот же.\n\n"
	           "Сам запуск звука тоже ждёт поток микшера BASS — до 10-15 мс, если звук давно не играл. Поэтому запуск "
	           "звуков MoonLoader вынесен в отдельный поток: скрипт сразу получает ответ, звук стартует тогда же.",
	.atSamp = Apply,
	.report = Report,
};
