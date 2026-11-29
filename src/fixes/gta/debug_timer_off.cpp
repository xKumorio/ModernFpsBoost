// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [DebugTimerOff] Rockstar left an internal developer profiler (CDebugTimer at 0xB72978) active in
// retail gta_sa.exe 1.0 US. Its Start (0x53D050) and Stop (0x53D070) methods call QueryPerformanceCounter
// (via 0x561A80) on EVERY ped every frame inside CPedIntelligence::Process, ProcessAfterPreRender,
// ProcessFirst, ProcessStaticCounter, and CWorld::Process — tens of thousands of wasted QPC calls per
// second in crowded SA-MP / RP servers, writing into debug counters that retail GTA never displays.
// Turning 0x53D050 and 0x53D070 into immediate `ret 4` eliminates all wasted profiler overhead safely.

#include "../registry.h"

namespace {

static const DWORD kTimerStart = 0x53D050;
static const DWORD kTimerStop  = 0x53D070;

static void Apply()
{
	static const BYTE kExpectStart[] = {
		0x56, 0x8B, 0xF1, 0xE8, 0x28, 0x4A, 0x02, 0x00,
		0x8B, 0x4C, 0x24, 0x08, 0x89, 0x44, 0x8E, 0x2C,
		0x5E, 0xC2, 0x04, 0x00
	};
	static const BYTE kExpectStop[] = {
		0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C, 0x8B, 0xF1,
		0xE8, 0x03, 0x4A, 0x02, 0x00
	};
	static const BYTE kRet4[3] = { 0xC2, 0x04, 0x00 };

	int patched = 0;
	if (SafeMemMatch((void *)kTimerStart, kExpectStart, sizeof(kExpectStart))) {
		if (PatchBytes(kTimerStart, kExpectStart, kRet4, sizeof(kRet4)))
			++patched;
	}
	if (SafeMemMatch((void *)kTimerStop, kExpectStop, sizeof(kExpectStop))) {
		if (PatchBytes(kTimerStop, kExpectStop, kRet4, sizeof(kRet4)))
			++patched;
	}
	g_fixDebugTimerOff.active = (patched > 0);
	Log("DebugTimerOff: %d/2 leftover Rockstar debug QPC timers disabled (0x53D050, 0x53D070)", patched);
}

} // namespace

Fix g_fixDebugTimerOff = {
	.section = "DebugTimerOff",
	.title = "Без debug-таймеров ИИ педов",
	.gain = "-1–4% кадра в толпе",
	.summary = "Отключает забытый отладочный профайлер Rockstar внутри ИИ педов, вызывавший QueryPerformanceCounter десятки тысяч раз/с.",
	.details = "В релизной gta_sa.exe 1.0 US остался активным внутренний отладочный таймер разработчиков (0x53D050 / 0x53D070), "
	           "который вызывает QueryPerformanceCounter по 6-8 раз на каждого педа в каждом кадре (CPedIntelligence::Process, "
	           "ProcessAfterPreRender, CWorld::Process) и складывает результат в нигде не используемую структуру.\n\n"
	           "В толпе игроков и NPC это десятки тысяч лишних вызовов таймера в секунду. Обе функции заменяются на "
	           "мгновенный возврат (ret 4). Поведение игры и физика не меняются вообще.",
	.gta = true,
	.atStart = Apply,
};
