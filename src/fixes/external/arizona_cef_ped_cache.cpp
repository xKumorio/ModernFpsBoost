// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [ArizonaCefPedCache] On Arizona RP, libcef.asi exports libPED::findPed(void *ped) which finds a
// ped's player ID by looping over all 1000 player slots (0..999) and invoking a virtual std::function
// predicate on every slot. On crowded scenes (Central Market: 50-95 players + NPCs) this runs every
// frame during 2D HUD / nametag rendering.
//
// Hooks libcef.asi's exported ?findPed@libPED@@YAFPAX@Z by export name (zero hardcoded RVAs) and
// caches positive matches with live O(1) verification via ?findPedFromId@libPED@@YAPAXF@Z (never
// stale). Non-CEF peds (NPCs/actors/local ped) that stay absent for >=100 ms across polls are
// negatively cached for 200 ms to avoid 1000-iteration miss scans.

#include <stdint.h>
#include <string.h>

#include "../registry.h"

namespace {

using FindPed_t       = int16_t(__cdecl *)(void *ped);
using FindPedFromId_t = void *(__cdecl *)(int16_t id);

struct CefPedSlot {
	void   *ped;
	int16_t id;        // >= 0: verified via findPedFromId(id) == ped; < 0: negative tracking
	uint8_t negHits;
	DWORD   negFirstAt;
	DWORD   negCachedAt;
};

static constexpr uint32_t kCacheSize = 256;
static constexpr uint32_t kCacheMask = kCacheSize - 1;

static CefPedSlot      g_slots[kCacheSize];
static FindPed_t       g_origFindPed;
static FindPedFromId_t g_findPedFromId;
static BYTE           *g_tramp;
static unsigned        g_calls, g_hits;
static bool            g_done;
static int             g_tries;

static inline uint32_t HashPed(void *ped)
{
	uintptr_t v = (uintptr_t)ped;
	return (uint32_t)((v >> 6) ^ (v >> 14) ^ (v >> 21)) & kCacheMask;
}

static int16_t __cdecl hkFindPed(void *ped)
{
	if (!ped || GetCurrentThreadId() != g_mainThread)
		return g_origFindPed(ped);

	g_calls++;
	CefPedSlot &s = g_slots[HashPed(ped)];
	if (s.ped == ped) {
		if (s.id >= 0) {
			// O(1) live verification via exported findPedFromId: zero staleness, zero hardcoded offsets.
			if (g_findPedFromId(s.id) == ped) {
				g_hits++;
				return s.id;
			}
			// Slot changed/despawned; fall through to authoritative lookup
			s.id = -1;
			s.negHits = 0;
		} else if (s.negCachedAt) {
			const DWORD now = TimeMs();
			if (now - s.negCachedAt < Jitter((DWORD)(uintptr_t)ped, 200)) {
				g_hits++;
				return -1;
			}
			s.negCachedAt = 0;
		}
	}

	const int16_t res = g_origFindPed(ped);
	if (res >= 0) {
		s.ped = ped;
		s.id = res;
		s.negHits = 0;
		s.negFirstAt = 0;
		s.negCachedAt = 0;
		return res;
	}

	// Negative result (-1): promote to short 200 ms cache only after the same ped has been absent
	// across repeated polls spanning >=100 ms (protects newly spawning players while silencing NPCs).
	const DWORD now = TimeMs();
	if (s.ped == ped && s.id < 0) {
		if (s.negHits < 255) s.negHits++;
		if (s.negHits >= 2 && (now - s.negFirstAt) >= 100)
			s.negCachedAt = now;
	} else {
		s.ped = ped;
		s.id = -1;
		s.negHits = 1;
		s.negFirstAt = now;
		s.negCachedAt = 0;
	}
	return -1;
}

// Returns safe stolen prologue length (>= 5 bytes, zero relative operands) for MSVC x86 functions, or 0.
static size_t MeasureSafePrologue(const BYTE *fn)
{
	if (!fn || !IsReadableRange(fn, 16)) return 0;
	// Already hooked
	if (fn[0] == 0xE9 || fn[0] == 0xEB) return 0;

	// Hotpatch prologue: 8B FF 55 8B EC (mov edi, edi; push ebp; mov ebp, esp) -> 5 bytes
	if (fn[0] == 0x8B && fn[1] == 0xFF && fn[2] == 0x55 && fn[3] == 0x8B && fn[4] == 0xEC)
		return 5;

	// Standard MSVC prologue: 55 8B EC ...
	if (fn[0] == 0x55 && fn[1] == 0x8B && fn[2] == 0xEC) {
		// 6A imm8 (push -1 for SEH frame) -> 3 + 2 = 5 bytes
		if (fn[3] == 0x6A) return 5;
		// 83 EC imm8 (sub esp, imm8) -> 3 + 3 = 6 bytes
		if (fn[3] == 0x83 && fn[4] == 0xEC) return 6;
		// 81 EC imm32 (sub esp, imm32) -> 3 + 6 = 9 bytes
		if (fn[3] == 0x81 && fn[4] == 0xEC) return 9;
		// Two single-byte reg pushes (push ebx/esi/edi/ecx) -> 3 + 2 = 5 bytes
		auto isPushReg = [](BYTE b) { return b >= 0x50 && b <= 0x57; };
		if (isPushReg(fn[3]) && isPushReg(fn[4])) return 5;
	}
	return 0;
}

static void TryPatch(bool finalTry)
{
	if (g_done || !g_fixArizonaCefPedCache.enabled) return;

	HMODULE mod = GetModuleHandleA("libcef.asi");
	if (!mod) {
		if (finalTry) {
			g_done = true;
			Log("ArizonaCefPedCache: libcef.asi not loaded - skipped");
		}
		return;
	}

	g_done = true;
	BYTE *fnFind = (BYTE *)GetProcAddress(mod, "?findPed@libPED@@YAFPAX@Z");
	BYTE *fnFrom = (BYTE *)GetProcAddress(mod, "?findPedFromId@libPED@@YAPAXF@Z");
	if (!fnFind || !fnFrom) {
		Log("ArizonaCefPedCache: libPED exports not found in libcef.asi - skipped");
		return;
	}

	const size_t stolen = MeasureSafePrologue(fnFind);
	if (!stolen || stolen > 16) {
		Log("ArizonaCefPedCache: libPED::findPed prologue mismatch (%02X %02X %02X %02X %02X) - skipped",
		    fnFind[0], fnFind[1], fnFind[2], fnFind[3], fnFind[4]);
		return;
	}

	g_tramp = (BYTE *)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!g_tramp) {
		Log("ArizonaCefPedCache: failed to allocate trampoline");
		return;
	}
	memcpy(g_tramp, fnFind, stolen);
	g_tramp[stolen] = 0xE9;
	*(int32_t *)(g_tramp + stolen + 1) = Rel32(g_tramp + stolen, fnFind + stolen);
	FlushInstructionCache(GetCurrentProcess(), g_tramp, stolen + 5);

	g_origFindPed = (FindPed_t)g_tramp;
	g_findPedFromId = (FindPedFromId_t)fnFrom;

	BYTE patch[16];
	memset(patch, 0x90, stolen);
	patch[0] = 0xE9;
	*(int32_t *)(patch + 1) = Rel32(fnFind, (const void *)hkFindPed);

	BYTE *addrs[1] = { fnFind };
	const void *data[1] = { patch };
	size_t sizes[1] = { stolen };
	if (!PatchMainThread(addrs, data, sizes, 1)) {
		VirtualFree(g_tramp, 0, MEM_RELEASE);
		g_tramp = nullptr;
		g_origFindPed = nullptr;
		g_findPedFromId = nullptr;
		Log("ArizonaCefPedCache: failed to patch libcef.asi!libPED::findPed");
		return;
	}

	g_fixArizonaCefPedCache.active = true;
	Log("ArizonaCefPedCache: libcef.asi!libPED::findPed hooked at +%05lX (stolen=%u, self-verified via findPedFromId)",
	    (DWORD)(fnFind - (BYTE *)mod), (unsigned)stolen);
}

static void Start()
{
	TryPatch(false);
}

static void Report(std::string &out, double secs)
{
	if (g_calls)
		Appendf(out, Tr("ArizonaCefPedCache: %.0f%% из %.0f поисков/с из кеша\n",
		                "ArizonaCefPedCache: %.0f%% of %.0f lookups/s from cache\n"),
		        100.0 * g_hits / g_calls, g_calls / secs);
	g_calls = g_hits = 0;
}

} // namespace

void ArizonaCefPedCacheTick()
{
	if (g_done || !g_fixArizonaCefPedCache.enabled) return;
	TryPatch(++g_tries >= 60);
}

Fix g_fixArizonaCefPedCache = {
	.section = "ArizonaCefPedCache",
	.title = "Кеш поиска педов CEF (Arizona)",
	.gain = "-0.5–1% кадра",
	.summary = "Кеширует libPED::findPed в libcef.asi с мгновенной перепроверкой O(1) через findPedFromId вместо перебора 1000 слотов.",
	.details = "На Arizona модуль libcef.asi при отрисовке HUD/ников вызывает экспортируемую функцию libPED::findPed(CPed*), которая каждый раз линейно перебирает все 1000 слотов игроков с виртуальным вызовом std::function.\n\n"
	           "Фикс перехватывает libPED::findPed по имени экспорта (без привязки к смещениям) и кеширует ID игрока с живой O(1)-проверкой через libPED::findPedFromId (никогда не устаревает), а для NPC и локального педа включает короткий негативный кеш.",
	.defaultOn = true,
	.arizonaOnly = true,
	.atStart = Start,
	.report = Report,
};
