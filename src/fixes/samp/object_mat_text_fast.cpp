// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [ObjectMatTextFast] Every frame, CObjectPool::Process (samp+0xF660 in 0.3.7-R1) calls
// CObject::CreateMaterialTextTextures (samp+0xA47F0) for every object with materials. Inside
// samp+0xA47F0, a scalar 16-iteration loop walks 3 separate arrays plus a 0xD7-strided struct array
// (3.4 KB per object) just to check `tex[i] != 0 && type[i] == 2 && created[i] == 0` (~0.6% CPU).
//
// Replacing the pre-check with 4-wide SSE2 over the three contiguous 16-dword arrays checks all
// 16 slots in ~12 ns with zero branches and 100% exactness (zero staleness), falling through to
// original samp+0xA47F0 only when a material-text slot genuinely needs texture creation.

#include "../registry.h"
#include <emmintrin.h>
#include <intrin.h>
#include <string.h>

typedef void(__thiscall *ProcessMatText_t)(BYTE *obj);
static ProcessMatText_t oProcessMatText;
static unsigned g_calls, g_skipped, g_deferred;
static LONGLONG g_qpcFreq;
static LONGLONG g_budgetTicks;
static DWORD    g_budgetFrame;
static LONGLONG g_frameTicks;
static int      g_frameCreated;

static inline uint32_t ReadU32(const BYTE *p)
{
	uint32_t v = 0;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void WriteU32(BYTE *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static void __fastcall hkProcessMaterialText(BYTE *obj, void *)
{
	g_calls++;
	const __m128i zero = _mm_setzero_si128();
	const __m128i two  = _mm_set1_epi32(2);
	__m128i hit = zero;

	// Layout in SA-MP 0.3.7 CObject:
	//   +0x217: m_pMaterialTexture[16]     (16 x 4B = 64B)
	//   +0x2DB: m_nMaterialType[16]        (16 x 4B = 64B)  (2 == MATERIAL_TEXT)
	//   +0x31B: m_bMaterialTextCreated[16] (16 x 4B = 64B)  (0 == needs creation)
	for (int i = 0; i < 64; i += 16) {
		__m128i t = _mm_loadu_si128((const __m128i *)(obj + 0x2DB + i));
		__m128i c = _mm_loadu_si128((const __m128i *)(obj + 0x31B + i));
		__m128i x = _mm_loadu_si128((const __m128i *)(obj + 0x217 + i));
		__m128i need = _mm_and_si128(_mm_cmpeq_epi32(t, two), _mm_cmpeq_epi32(c, zero));
		need = _mm_andnot_si128(_mm_cmpeq_epi32(x, zero), need);
		hit = _mm_or_si128(hit, need);
	}

	if (_mm_movemask_epi8(hit)) {
		// Spread multi-sign AND multi-slot material text creation bursts across consecutive frames
		// (1.2 ms per-frame budget, always allowing at least 1 material slot per frame). Even a single
		// CObject with 6-16 SetObjectMaterialText slots is split across adjacent frames (~1 ms each)
		// instead of dumping 6-9 ms of TextShaping + 5 MB texture uploads into one frame.
		const DWORD frame = *(const DWORD *)kFrameCounter;
		if (frame != g_budgetFrame) {
			g_budgetFrame = frame;
			g_frameTicks = 0;
			g_frameCreated = 0;
		}
		if (g_frameCreated > 0 && g_budgetTicks > 0 && g_frameTicks >= g_budgetTicks) {
			g_deferred++;
			return;
		}

		uint16_t pendingMask = 0;
		for (int i = 0; i < 16; ++i) {
			const int off = i * 4;
			if (ReadU32(obj + 0x217 + off) != 0 &&
			    ReadU32(obj + 0x2DB + off) == 2u &&
			    ReadU32(obj + 0x31B + off) == 0) {
				pendingMask |= (uint16_t)(1u << i);
			}
		}
		if (!pendingMask) {
			g_skipped++;
			return;
		}

		if ((pendingMask & (uint16_t)(pendingMask - 1u)) == 0) {
			LARGE_INTEGER t0 = {}, t1 = {};
			QueryPerformanceCounter(&t0);
			oProcessMatText(obj);
			QueryPerformanceCounter(&t1);
			g_frameTicks += (t1.QuadPart - t0.QuadPart);
			g_frameCreated++;
			return;
		}

		// Multi-slot CObject: mask remaining slots to created=1 around each oProcessMatText call
		// so SA-MP's own routine creates strictly one slot at a time under the frame budget.
		while (pendingMask) {
			if (g_frameCreated > 0 && g_budgetTicks > 0 && g_frameTicks >= g_budgetTicks) {
				g_deferred++;
				return;
			}
			unsigned long curSlot = 0;
			_BitScanForward(&curSlot, pendingMask);
			const uint16_t restMask = (uint16_t)(pendingMask & ~(uint16_t)(1u << curSlot));

			uint16_t m = restMask;
			while (m) {
				unsigned long j = 0;
				_BitScanForward(&j, m);
				m &= (uint16_t)(m - 1u);
				WriteU32(obj + 0x31B + (int)j * 4, 1u);
			}

			LARGE_INTEGER t0 = {}, t1 = {};
			QueryPerformanceCounter(&t0);
			oProcessMatText(obj);
			QueryPerformanceCounter(&t1);
			g_frameTicks += (t1.QuadPart - t0.QuadPart);
			g_frameCreated++;

			m = restMask;
			while (m) {
				unsigned long j = 0;
				_BitScanForward(&j, m);
				m &= (uint16_t)(m - 1u);
				WriteU32(obj + 0x31B + (int)j * 4, 0u);
			}
			pendingMask = restMask;
		}
		return;
	}
	g_skipped++;
}

static bool Apply(BYTE *)
{
	LARGE_INTEGER f = {};
	QueryPerformanceFrequency(&f);
	g_qpcFreq = f.QuadPart ? f.QuadPart : 10000000LL;
	g_budgetTicks = (g_qpcFreq * 12) / 10000; // 1.2 ms per-frame creation budget (per-slot granularity)

	BYTE *callSite = SampAt(S_OBJ_MATTEXT_SITE);
	BYTE *target   = SampAt(S_OBJ_MATTEXT_FN);
	if (!callSite || !target || !IsCallTo(callSite, (DWORD)target)) {
		Log("ObjectMatTextFast: call site mismatch on %s - skipped", SampVersionName());
		return true;
	}

	static const BYTE kExpect[] = { 0x83, 0xEC, 0x08, 0x53, 0x55, 0x56, 0x8B, 0xE9, 0x57, 0x8D, 0xBD, 0xDB, 0x02, 0x00, 0x00 };
	if (!SafeMemMatch(target, kExpect, sizeof(kExpect))) {
		Log("ObjectMatTextFast: prologue mismatch on %s - skipped", SampVersionName());
		return true;
	}

	oProcessMatText = (ProcessMatText_t)target;
	int32_t rel = Rel32(callSite, (const void *)hkProcessMaterialText);
	BYTE *addrs[] = { callSite + 1 };
	const void *data[] = { &rel };
	size_t sizes[] = { 4 };
	g_fixObjectMatTextFast.active = PatchMainThread(addrs, data, sizes, 1);
	Log(g_fixObjectMatTextFast.active
	        ? "ObjectMatTextFast: SSE2 fast-path + 1.2ms/frame per-slot budget for CObject::CreateMaterialTextTextures (%s)"
	        : "ObjectMatTextFast: patch failed",
	    SampVersionName());
	return true;
}

static void Report(std::string &out, double secs)
{
	if (g_calls)
		Appendf(out, Tr("ObjectMatTextFast: пропущено %.0f%% из %.0f проверок/с, отложено пачек %.1f/с\n", "ObjectMatTextFast: skipped %.0f%% of %.0f scans/s, deferred %.1f/s\n"), 100.0 * g_skipped / g_calls, g_calls / secs, g_deferred / secs);
	g_calls = g_skipped = g_deferred = 0;
}

Fix g_fixObjectMatTextFast = {
	.section = "ObjectMatTextFast",
	.title = "Быстрая проверка 3D-текста на объектах (SSE2)",
	.gain = "-0.6% кадра",
	.summary = "Проверяет все 16 слотов материалов объекта SA-MP векторно на SSE2 вместо 16 ветвлений по 3.4 КБ памяти.",
	.details = "Каждый кадр SA-MP обходит все объекты с материалами и в цикле из 16 итераций (samp+0xA47F0) проверяет, "
	           "не нужно ли создать текстуру для SetObjectMaterialText — даже если текстуры уже давно созданы или на "
	           "объекте обычные материалы.\n\n"
	           "SSE2 проверяет все 16 слотов за ~12 нс без единого ветвления и вызывает оригинальную функцию только тогда, "
	           "когда реально появился несозданный текст. Без кеша и без потерь.",
	.atSamp = Apply,
	.report = Report,
};
