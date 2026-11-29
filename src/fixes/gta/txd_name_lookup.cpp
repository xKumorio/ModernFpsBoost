// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [TxdNameLookup] CTxdStore::FindTxdSlot(const char *name) (0x731850) scans the entire TXD pool linearly
// (from lastFound down to 0, then up to pool->m_nSize). On stock GTA that is 5,000 slots; with limit
// adjusters (FLA / Arizona RP / large modpacks) the pool grows to 20,000-65,000+ slots, turning every
// SA-MP / streaming / startup TXD lookup into a major CPU hotspot.
// Replaces the linear walk with a dynamic O(1) open-addressing hash table kept in exact sync via
// CTxdStore::AddTxdSlot (0x731C80) and CTxdStore::RemoveTxdSlot (0x731CD0) hooks, plus live pool
// verification (byteMap + hash + m_nFirstFree) on every lookup. Duplicate names fall back to exact game order.

#include <vector>

#include "../registry.h"

namespace {

static const DWORD kFindTxdSlot     = 0x731850;
static const DWORD kAddTxdSlot      = 0x731C80;
static const DWORD kRemoveTxdSlot   = 0x731CD0;
static const DWORD kGetUppercaseKey = 0x53CF30;
static int *const  kLastFound       = (int *)0xC88014;

struct TxdPool {
	BYTE    *objects;   // TxdDef[size], stride = 12 bytes, hash at +8
	int8_t  *byteMap;   // bit 7 set => free slot
	int32_t  size;
	int32_t  firstFree; // updated by CPool::New / CPool::Delete
};

static TxdPool **const kTxdPoolPtr = (TxdPool **)0xC8800C;

struct Slot {
	DWORD   key;
	int32_t index; // -1 = empty
	uint8_t twice; // >1 active TXD shares this hash -> fall back to game search order
};

static std::vector<Slot> g_table;
static DWORD             g_mask = 0;
static size_t            g_usedSlots = 0;
static const BYTE       *g_builtObjs = nullptr;
static int32_t           g_builtSize = 0;
static int32_t           g_builtFirstFree = -1;
static bool              g_built = false;
static bool              g_dirty = false;
static bool              g_addHooked = false;
static bool              g_remHooked = false;
static DWORD             g_hits = 0, g_rebuilds = 0, g_walks = 0;
static CRITICAL_SECTION  g_lock;
static bool              g_lockReady = false;

typedef int32_t(__cdecl *AddTxdSlot_t)(const char *);
typedef void(__cdecl *RemoveTxdSlot_t)(int32_t);
static AddTxdSlot_t    g_origAddTxdSlot = nullptr;
static RemoveTxdSlot_t g_origRemoveTxdSlot = nullptr;

static inline bool SlotValid(const TxdPool *pool, int32_t i)
{
	return i >= 0 && i < pool->size && pool->byteMap[i] >= 0;
}

static inline DWORD HashAt(const TxdPool *pool, int32_t i)
{
	return *(const DWORD *)(pool->objects + (size_t)i * 12u + 8u);
}

static inline Slot *TableFind(DWORD key, bool add)
{
	const size_t cap = g_table.size();
	if (cap == 0) return nullptr;
	DWORD h = (key * 2654435761u) & g_mask;
	for (size_t probe = 0; probe < cap; ++probe, h = (h + 1u) & g_mask) {
		Slot &s = g_table[h];
		if (s.index < 0) return add ? &s : nullptr;
		if (s.key == key) return &s;
	}
	return nullptr;
}

static inline void TableInsert(DWORD key, int32_t idx)
{
	Slot *s = TableFind(key, true);
	if (!s) {
		g_dirty = true;
		return;
	}
	if (s->index < 0) {
		s->key = key;
		s->index = idx;
		s->twice = 0;
		++g_usedSlots;
	} else if (s->index != idx) {
		s->twice = 1;
	}
}

static void Build(const TxdPool *pool)
{
	DWORD wantCap = 16384u;
	const DWORD minCap = (pool->size > 0) ? (DWORD)pool->size * 2u + 16u : 16384u;
	while (wantCap < minCap && wantCap < (1u << 22))
		wantCap <<= 1;

	if (g_table.size() != wantCap) {
		g_table.resize(wantCap);
		g_mask = wantCap - 1u;
	}
	for (auto &s : g_table) {
		s.key = 0;
		s.index = -1;
		s.twice = 0;
	}
	g_usedSlots = 0;

	const int32_t n = pool->size;
	const BYTE *objs = pool->objects;
	const int8_t *flags = pool->byteMap;
	for (int32_t i = 0; i < n; ++i) {
		if (flags[i] < 0) continue;
		const DWORD key = *(const DWORD *)(objs + (size_t)i * 12u + 8u);
		TableInsert(key, i);
	}
	g_builtObjs = objs;
	g_builtSize = n;
	g_builtFirstFree = pool->firstFree;
	g_built = true;
	g_dirty = false;
	g_rebuilds++;
}

static int32_t Walk(const TxdPool *pool, DWORD key)
{
	g_walks++;
	int32_t last = *kLastFound;
	const int32_t n = pool->size;
	if (last >= n) last = n - 1;
	for (int32_t i = last; i >= 0; --i) {
		if (pool->byteMap[i] >= 0 && HashAt(pool, i) == key) {
			*kLastFound = i;
			return i;
		}
	}
	for (int32_t i = last + 1; i < n; ++i) {
		if (pool->byteMap[i] >= 0 && HashAt(pool, i) == key) {
			*kLastFound = i;
			return i;
		}
	}
	return -1;
}

static int32_t __cdecl hkAddTxdSlot(const char *name)
{
	const TxdPool *poolBefore = *kTxdPoolPtr;
	const int32_t firstFreeBefore = poolBefore ? poolBefore->firstFree : -1;
	const int32_t idx = g_origAddTxdSlot(name);
	if (idx >= 0) {
		if (g_lockReady) EnterCriticalSection(&g_lock);
		if (g_built && !g_dirty) {
			const TxdPool *pool = *kTxdPoolPtr;
			if (pool && pool->objects == g_builtObjs && pool->size == g_builtSize &&
			    firstFreeBefore == g_builtFirstFree && SlotValid(pool, idx) &&
			    (g_usedSlots + 1u) * 2u < g_table.size()) {
				TableInsert(HashAt(pool, idx), idx);
				g_builtFirstFree = pool->firstFree;
			} else {
				g_dirty = true;
			}
		} else if (g_built) {
			g_dirty = true;
		}
		if (g_lockReady) LeaveCriticalSection(&g_lock);
	}
	return idx;
}

static void __cdecl hkRemoveTxdSlot(int32_t slot)
{
	g_origRemoveTxdSlot(slot);
	if (g_lockReady) EnterCriticalSection(&g_lock);
	g_dirty = true;
	if (g_lockReady) LeaveCriticalSection(&g_lock);
}

static int32_t __cdecl hkFindTxdSlot(const char *name)
{
	const TxdPool *pool = *kTxdPoolPtr;
	if (!pool || !pool->objects || !pool->byteMap || pool->size <= 0)
		return -1;

	const DWORD key = ((DWORD(__cdecl *)(const char *))kGetUppercaseKey)(name);
	if (g_lockReady) EnterCriticalSection(&g_lock);
	if (!g_built || g_dirty || g_builtObjs != pool->objects || g_builtSize != pool->size ||
	    g_builtFirstFree != pool->firstFree) {
		Build(pool);
	}

	int32_t result = -1;
	bool done = false;
	for (int pass = 0; pass < 2; ++pass) {
		Slot *s = TableFind(key, false);
		if (s) {
			if (s->twice) {
				result = Walk(pool, key);
				done = true;
				break;
			}
			if (SlotValid(pool, s->index) && HashAt(pool, s->index) == key) {
				g_hits++;
				*kLastFound = s->index;
				result = s->index;
				done = true;
				break;
			}
		} else {
			// Safe O(1) negative answer ONLY when both Add/Remove hooks keep the table strictly synced
			// (or right after a fresh full Build on pass == 1).
			result = (pass || (g_addHooked && g_remHooked)) ? -1 : Walk(pool, key);
			done = true;
			break;
		}
		if (!pass) Build(pool);
	}
	if (!done) result = Walk(pool, key);
	if (g_lockReady) LeaveCriticalSection(&g_lock);
	return result;
}

static bool Hook6ByteMovEcx(DWORD addr, const BYTE expect6[6], void *hookFn, void **origOut)
{
	BYTE *fn = (BYTE *)addr;
	if (fn[0] == 0xE9) {
		int32_t oldRel = 0;
		memcpy(&oldRel, fn + 1, 4);
		*origOut = fn + 5 + oldRel;
		BYTE jmp[5] = { 0xE9 };
		*(int32_t *)(jmp + 1) = Rel32(fn, hookFn);
		return PatchBytes(addr, nullptr, jmp, sizeof(jmp));
	}
	if (memcmp(fn, expect6, 6) == 0) {
		BYTE *tramp = (BYTE *)VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if (!tramp) return false;
		memcpy(tramp, fn, 6);
		tramp[6] = 0xE9;
		*(int32_t *)(tramp + 7) = Rel32(tramp + 6, fn + 6);
		FlushInstructionCache(GetCurrentProcess(), tramp, 11);
		*origOut = tramp;
		BYTE jmp[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
		*(int32_t *)(jmp + 1) = Rel32(fn, hookFn);
		return PatchBytes(addr, expect6, jmp, sizeof(jmp));
	}
	return false;
}

static void Apply()
{
	// Verify original CTxdStore::FindTxdSlot prologue, pool pointers, and 12-byte TxdDef stride.
	static const BYTE kEntry[]  = { 0x8B, 0x44, 0x24, 0x04, 0x53, 0x55, 0x56, 0x57, 0x50, 0xE8 };
	static const BYTE kPool[]   = { 0x8B, 0x1D, 0x14, 0x80, 0xC8, 0x00, 0x8B, 0x3D, 0x0C, 0x80, 0xC8, 0x00 };
	static const BYTE kStride[] = { 0x83, 0xC2, 0x0C }; // add edx, 0Ch at 0x7318C2
	if (memcmp((void *)kFindTxdSlot, kEntry, sizeof(kEntry)) ||
	    memcmp((void *)0x73185E, kPool, sizeof(kPool)) ||
	    memcmp((void *)0x7318C2, kStride, sizeof(kStride))) {
		Log("TxdNameLookup: CTxdStore::FindTxdSlot at 0x731850 is not original - skipped");
		return;
	}

	// Hook AddTxdSlot (0x731C80) and RemoveTxdSlot (0x731CD0) so table stays strictly in sync during LoadObjectTypes.
	InitializeCriticalSection(&g_lock);
	g_lockReady = true;
	static const BYTE kMovEcxPool[6] = { 0x8B, 0x0D, 0x0C, 0x80, 0xC8, 0x00 };
	void *origAdd = nullptr, *origRem = nullptr;
	g_addHooked = Hook6ByteMovEcx(kAddTxdSlot, kMovEcxPool, (void *)hkAddTxdSlot, &origAdd);
	g_origAddTxdSlot = (AddTxdSlot_t)origAdd;
	g_remHooked = Hook6ByteMovEcx(kRemoveTxdSlot, kMovEcxPool, (void *)hkRemoveTxdSlot, &origRem);
	g_origRemoveTxdSlot = (RemoveTxdSlot_t)origRem;

	BYTE jmp[5] = { 0xE9 };
	*(int32_t *)(jmp + 1) = Rel32((BYTE *)kFindTxdSlot, hkFindTxdSlot);
	g_fixTxdNameLookup.active = PatchBytes(kFindTxdSlot, kEntry, jmp, sizeof(jmp));
	if (g_fixTxdNameLookup.active)
		Log("TxdNameLookup: O(1) hash table active (FLA-safe, addHook=%d, remHook=%d)", g_addHooked ? 1 : 0, g_remHooked ? 1 : 0);
}

static void Report(std::string &out, double secs)
{
	if (g_hits + g_walks + g_rebuilds) {
		Appendf(out,
		        Tr("TxdNameLookup: %.0f/с из таблицы, %.1f/с перестроек, %.1f/с перебором\n",
		           "TxdNameLookup: %.0f/s table hits, %.1f/s rebuilds, %.1f/s linear scans\n"),
		        g_hits / secs, g_rebuilds / secs, g_walks / secs);
	}
	g_hits = g_rebuilds = g_walks = 0;
}

} // namespace

Fix g_fixTxdNameLookup = {
	.section = "TxdNameLookup",
	.title = "Поиск TXD по имени (O(1))",
	.gain = "ускорение стриминга и FLA",
	.summary = "Слот текстурного архива (TXD) ищется по хэш-таблице вместо линейного перебора всех слотов пула.",
	.details = "CTxdStore::FindTxdSlot при каждом поиске текстурного архива линейно перебирает весь пул TXD. На чистой "
	           "игре это 5000 слотов, а на серверах с расширенными лимитами (FLA / крупные моды) — десятки тысяч слотов, "
	           "что даёт заметные спайки CPU на подгрузке.\n\n"
	           "Динамическая хэш-таблица подстраивается под любой размер пула, обновляется при добавлении/удалении слотов "
	           "и всегда сверяет реальную ячейку и хэш в пуле перед возвратом. Побитово идентичный результат.",
	.gta = true,
	.atStart = Apply,
	.report = Report,
};
