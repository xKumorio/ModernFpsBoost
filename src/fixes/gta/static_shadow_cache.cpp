// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [StaticShadowCache] CShadows::StoreStaticShadow (0x70BA00) caches successful shadow projections
// in aStaticShadows[48], but NEVER caches empty results (pFirstBunch == NULL -> returns false).
// On custom-mapped SA-MP/Arizona RP areas (such as the Mine / Quarry with hundreds of glowing
// CObject ores, pickups, and 2dEffect lights), GeneratePolysForStaticShadow only casts onto static
// CBuildings (never CObjects) and/or exhausts the 360-entry poly bunch pool, returning NULL.
// Because NULL entries are never cached, GTA SA re-runs CastShadowEntityXY over thousands of
// quarry collision triangles for every single light/pickup on EVERY frame (up to 60%+ CPU).
//
// Here we hook CShadows::StoreStaticShadow (chaining cleanly over Hoodlum's thunk or any existing
// mod hook):
// 1. If CShadows::RenderStaticShadows (0x708300) is disabled (e.g. NoShadows.asi patches it to RET),
//    skip static shadow polygon generation completely.
// 2. Cache empty (false) results in a 2048-slot 4-way associative table keyed by shadow ID with
//    position/basis/depth matching and staggered TTL (1000..1508 ms). Zero visual change.

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../registry.h"

struct Vec3 { float x, y, z; };

typedef bool(__cdecl *StoreStaticShadowFn)(
	uint32_t id, uint8_t type, void *tex, const Vec3 *coors,
	float fwdX, float fwdY, float sideX, float sideY,
	int16_t brightness, uint8_t red, uint8_t green, uint8_t blue,
	float shadowDepth, float texScale, float maxDist,
	bool bFromTree, float margin);

static const DWORD kStoreStaticShadow   = 0x70BA00;
static const DWORD kRenderStaticShadows = 0x708300;

static StoreStaticShadowFn g_origStore = nullptr;
static int g_ttlMs = 1000;

static constexpr uint32_t kSets = 512;
static constexpr uint32_t kWays = 4;

struct EmptyShadowEntry {
	uint32_t id;
	float    x, y, z;
	float    fx, fy, sx, sy;
	float    depth;
	DWORD    expireMs;
	uint8_t  valid;
};

static EmptyShadowEntry g_cache[kSets][kWays];
static DWORD g_hits = 0;
static DWORD g_misses = 0;
static DWORD g_disabledSkips = 0;

static inline uint32_t HashId(uint32_t id)
{
	id ^= id >> 16;
	id *= 0x85EBCA6Bu;
	id ^= id >> 13;
	return id & (kSets - 1u);
}

static bool __cdecl hkStoreStaticShadow(
	uint32_t id, uint8_t type, void *tex, const Vec3 *coors,
	float fwdX, float fwdY, float sideX, float sideY,
	int16_t brightness, uint8_t red, uint8_t green, uint8_t blue,
	float shadowDepth, float texScale, float maxDist,
	bool bFromTree, float margin)
{
	// If another mod (e.g. NoShadows.asi) patched RenderStaticShadows to RET, polygon casting is pure waste.
	if (*(const volatile BYTE *)kRenderStaticShadows == 0xC3) {
		g_disabledSkips++;
		return true;
	}

	if (!coors || !g_origStore) {
		return g_origStore
			? g_origStore(id, type, tex, coors, fwdX, fwdY, sideX, sideY,
			              brightness, red, green, blue, shadowDepth, texScale, maxDist, bFromTree, margin)
			: true;
	}

	const DWORD now = TimeMs();
	EmptyShadowEntry *set = g_cache[HashId(id)];
	int matchIdx = -1;
	int victimIdx = 0;
	DWORD oldestExpire = 0xFFFFFFFFu;

	for (int w = 0; w < (int)kWays; ++w) {
		const EmptyShadowEntry &e = set[w];
		if (!e.valid) {
			if (victimIdx == 0 && oldestExpire != 0) {
				victimIdx = w;
				oldestExpire = 0;
			}
			continue;
		}
		if (e.id == id) {
			matchIdx = w;
			if ((int32_t)(e.expireMs - now) > 0 &&
			    fabsf(coors->x - e.x) < 0.15f &&
			    fabsf(coors->y - e.y) < 0.15f &&
			    fabsf(coors->z - e.z) < 0.50f &&
			    fabsf(fwdX - e.fx) < 0.05f &&
			    fabsf(fwdY - e.fy) < 0.05f &&
			    fabsf(sideX - e.sx) < 0.05f &&
			    fabsf(sideY - e.sy) < 0.05f &&
			    fabsf(shadowDepth - e.depth) < 0.10f) {
				g_hits++;
				return false;
			}
		} else if (oldestExpire != 0) {
			if ((int32_t)(e.expireMs - now) <= 0) {
				victimIdx = w;
				oldestExpire = 0;
			} else if (e.expireMs < oldestExpire) {
				victimIdx = w;
				oldestExpire = e.expireMs;
			}
		}
	}

	const bool ok = g_origStore(id, type, tex, coors, fwdX, fwdY, sideX, sideY,
	                            brightness, red, green, blue, shadowDepth, texScale, maxDist, bFromTree, margin);
	if (!ok) {
		g_misses++;
		const int slot = (matchIdx >= 0) ? matchIdx : victimIdx;
		EmptyShadowEntry &dst = set[slot];
		dst.id       = id;
		dst.x        = coors->x;
		dst.y        = coors->y;
		dst.z        = coors->z;
		dst.fx       = fwdX;
		dst.fy       = fwdY;
		dst.sx       = sideX;
		dst.sy       = sideY;
		dst.depth    = shadowDepth;
		// Stagger re-probes over ~500 ms so hundreds of objects never re-cast on the same frame
		dst.expireMs = now + (DWORD)g_ttlMs + (((id >> 4) & 127u) * 4u);
		dst.valid    = 1;
	} else if (matchIdx >= 0) {
		set[matchIdx].valid = 0;
	}
	return ok;
}

static void Load(const Ini &ini)
{
	g_ttlMs = ini.Int("StaticShadowCache", "ttl_ms", 1000);
	if (g_ttlMs < 100) g_ttlMs = 100;
	if (g_ttlMs > 10000) g_ttlMs = 10000;
}

static void Apply()
{
	const BYTE *fn = (const BYTE *)kStoreStaticShadow;
	if (!IsReadableRange(fn, 5)) {
		Log("StaticShadowCache: 0x%08lX unreadable - skipped", kStoreStaticShadow);
		return;
	}

	bool chained = false;
	if (fn[0] == 0xE9) {
		// Hoodlum 1.0 US exe thunk or another mod's hook: chain cleanly through the existing jump target
		const DWORD prevTarget = (kStoreStaticShadow + 5u) + *(const int32_t *)(fn + 1);
		g_origStore = (StoreStaticShadowFn)prevTarget;
		chained = true;
	} else if (fn[0] == 0xA1 && fn[1] == 0x3C && fn[2] == 0xF0 && fn[3] == 0xB6 && fn[4] == 0x00) {
		// Clean 1.0 US prologue: mov eax, [0x00B6F03C] (5 bytes exact)
		BYTE *tr = (BYTE *)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if (!tr) {
			Log("StaticShadowCache: trampoline alloc failed - skipped");
			return;
		}
		memcpy(tr, fn, 5);
		tr[5] = 0xE9;
		*(int32_t *)(tr + 6) = Rel32(tr + 5, (const void *)(kStoreStaticShadow + 5u));
		FlushInstructionCache(GetCurrentProcess(), tr, 10);
		g_origStore = (StoreStaticShadowFn)tr;
	} else {
		Log("StaticShadowCache: unexpected bytes at 0x70BA00 (%02X %02X %02X %02X %02X) - skipped",
		    fn[0], fn[1], fn[2], fn[3], fn[4]);
		return;
	}

	BYTE jmp[5] = { 0xE9 };
	*(int32_t *)(jmp + 1) = Rel32(fn, (const void *)hkStoreStaticShadow);
	if (!PatchBytes(kStoreStaticShadow, nullptr, jmp, 5)) {
		Log("StaticShadowCache: PatchBytes(0x70BA00) failed");
		return;
	}

	g_fixStaticShadowCache.active = true;
	Log("StaticShadowCache: CShadows::StoreStaticShadow hooked (chained=%d, ttl=%d ms)",
	    chained ? 1 : 0, g_ttlMs);
}

static void Report(std::string &out, double secs)
{
	DWORD h = g_hits, m = g_misses, d = g_disabledSkips;
	g_hits = g_misses = g_disabledSkips = 0;
	if (!h && !m && !d) return;
	char buf[96];
	if (d)
		snprintf(buf, sizeof(buf), "staticSh:%u/s(off)", (unsigned)(d / secs));
	else
		snprintf(buf, sizeof(buf), "staticSh:%u/%u/s", (unsigned)(h / secs), (unsigned)((h + m) / secs));
	if (!out.empty()) out += ' ';
	out += buf;
}

static const Param kParams[] = {
	{ "ttl_ms", "Время кеша (мс)", &g_ttlMs, nullptr, 100, 10000, false },
};

Fix g_fixStaticShadowCache = {
	.section = "StaticShadowCache",
	.title = "Кеш пустых статических теней",
	.gain = "до -60% в маппинге",
	.summary = "Запоминает источники света и пикапы без тени, чтобы GTA не прогоняла их через всю коллизию каждый кадр.",
	.details = "CShadows::StoreStaticShadow кэширует удачные проекции теней, но не кэширует пустой результат (когда объект стоит на серверном CObject или пул полигонов заполнен).\n\n"
	           "В локациях с десятками светящихся руд, ламп и пикапов (например, Шахта на Arizona RP) игра каждый кадр заново прогоняет CastShadowEntityXY по тысячам треугольников коллизии, съедая до 60% CPU.\n\n"
	           "Пустые проекции запоминаются на ttl_ms мс (или до сдвига объекта), а при выключенных статических тенях (NoShadows.asi) лишние расчёты пропускаются сразу. Картинка на 100% идентична.",
	.load = Load,
	.gta = true,
	.atStart = Apply,
	.report = Report,
	.params = kParams,
	.paramCount = Count(kParams),
};
