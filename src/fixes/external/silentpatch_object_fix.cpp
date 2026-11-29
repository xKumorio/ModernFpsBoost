// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [SilentPatchObjectFix] SilentPatchSA.asi hooks CObject::Render (0x59F180) to fix broken/remapped
// object rendering. Inside its hook (target+0x4B), MSVC emitted a 256-iteration loop calling a
// non-inlined constructor (std::pair<void*,void*> = {0,0}) to zero-initialize 2048 bytes of stack
// array BEFORE checking whether the object even has a remap texture (m_nRemapTxd != -1 &&
// m_nObjectType == 3 && m_nColDamageEffect < 0), which is false for 99.9% of objects.
// Even on the 0.1% path, the array is written sequentially from slot 0 and only read up to `count`
// (`esi = (end - start) >> 3`, initialized to 0 at target+0x70). Thus the 256-call loop is 100%
// dead work burning ~2.0% of the entire game CPU in SA-MP scenes with many objects.
//
// SilentPatch installs its hook lazily during game startup (often after samp.dll loads), so
// SilentPatchObjectFixTick() retries once per second until the hook appears or the timeout expires.

#include "../registry.h"

static bool g_done;
static int g_tries;

static void TryPatch(bool finalTry)
{
	if (g_done || !g_fixSilentPatchObjectFix.enabled) return;
	if (!IsGta10US()) { g_done = true; return; }

	const BYTE *entry = (const BYTE *)0x59F180;
	if (entry[0] != 0xE9) {
		if (finalTry) {
			g_done = true;
			Log("SilentPatchObjectFix: CObject::Render not hooked by SilentPatch - skipped");
		}
		return;
	}

	g_done = true;
	BYTE *fn = (BYTE *)(0x59F185 + *(const int32_t *)(entry + 1));
	if (!IsReadableRange(fn, 8)) {
		Log("SilentPatchObjectFix: target outside readable region - skipped");
		return;
	}
	// Newer SilentPatch builds (e.g. Arizona RP) install an 8-byte wrapper: push ecx; call realHook; pop ecx; ret
	if (fn[0] == 0x51 && fn[1] == 0xE8 && fn[6] == 0x59 && fn[7] == 0xC3)
		fn = fn + 6 + *(const int32_t *)(fn + 2);

	if (!IsReadableRange(fn, 0x220)) {
		Log("SilentPatchObjectFix: target outside readable region - skipped");
		return;
	}

	// Build A (classic SilentPatch): 26-byte non-inlined constructor loop at +0x4D..+0x66
	static const BYTE kLoopHeadA[14] = { 0x8D, 0xB5, 0xF0, 0xF7, 0xFF, 0xFF, 0xBF, 0x00, 0x01, 0x00, 0x00, 0x8B, 0xCE, 0xE8 };
	static const BYTE kLoopTailA[8]  = { 0x83, 0xC6, 0x08, 0x83, 0xEF, 0x01, 0x75, 0xF1 };
	static const BYTE kXorEsi[2]     = { 0x33, 0xF6 };
	static const BYTE kRestoreA[6]   = { 0x33, 0xC0, 0x85, 0xF6, 0x74, 0x15 };

	// Build B (newer / Arizona SilentPatch): 40-byte inlined zero-init loop at +0x4D..+0x74
	static const BYTE kLoopHeadB[13] = { 0x8D, 0x85, 0xF0, 0xF7, 0xFF, 0xFF, 0xB9, 0x00, 0x01, 0x00, 0x00, 0xEB, 0x06 };
	static const BYTE kLoopBodyB[21] = {
		0xC7, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x8D, 0x40, 0x08,
		0xC7, 0x40, 0xFC, 0x00, 0x00, 0x00, 0x00,
		0x83, 0xE9, 0x01,
		0x75, 0xEB
	};
	static const BYTE kRestoreB[6]   = { 0x33, 0xD2, 0x85, 0xF6, 0x74, 0x22 };

	size_t nopLen = 0;
	if (memcmp(fn + 0x4D, kLoopHeadA, sizeof(kLoopHeadA)) == 0 &&
	    memcmp(fn + 0x5F, kLoopTailA, sizeof(kLoopTailA)) == 0 &&
	    memcmp(fn + 0x72, kXorEsi, sizeof(kXorEsi)) == 0 &&
	    memcmp(fn + 0x19B, kRestoreA, sizeof(kRestoreA)) == 0) {
		nopLen = 26;
	} else if (memcmp(fn + 0x4D, kLoopHeadB, sizeof(kLoopHeadB)) == 0 &&
	           memcmp(fn + 0x60, kLoopBodyB, sizeof(kLoopBodyB)) == 0 &&
	           memcmp(fn + 0x80, kXorEsi, sizeof(kXorEsi)) == 0 &&
	           memcmp(fn + 0x1ED, kRestoreB, sizeof(kRestoreB)) == 0) {
		nopLen = 40;
	} else {
		Log("SilentPatchObjectFix: SilentPatch build mismatch - skipped");
		return;
	}

	BYTE nops[40];
	memset(nops, 0x90, nopLen);
	g_fixSilentPatchObjectFix.active = PatchBytes((DWORD)(fn + 0x4D), nullptr, nops, nopLen);
	Log(g_fixSilentPatchObjectFix.active
	        ? "SilentPatchObjectFix: removed 256x zero-init loop in SilentPatch CObject::Render"
	        : "SilentPatchObjectFix: patch failed");
}

static bool Apply(BYTE *)
{
	TryPatch(false);
	return true;
}

void SilentPatchObjectFixTick()
{
	if (g_done || !g_fixSilentPatchObjectFix.enabled) return;
	TryPatch(++g_tries >= 20);
}

Fix g_fixSilentPatchObjectFix = {
	.section = "SilentPatchObjectFix",
	.title = "Ускорить CObject::Render в SilentPatch",
	.gain = "-2% кадра",
	.summary = "Убирает 256 бесполезных вызовов конструктора на каждый рисуемый объект внутри хука SilentPatchSA.asi.",
	.details = "SilentPatchSA.asi перехватывает CObject::Render и на КАЖДЫЙ нарисованный объект в кадре в цикле 256 раз "
	           "вызывает конструктор std::pair, чтобы обнулить 2 КБ временного массива на стеке — ещё до проверки, "
	           "нужен ли этот массив вообще (для 99.9% объектов не нужен).\n\n"
	           "Даже когда массив используется, элементы сначала записываются подряд от 0 до count, и читаются только "
	           "записанные count штук. Удаление этого мёртвого цикла экономит ~2% всего кадра на картах с объектами SA-MP "
	           "при 100% идентичном поведении.",
	.atSamp = Apply,
};
