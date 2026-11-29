// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [ArizonaChatLosCache] On Arizona RP, _chat.asi replaces SA-MP's 3D text labels and player nametags
// with its own renderer, bypassing SA-MP's ScriptCommand 06BD path (and thus NametagLOSCache). Every
// frame on crowded scenes (Central Market: hundreds of 3D stall labels + 50-95 players), _chat.asi
// calls CWorld::GetIsLineOfSightClear (0x56A490) through its internal thunk for every label and ped.
//
// Pattern-scans _chat.asi's executable section for its 0x0056A490 jump thunk (zero hardcoded RVAs)
// and caches ray results for cache_ms while camera and target stay in the same 0.5 m cell.

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "../registry.h"

namespace {

static constexpr DWORD kGetIsLineOfSightClear = 0x0056A490u;

using GetIsLineOfSightClear_t = bool(__cdecl *)(
	const float *origin, const float *target,
	bool buildings, bool vehicles, bool peds, bool objects, bool dummies,
	bool seeThrough, bool ignoreCamera);

static int g_cacheMs = 100;
static unsigned g_calls, g_hits;
static bool g_done;
static int g_tries;

struct AzLosSlot {
	int key[7];
	DWORD time;
	bool result;
	bool used;
};
static AzLosSlot g_los[2048];

static bool __cdecl hkChatLosClear(
	const float *origin, const float *target,
	bool buildings, bool vehicles, bool peds, bool objects, bool dummies,
	bool seeThrough, bool ignoreCamera)
{
	auto orig = (GetIsLineOfSightClear_t)kGetIsLineOfSightClear;
	if (g_cacheMs <= 0 || !origin || !target)
		return orig(origin, target, buildings, vehicles, peds, objects, dummies, seeThrough, ignoreCamera);

	g_calls++;
	const int flags = (buildings ? 1 : 0) | (vehicles ? 2 : 0) | (peds ? 4 : 0) |
	                  (objects ? 8 : 0) | (dummies ? 16 : 0) | (seeThrough ? 32 : 0) |
	                  (ignoreCamera ? 64 : 0);
	const int key[7] = {
		(int)floorf(origin[0] * 2.0f), (int)floorf(origin[1] * 2.0f), (int)floorf(origin[2] * 2.0f),
		(int)floorf(target[0] * 2.0f), (int)floorf(target[1] * 2.0f), (int)floorf(target[2] * 2.0f),
		flags,
	};
	uint32_t h = 2166136261u;
	for (int k : key) h = (h ^ (uint32_t)k) * 16777619u;

	AzLosSlot &s = g_los[h & 2047u];
	const DWORD now = TimeMs();
	if (s.used && now - s.time < Jitter((DWORD)&s, (DWORD)g_cacheMs) && !memcmp(s.key, key, sizeof(key))) {
		g_hits++;
		return s.result;
	}

	const bool r = orig(origin, target, buildings, vehicles, peds, objects, dummies, seeThrough, ignoreCamera);
	memcpy(s.key, key, sizeof(key));
	s.time = now;
	s.result = r;
	s.used = true;
	return r;
}

static BYTE *FindLosImmInChat(HMODULE mod)
{
	BYTE *base = (BYTE *)mod;
	BYTE *end  = ModuleEnd(mod);
	if (!base || !end || end <= base) return nullptr;

	// Pattern 1: 55 8B EC B8 90 A4 56 00 5D FF E0 (push ebp; mov ebp,esp; mov eax,0x56A490; pop ebp; jmp eax)
	static const BYTE kPat1[11] = { 0x55, 0x8B, 0xEC, 0xB8, 0x90, 0xA4, 0x56, 0x00, 0x5D, 0xFF, 0xE0 };
	// Pattern 2: B8 90 A4 56 00 FF E0 (mov eax,0x56A490; jmp eax)
	static const BYTE kPat2[7]  = { 0xB8, 0x90, 0xA4, 0x56, 0x00, 0xFF, 0xE0 };

	BYTE *cur = base;
	while (cur < end) {
		MEMORY_BASIC_INFORMATION mbi = {};
		if (!VirtualQuery(cur, &mbi, sizeof(mbi))) break;
		BYTE *regEnd = (BYTE *)mbi.BaseAddress + mbi.RegionSize;
		if (regEnd <= cur) break;
		if (regEnd > end) regEnd = end;

		if (mbi.State == MEM_COMMIT && IsExecutableReadableProtect(mbi.Protect)) {
			const size_t sz = (size_t)(regEnd - cur);
			for (size_t i = 0; i + sizeof(kPat1) <= sz; i++) {
				if (cur[i] == 0x55 && !memcmp(cur + i, kPat1, sizeof(kPat1)))
					return cur + i + 4;
			}
			for (size_t i = 0; i + sizeof(kPat2) <= sz; i++) {
				if (cur[i] == 0xB8 && !memcmp(cur + i, kPat2, sizeof(kPat2)))
					return cur + i + 1;
			}
		}
		cur = regEnd;
	}
	return nullptr;
}

static void TryPatch(bool finalTry)
{
	if (g_done || !g_fixArizonaChatLosCache.enabled) return;
	if (!IsGta10US()) { g_done = true; return; }

	HMODULE mod = GetModuleHandleA("_chat.asi");
	if (!mod) {
		if (finalTry) {
			g_done = true;
			Log("ArizonaChatLosCache: _chat.asi not loaded - skipped");
		}
		return;
	}

	g_done = true;
	BYTE *immSite = FindLosImmInChat(mod);
	if (!immSite) {
		Log("ArizonaChatLosCache: _chat.asi LOS thunk pattern mismatch - skipped");
		return;
	}

	DWORD expect = kGetIsLineOfSightClear;
	DWORD target = (DWORD)hkChatLosClear;
	if (!IsReadableRange(immSite, 4) || *(const DWORD *)immSite != expect) {
		Log("ArizonaChatLosCache: _chat.asi LOS thunk value mismatch - skipped");
		return;
	}
	BYTE *addrs[1] = { immSite };
	const void *data[1] = { &target };
	size_t sizes[1] = { 4 };
	if (!PatchMainThread(addrs, data, sizes, 1)) {
		Log("ArizonaChatLosCache: failed to patch _chat.asi LOS thunk");
		return;
	}

	g_fixArizonaChatLosCache.active = true;
	Log("ArizonaChatLosCache: _chat.asi LOS thunk hooked at +%05lX (cache_ms=%d)",
	    (DWORD)(immSite - (BYTE *)mod), g_cacheMs);
}

static void Load(const Ini &ini)
{
	g_cacheMs = ini.Int("ArizonaChatLosCache", "cache_ms", 100);
	if (g_cacheMs < 0) g_cacheMs = 0;
	if (g_cacheMs > 500) g_cacheMs = 500;
}

static void Start()
{
	TryPatch(false);
}

static bool Apply(BYTE *)
{
	TryPatch(false);
	return true;
}

static void Report(std::string &out, double secs)
{
	if (g_calls) {
		Appendf(out,
		        Tr("ArizonaChatLosCache: кэшировано %.0f%% из %.0f лучей/с\n",
		           "ArizonaChatLosCache: cached %.0f%% of %.0f LOS rays/s\n"),
		        100.0 * g_hits / g_calls, g_calls / secs);
	}
	g_calls = g_hits = 0;
}

static const Param kParams[] = {
	{ "cache_ms", "Держать ответ, мс", &g_cacheMs, nullptr, 0, 500, true },
};

} // namespace

void ArizonaChatLosCacheTick()
{
	if (g_done || !g_fixArizonaChatLosCache.enabled) return;
	TryPatch(++g_tries >= 20);
}

Fix g_fixArizonaChatLosCache = {
	.section = "ArizonaChatLosCache",
	.title = "Кеш видимости 3D-текстов и ников (Arizona)",
	.gain = "-2–4% кадра",
	.summary = "Кеширует проверки видимости (LOS-лучи) для 3D-текстов и ников в _chat.asi лаунчера Arizona.",
	.details = "На Arizona модуль _chat.asi рисует собственные 3D-тексты (лавки на ЦР, таблички) и ники игроков в обход стандартного SA-MP — поэтому обычный NametagLOSCache его не охватывает. Каждый кадр для сотен 3D-текстов и десятков игроков пускаются лучи CWorld::GetIsLineOfSightClear сквозь всю карту.\n\n"
	           "Фикс по сигнатуре перехватывает вызов 0x56A490 внутри _chat.asi (без жёстких оффсетов) и кеширует ответ на cache_ms, пока камера и точка остаются в той же клетке 0.5 м.",
	.defaultOn = true,
	.load = Load,
	.gta = true,
	.arizonaOnly = true,
	.atStart = Start,
	.atSamp = Apply,
	.report = Report,
	.params = kParams,
	.paramCount = Count(kParams),
};
