// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [ArizonaFileAttrCache] On Arizona RP, launcher/mod subsystems poll GetFileAttributesA on the same
// game asset paths every frame during PRE_INPUT (~6.1% of total CPU in ntdll!RtlAnsiCharToUnicodeChar,
// RtlAnsiStringToUnicodeString, and NtQueryAttributesFile).
//
// Installs a 100% atomic Microsoft hotpatch on kernelbase!GetFileAttributesA (main thread only) with
// 2-hit promotion and a short configurable TTL (default 500 ms). One-shot file checks / writes always
// hit the OS directly; repeated per-frame polls of unchanged paths are served in ~15 ns with zero
// syscalls and exact LastError preservation.

#include <intrin.h>
#include <stdint.h>
#include <string.h>

#include "../registry.h"

namespace {

using GetFileAttributesA_t = DWORD(WINAPI *)(LPCSTR);
static GetFileAttributesA_t oGetFileAttributesA;

static int g_ttlMs = 500;
static unsigned g_calls, g_hits;
static DWORD g_startTick = 0;

static constexpr int kSlotCount = 1024;
static constexpr int kSlotMask  = kSlotCount - 1;
static constexpr int kMaxPath   = 260;
static constexpr DWORD kStartupGraceMs = 8000;

struct FileAttrSlot {
	uint32_t hash;
	uint16_t len;
	bool used;
	bool confirmed;
	DWORD time;
	DWORD attrs;
	DWORD lastErr;
	char path[kMaxPath];
};

static FileAttrSlot g_slots[kSlotCount];

static inline bool HashPath(const char *p, uint32_t &outHash, uint16_t &outLen)
{
	uint32_t h = 2166136261u;
	uint16_t n = 0;
	for (; n < kMaxPath; n++) {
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

static inline bool PathEqualCi(const char *a, const char *b, uint16_t len)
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

static DWORD WINAPI hkGetFileAttributesA(LPCSTR path)
{
	if (!path || g_ttlMs <= 0 || GetCurrentThreadId() != g_mainThread)
		return oGetFileAttributesA(path);

	const DWORD now = GetTickCount();
	if ((now - g_startTick) < kStartupGraceMs)
		return oGetFileAttributesA(path);

	uint32_t hash = 0;
	uint16_t len = 0;
	if (!HashPath(path, hash, len))
		return oGetFileAttributesA(path);

	g_calls++;
	const DWORD ttl = (DWORD)g_ttlMs;
	const int idx0 = (int)(hash & kSlotMask);
	const int idx1 = (idx0 + 1) & kSlotMask;

	// 2-way linear probe so two hot paths sharing a bucket never thrash each other.
	FileAttrSlot *match = nullptr;
	if (g_slots[idx0].used && g_slots[idx0].hash == hash && g_slots[idx0].len == len &&
	    PathEqualCi(g_slots[idx0].path, path, len)) {
		match = &g_slots[idx0];
	} else if (g_slots[idx1].used && g_slots[idx1].hash == hash && g_slots[idx1].len == len &&
	           PathEqualCi(g_slots[idx1].path, path, len)) {
		match = &g_slots[idx1];
	}

	if (match && (now - match->time) < ttl) {
		if (match->confirmed) {
			g_hits++;
			if (match->attrs == INVALID_FILE_ATTRIBUTES)
				__writefsdword(0x34u, match->lastErr);
			return match->attrs;
		}
		// Second query within TTL: verify with OS once; if unchanged, promote to cached.
		const DWORD attrs = oGetFileAttributesA(path);
		const DWORD err = (attrs == INVALID_FILE_ATTRIBUTES) ? __readfsdword(0x34u) : 0u;
		if (attrs == match->attrs) {
			match->confirmed = true;
		} else {
			match->attrs = attrs;
			match->lastErr = err;
			match->confirmed = false;
		}
		match->time = now;
		return attrs;
	}

	const DWORD attrs = oGetFileAttributesA(path);
	const DWORD err = (attrs == INVALID_FILE_ATTRIBUTES) ? __readfsdword(0x34u) : 0u;

	FileAttrSlot *dst = match;
	if (!dst) {
		if (!g_slots[idx0].used || (now - g_slots[idx0].time) >= ttl)
			dst = &g_slots[idx0];
		else if (!g_slots[idx1].used || (now - g_slots[idx1].time) >= ttl)
			dst = &g_slots[idx1];
		else
			dst = (int32_t)(g_slots[idx0].time - g_slots[idx1].time) <= 0 ? &g_slots[idx0] : &g_slots[idx1];
	}

	dst->hash = hash;
	dst->len = len;
	dst->used = true;
	dst->confirmed = false;
	dst->time = now;
	dst->attrs = attrs;
	dst->lastErr = err;
	memcpy(dst->path, path, len);
	dst->path[len] = '\0';
	return attrs;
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
			oGetFileAttributesA = (GetFileAttributesA_t)(fn + 2);
			DWORD oldProt = 0;
			if (!VirtualProtect(fn - 5, 7, PAGE_EXECUTE_READWRITE, &oldProt))
				return false;
			BYTE jmp5[5];
			jmp5[0] = 0xE9;
			int32_t rel = Rel32(fn - 5, (const void *)hkGetFileAttributesA);
			memcpy(jmp5 + 1, &rel, 4);
			memcpy(fn - 5, jmp5, 5);
			FlushInstructionCache(GetCurrentProcess(), fn - 5, 5);
			// Single atomic 16-bit write replaces `mov edi, edi` (8B FF) with `jmp short -5` (EB F9).
			const short prev = _InterlockedCompareExchange16((volatile short *)fn, (short)0xF9EB, (short)0xFF8B);
			VirtualProtect(fn - 5, 7, oldProt, &oldProt);
			FlushInstructionCache(GetCurrentProcess(), fn - 5, 7);
			return prev == (short)0xFF8B;
		}

		// Fallback if no -5 padding (e.g. non-standard OS build): 10-byte trampoline + atomic 8-byte JMP.
		BYTE *tramp = (BYTE *)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if (!tramp) return false;
		memcpy(tramp, fn, 5);
		tramp[5] = 0xE9;
		int32_t back = Rel32(tramp + 5, fn + 5);
		memcpy(tramp + 6, &back, 4);
		FlushInstructionCache(GetCurrentProcess(), tramp, 10);
		oGetFileAttributesA = (GetFileAttributesA_t)tramp;

		DWORD oldProt = 0;
		if (!VirtualProtect(fn, 8, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
		long long curQ = 0, newQ = 0;
		memcpy(&curQ, fn, 8);
		newQ = curQ;
		BYTE jmp5[5];
		jmp5[0] = 0xE9;
		int32_t rel = Rel32(fn, (const void *)hkGetFileAttributesA);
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
	g_ttlMs = ini.Int("ArizonaFileAttrCache", "ttl_ms", 500);
	if (g_ttlMs < 0) g_ttlMs = 0;
	if (g_ttlMs > 2000) g_ttlMs = 2000;
}

static void Start()
{
	g_startTick = GetTickCount();
	BYTE *fn = nullptr;
	if (HMODULE kb = GetModuleHandleA("kernelbase.dll"))
		fn = (BYTE *)GetProcAddress(kb, "GetFileAttributesA");
	if (!fn) {
		if (HMODULE k32 = GetModuleHandleA("kernel32.dll"))
			fn = (BYTE *)GetProcAddress(k32, "GetFileAttributesA");
	}
	if (!fn || !InstallHotpatch(fn)) {
		Log("ArizonaFileAttrCache: GetFileAttributesA prologue mismatch - skipped");
		return;
	}
	g_fixArizonaFileAttrCache.active = true;
	Log("ArizonaFileAttrCache: GetFileAttributesA cached on main thread (ttl_ms=%d)", g_ttlMs);
}

static void Report(std::string &out, double secs)
{
	if (g_calls) {
		Appendf(out,
		        Tr("ArizonaFileAttrCache: кэшировано %.0f%% из %.0f GetFileAttributesA/с\n",
		           "ArizonaFileAttrCache: cached %.0f%% of %.0f GetFileAttributesA/s\n"),
		        100.0 * g_hits / g_calls, g_calls / secs);
	}
	g_calls = g_hits = 0;
}

static const Param kParams[] = {
	{ "ttl_ms", "Держать ответ, мс", &g_ttlMs, nullptr, 0, 2000, true },
};

} // namespace

Fix g_fixArizonaFileAttrCache = {
	.section = "ArizonaFileAttrCache",
	.title = "Кеш проверок файлов (Arizona)",
	.gain = "-5–6% кадра",
	.summary = "Кеширует повторяющиеся ежекадровые GetFileAttributesA на главном потоке, убирая сотни обращений в ядро Windows.",
	.details = "На сборке Arizona в начале каждого кадра (PRE_INPUT) десятки раз вызывается GetFileAttributesA на одни и те же пути файлов, что гоняет строку через ANSI->Unicode и системный вызов ntdll!NtQueryAttributesFile (~6% всего кадра).\n\n"
	           "Фикс ставит безопасный hotpatch на GetFileAttributesA (только главный поток) с двухэтапным подтверждением: разовые проверки и записи всегда идут напрямую в ОС, а повторяющиеся ежекадровые опросы неизменных путей отдаются из кеша в течение ttl_ms (по умолчанию 500 мс).",
	.defaultOn = true,
	.load = Load,
	.arizonaOnly = true,
	.atStart = Start,
	.report = Report,
	.params = kParams,
	.paramCount = Count(kParams),
};
