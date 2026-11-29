// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [ModelNameLookup] CModelInfo::GetModelInfo(name, &index) (0x4C5940) finds a model by name by walking
// all 20000 model slots and comparing name hashes: from the last found slot to the end, then back to
// the start. CFileLoader::LoadCollisionFile calls it for every model of a collision file whose stored
// model number does not match (replaced and added maps): a file of a few hundred models is tens of
// milliseconds on the game's thread, one frame.
// The function is replaced by a table from the name hash to the slot. A hit is checked against the slot
// before it is used, so a table that is out of date can only cost a rebuild (one pass over the slots),
// never a wrong answer. "No such model" is answered from the table only while it was built in this very
// frame of a running game; otherwise the slots are walked again, as the game does. Two models with one
// name are left to the game's own search order.

#include <vector>

#include "../registry.h"

namespace {

static const DWORD kGetModelInfoByName = 0x4C5940;
static const DWORD kGetUppercaseKey    = 0x53CF30;      // uint32 CKeyGen::GetUppercaseKey(const char *)
static int *const  kLastFound          = (int *)0xAAE948; // ms_lastPositionSearched

struct Slot {
	DWORD   key;
	int32_t index; // -1 = empty
	uint8_t twice; // more than one model has this name
};

static std::vector<Slot> g_table;
static DWORD             g_mask = 0;
static BYTE *const      *g_modelInfos = nullptr;
static int32_t           g_modelCount = 0;
static bool              g_built = false;
static DWORD             g_hits = 0, g_rebuilds = 0, g_walks = 0;
static CRITICAL_SECTION  g_lock;
static bool              g_lockReady = false;

static inline DWORD KeyOf(int32_t i)
{
	return *(const DWORD *)(g_modelInfos[i] + 4);
}

static Slot *Find(DWORD key, bool add)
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

static void Build()
{
	DWORD wantCap = 65536u;
	const DWORD minCap = (DWORD)g_modelCount * 2u + 16u;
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
	for (int32_t i = 0; i < g_modelCount; ++i) {
		if (!g_modelInfos[i]) continue;
		const DWORD key = KeyOf(i);
		Slot *s = Find(key, true);
		if (!s) continue;
		if (s->index < 0) {
			s->key = key;
			s->index = i;
			s->twice = 0;
		} else {
			s->twice = 1;
		}
	}
	g_built = true;
	g_rebuilds++;
}

static BYTE *Found(int32_t i, int *index)
{
	if (index) *index = i;
	*kLastFound = i;
	return g_modelInfos[i];
}

// the game's own search order (exact match to 0x4C5951..0x4C59A8)
static BYTE *Walk(DWORD key, int *index)
{
	g_walks++;
	const int32_t last = *kLastFound;
	for (int32_t i = last; i < g_modelCount; ++i)
		if (i >= 0 && g_modelInfos[i] && KeyOf(i) == key) return Found(i, index);
	for (int32_t i = (last < g_modelCount) ? last : (g_modelCount - 1); i >= 0; --i)
		if (g_modelInfos[i] && KeyOf(i) == key) return Found(i, index);
	return nullptr;
}

static BYTE *__cdecl hkGetModelInfoByName(const char *name, int *index)
{
	const DWORD key = ((DWORD(__cdecl *)(const char *))kGetUppercaseKey)(name);
	if (g_lockReady) EnterCriticalSection(&g_lock);
	if (!g_built) Build();

	BYTE *result = nullptr;
	Slot *s = Find(key, false);
	if (s) {
		if (s->twice) {
			result = Walk(key, index);
		} else if (s->index >= 0 && s->index < g_modelCount && g_modelInfos[s->index] && KeyOf(s->index) == key) {
			g_hits++;
			result = Found(s->index, index);
		} else {
			// Cached slot was unloaded/replaced -> rebuild once and re-check
			Build();
			s = Find(key, false);
			if (s && !s->twice && s->index >= 0 && s->index < g_modelCount && g_modelInfos[s->index] &&
			    KeyOf(s->index) == key) {
				g_hits++;
				result = Found(s->index, index);
			} else {
				result = Walk(key, index);
			}
		}
	} else {
		// Never trust a cached negative answer: IDE loading (LoadObjectTypes / carmods.dat) and mod loaders
		// add new entries to ms_modelInfoPtrs within the same CTimer::m_FrameCounter!
		// Walk the live array; if a newly added model is found, mark table stale so it's indexed on next call.
		result = Walk(key, index);
		if (result) g_built = false;
	}
	if (g_lockReady) LeaveCriticalSection(&g_lock);
	return result;
}

static void Apply()
{
	// Verify original prologue (0x4C5940) and cmp/mov opcodes at 0x4C5956, 0x4C5960, 0x4C5971, 0x4C5980.
	// Limit adjusters (Fastman92 Limit Adjuster / OLA) patch the count immediates at 0x4C5958/0x4C5973
	// and ms_modelInfoPtrs immediates at 0x4C5963/0x4C5983 in-place — reading them directly gives exact
	// O(1) lookup with live slot verification and exact duplicate handling for both stock GTA and FLA!
	static const BYTE kEntry[]    = { 0x8B, 0x44, 0x24, 0x04, 0x56, 0x50, 0xE8 }; // mov eax, [esp+4]; push esi; push eax; call
	static const BYTE kCmpEcx[]   = { 0x81, 0xF9 };                               // cmp ecx, <count>
	static const BYTE kMovArray[] = { 0x8B, 0x04, 0x8D };                         // mov eax, [ecx*4 + <ms_modelInfoPtrs>]
	if (memcmp((void *)kGetModelInfoByName, kEntry, sizeof(kEntry)) != 0 ||
	    memcmp((void *)0x4C5956, kCmpEcx, sizeof(kCmpEcx)) != 0 ||
	    memcmp((void *)0x4C5971, kCmpEcx, sizeof(kCmpEcx)) != 0 ||
	    memcmp((void *)0x4C5960, kMovArray, sizeof(kMovArray)) != 0 ||
	    memcmp((void *)0x4C5980, kMovArray, sizeof(kMovArray)) != 0) {
		Log("ModelNameLookup: CModelInfo::GetModelInfo is not supported (unexpected hook/layout) - skipped");
		return;
	}

	int32_t count1 = 0, count2 = 0;
	DWORD ptr1 = 0, ptr2 = 0;
	memcpy(&count1, (const void *)0x4C5958, 4);
	memcpy(&count2, (const void *)0x4C5973, 4);
	memcpy(&ptr1, (const void *)0x4C5963, 4);
	memcpy(&ptr2, (const void *)0x4C5983, 4);
	if (count1 != count2 || ptr1 != ptr2 || count1 < 1000 || count1 > 524288 || ptr1 < 0x10000u) {
		Log("ModelNameLookup: inconsistent model table limits (count=%d/%d, ptr=0x%08lX/0x%08lX) - skipped",
		    count1, count2, (unsigned long)ptr1, (unsigned long)ptr2);
		return;
	}

	g_modelCount = count1;
	g_modelInfos = (BYTE *const *)(uintptr_t)ptr1;
	InitializeCriticalSection(&g_lock);
	g_lockReady = true;

	BYTE jmp[5] = { 0xE9 };
	*(int32_t *)(jmp + 1) = Rel32((BYTE *)kGetModelInfoByName, hkGetModelInfoByName);
	g_fixModelNameLookup.active = PatchBytes(kGetModelInfoByName, kEntry, jmp, sizeof(jmp));
	if (g_fixModelNameLookup.active) {
		if (count1 == 20000 && ptr1 == 0xA9B0C8u)
			Log("ModelNameLookup: models are found by name through a table");
		else
			Log("ModelNameLookup: FLA-aware O(1) table active (models=%d, array=0x%08lX)", count1, (unsigned long)ptr1);
	}
}

static void Report(std::string &out, double secs)
{
	if (g_hits + g_walks + g_rebuilds)
		Appendf(out, Tr("ModelNameLookup: поисков по имени %.0f/с из таблицы, %.1f/с перестроек таблицы, %.1f/с перебором\n", "ModelNameLookup: %.0f/s table hits, %.1f/s rebuilds, %.1f/s linear scans\n"), g_hits / secs,
		        g_rebuilds / secs, g_walks / secs);
	g_hits = g_rebuilds = g_walks = 0;
}

} // namespace

Fix g_fixModelNameLookup = {
	.section = "ModelNameLookup",
	.title = "Поиск модели по имени",
	.gain = "без фризов 20-30 мс",
	.summary = "Модель по имени ищется по таблице, а не перебором всех 20000 моделей. Нужно при загрузке коллизий.",
	.details = "Чтобы найти модель по имени, игра перебирает все 20000 ячеек моделей и сравнивает хэши имён. При загрузке файла "
	           "коллизий с заменённым или добавленным маппингом так ищется каждая модель файла: несколько сотен моделей — это "
	           "кадр в 20-30 мс.\n\n"
	           "Теперь имя ищется по таблице за одно обращение. Найденное всегда сверяется с самой ячейкой, результат тот же.",
	.gta = true,
	.atStart = Apply,
	.report = Report,
};
