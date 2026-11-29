// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [ArizonaModuleHandleCache] On Arizona RP, launcher/mod subsystems call GetModuleHandleA hundreds of
// times per frame during PRE_INPUT, spending ~9.8% of the entire frame (~0.36 ms at 273 FPS) in
// ANSI->Unicode conversion (RtlAnsiCharToUnicodeChar / RtlAnsiStringToUnicodeString) and
// ntdll!LdrGetDllHandle loader-table lookups.
//
// Installs a 100% atomic Microsoft hotpatch on kernelbase!GetModuleHandleA (main thread only) with
// instant PEB fast path for NULL, 2-hit promotion, and a short configurable TTL (default 500 ms).

#include <intrin.h>
#include <stdint.h>
#include <string.h>

#include "../registry.h"

namespace {

using GetModuleHandleA_t = HMODULE(WINAPI *)(LPCSTR);
static GetModuleHandleA_t oGetModuleHandleA;

typedef VOID(CALLBACK *LdrDllNotifyFn)(ULONG reason, const void *data, PVOID ctx);
typedef LONG(NTAPI *LdrRegisterDllNotification_t)(ULONG flags, LdrDllNotifyFn fn, PVOID ctx, PVOID *cookie);
static PVOID g_ldrCookie = nullptr;
static volatile LONG g_dllEpoch = 1;
static DWORD g_startTick = 0;

static VOID CALLBACK OnDllNotify(ULONG, const void *, PVOID)
{
	InterlockedIncrement(&g_dllEpoch);
}

static int g_ttlMs = 500;
static unsigned g_calls, g_hits;

static constexpr int kSlotCount = 256;
static constexpr int kSlotMask  = kSlotCount - 1;
static constexpr int kMaxName   = 128;
static constexpr DWORD kStartupGraceMs = 8000;

struct ModSlot {
	uint32_t hash;
	uint16_t len;
	bool used;
	bool confirmed;
	LONG epoch;
	DWORD time;
	HMODULE mod;
	DWORD lastErr;
	char name[kMaxName];
};

static ModSlot g_slots[kSlotCount];

static inline bool HashName(const char *p, uint32_t &outHash, uint16_t &outLen)
{
	uint32_t h = 2166136261u;
	uint16_t n = 0;
	for (; n < kMaxName; n++) {
		unsigned char c = (unsigned char)p[n];
		if (!c) {
			if (!n) return false;
			outHash = h;
			outLen = n;
			return true;
		}
		if (c >= 'A' && c <= 'Z') c |= 0x20u;
		h = (h ^ c) * 16777619u;
	}
	return false;
}

static inline bool NameEqualCi(const char *a, const char *b, uint16_t len)
{
	for (uint16_t i = 0; i < len; i++) {
		unsigned char ca = (unsigned char)a[i];
		unsigned char cb = (unsigned char)b[i];
		if (ca >= 'A' && ca <= 'Z') ca |= 0x20u;
		if (cb >= 'A' && cb <= 'Z') cb |= 0x20u;
		if (ca != cb) return false;
	}
	return true;
}

static HMODULE WINAPI hkGetModuleHandleA(LPCSTR name)
{
	if (!name) {
		// Exact equivalent of kernelbase!GetModuleHandleA(nullptr): PEB->ImageBaseAddress
		const BYTE *peb = (const BYTE *)__readfsdword(0x30u);
		return *(HMODULE const *)(peb + 8);
	}
	if (g_ttlMs <= 0 || GetCurrentThreadId() != g_mainThread)
		return oGetModuleHandleA(name);

	const DWORD now = GetTickCount();
	if ((now - g_startTick) < kStartupGraceMs)
		return oGetModuleHandleA(name);

	uint32_t hash = 0;
	uint16_t len = 0;
	if (!HashName(name, hash, len))
		return oGetModuleHandleA(name);

	g_calls++;
	const DWORD ttl = (DWORD)g_ttlMs;
	const LONG epoch = g_dllEpoch;
	const int idx0 = (int)(hash & kSlotMask);
	const int idx1 = (idx0 + 1) & kSlotMask;

	ModSlot *match = nullptr;
	if (g_slots[idx0].used && g_slots[idx0].hash == hash && g_slots[idx0].len == len &&
	    NameEqualCi(g_slots[idx0].name, name, len)) {
		match = &g_slots[idx0];
	} else if (g_slots[idx1].used && g_slots[idx1].hash == hash && g_slots[idx1].len == len &&
	           NameEqualCi(g_slots[idx1].name, name, len)) {
		match = &g_slots[idx1];
	}

	if (match && match->epoch == epoch && (now - match->time) < ttl) {
		if (match->confirmed) {
			g_hits++;
			if (!match->mod)
				__writefsdword(0x34u, match->lastErr);
			return match->mod;
		}
		HMODULE mod = oGetModuleHandleA(name);
		const DWORD err = mod ? 0u : __readfsdword(0x34u);
		if (mod == match->mod) {
			match->confirmed = true;
		} else {
			match->mod = mod;
			match->lastErr = err;
			match->confirmed = false;
		}
		match->epoch = g_dllEpoch;
		match->time = now;
		return mod;
	}

	HMODULE mod = oGetModuleHandleA(name);
	const DWORD err = mod ? 0u : __readfsdword(0x34u);

	ModSlot *dst = match;
	if (!dst) {
		if (!g_slots[idx0].used || g_slots[idx0].epoch != epoch || (now - g_slots[idx0].time) >= ttl)
			dst = &g_slots[idx0];
		else if (!g_slots[idx1].used || g_slots[idx1].epoch != epoch || (now - g_slots[idx1].time) >= ttl)
			dst = &g_slots[idx1];
		else
			dst = (int32_t)(g_slots[idx0].time - g_slots[idx1].time) <= 0 ? &g_slots[idx0] : &g_slots[idx1];
	}

	dst->hash = hash;
	dst->len = len;
	dst->used = true;
	dst->confirmed = false;
	dst->epoch = g_dllEpoch;
	dst->time = now;
	dst->mod = mod;
	dst->lastErr = err;
	memcpy(dst->name, name, len);
	dst->name[len] = '\0';
	return mod;
}

static bool InstallHotpatch(BYTE *fn)
{
	if (!fn || !IsReadableRange(fn - 5, 10)) return false;
	// Official MSVC /hotpatch prologue: 8B FF 55 8B EC (mov edi, edi; push ebp; mov ebp, esp)
	if (fn[0] != 0x8B || fn[1] != 0xFF || fn[2] != 0x55 || fn[3] != 0x8B || fn[4] != 0xEC)
		return false;

	bool hasPad = true;
	for (int i = -5; i < 0; i++) {
		if (fn[i] != 0xCC && fn[i] != 0x90) {
			hasPad = false;
			break;
		}
	}

	__try {
		if (hasPad) {
			oGetModuleHandleA = (GetModuleHandleA_t)(fn + 2);
			DWORD oldProt = 0;
			if (!VirtualProtect(fn - 5, 7, PAGE_EXECUTE_READWRITE, &oldProt))
				return false;
			BYTE jmp5[5];
			jmp5[0] = 0xE9;
			int32_t rel = Rel32(fn - 5, (const void *)hkGetModuleHandleA);
			memcpy(jmp5 + 1, &rel, 4);
			memcpy(fn - 5, jmp5, 5);
			FlushInstructionCache(GetCurrentProcess(), fn - 5, 5);
			const short prev = _InterlockedCompareExchange16((volatile short *)fn, (short)0xF9EB, (short)0xFF8B);
			VirtualProtect(fn - 5, 7, oldProt, &oldProt);
			FlushInstructionCache(GetCurrentProcess(), fn - 5, 7);
			return prev == (short)0xFF8B;
		}

		BYTE *tramp = (BYTE *)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if (!tramp) return false;
		memcpy(tramp, fn, 5);
		tramp[5] = 0xE9;
		int32_t back = Rel32(tramp + 5, fn + 5);
		memcpy(tramp + 6, &back, 4);
		FlushInstructionCache(GetCurrentProcess(), tramp, 10);
		oGetModuleHandleA = (GetModuleHandleA_t)tramp;

		DWORD oldProt = 0;
		if (!VirtualProtect(fn, 8, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
		long long curQ = 0, newQ = 0;
		memcpy(&curQ, fn, 8);
		newQ = curQ;
		BYTE jmp5[5];
		jmp5[0] = 0xE9;
		int32_t rel = Rel32(fn, (const void *)hkGetModuleHandleA);
		memcpy(jmp5 + 1, &rel, 4);
		memcpy(&newQ, jmp5, 5);
		const long long prevQ = _InterlockedCompareExchange64((volatile long long *)fn, newQ, curQ);
		VirtualProtect(fn, 8, oldProt, &oldProt);
		FlushInstructionCache(GetCurrentProcess(), fn, 8);
		return prevQ == curQ;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static void Load(const Ini &ini)
{
	g_ttlMs = ini.Int("ArizonaModuleHandleCache", "ttl_ms", 500);
	if (g_ttlMs < 0) g_ttlMs = 0;
	if (g_ttlMs > 5000) g_ttlMs = 5000;
}

static void Start()
{
	g_startTick = GetTickCount();

	bool ldrOk = false;
	if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
		auto regFn = (LdrRegisterDllNotification_t)GetProcAddress(ntdll, "LdrRegisterDllNotification");
		if (regFn && regFn(0, OnDllNotify, nullptr, &g_ldrCookie) == 0)
			ldrOk = true;
	}

	BYTE *fn = nullptr;
	if (HMODULE kb = GetModuleHandleA("kernelbase.dll"))
		fn = (BYTE *)GetProcAddress(kb, "GetModuleHandleA");
	if (!fn) {
		if (HMODULE k32 = GetModuleHandleA("kernel32.dll"))
			fn = (BYTE *)GetProcAddress(k32, "GetModuleHandleA");
	}
	if (!fn || !InstallHotpatch(fn)) {
		Log("ArizonaModuleHandleCache: GetModuleHandleA prologue mismatch - skipped");
		return;
	}
	g_fixArizonaModuleHandleCache.active = true;
	Log("ArizonaModuleHandleCache: GetModuleHandleA cached on main thread (ttl_ms=%d, ldrNotify=%d)", g_ttlMs, (int)ldrOk);
}

static void Report(std::string &out, double secs)
{
	if (g_calls) {
		Appendf(out,
		        Tr("ArizonaModuleHandleCache: кэшировано %.0f%% из %.0f GetModuleHandleA/с\n",
		           "ArizonaModuleHandleCache: cached %.0f%% of %.0f GetModuleHandleA/s\n"),
		        100.0 * g_hits / g_calls, g_calls / secs);
	}
	g_calls = g_hits = 0;
}

static const Param kParams[] = {
	{ "ttl_ms", "Держать ответ, мс", &g_ttlMs, nullptr, 0, 5000, true },
};

} // namespace

Fix g_fixArizonaModuleHandleCache = {
	.section = "ArizonaModuleHandleCache",
	.title = "Кеш поиска DLL (Arizona)",
	.gain = "-8–10% кадра",
	.summary = "Кеширует ежекадровые GetModuleHandleA на главном потоке, убирая сотни обращений к LdrGetDllHandle.",
	.details = "На сборке Arizona в начале каждого кадра (PRE_INPUT) сотни раз вызывается GetModuleHandleA на одни и те же загруженные модули, тратя ~9.8% всего кадра на конвертацию ANSI->Unicode и поиск по таблице загрузчика Windows (ntdll!LdrGetDllHandle).\n\n"
	           "Фикс ставит атомарный hotpatch на GetModuleHandleA (только главный поток) с двухэтапным подтверждением и коротким TTL (по умолчанию 500 мс): разовые проверки и новые DLL подхватываются мгновенно, а повторяющийся опрос отдаётся из кеша за ~15 нс.",
	.defaultOn = true,
	.load = Load,
	.arizonaOnly = true,
	.atStart = Start,
	.report = Report,
	.params = kParams,
	.paramCount = Count(kParams),
};
