// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [ArizonaSjljTlsFast] Arizona RP launcher libraries (vorbisFile.dll, crashlog.dll, AZVoice.asi) are
// compiled with 32-bit MinGW GCC SJLJ exceptions + winpthreads. Every C++ function with a local RAII
// object calls _Unwind_SjLj_Register on entry and _Unwind_SjLj_Unregister on exit (~5,960 sites in
// vorbisFile.dll alone), which calls winpthreads pthread_getspecific/pthread_setspecific 3 times per
// function call: 6 atomic LOCK XCHG spinlocks + 3x GetLastError + 3x TlsGetValue + 3x SetLastError.
// On crowded scenes (e.g. Central Market), this consumes ~30-32% of the entire game CPU (~2 ms/frame).
//
// This fix pattern-scans the standard libgcc _Unwind_SjLj_Register/_Unwind_SjLj_Unregister pair and
// winpthreads pthread_getspecific/pthread_setspecific (zero hardcoded RVAs) and routes fc_key through
// a dedicated native Windows TEB TLS slot (fs:[0xE10 + slot*4]), preserving 100% exact C++ exception
// semantics and GetLastError() with zero locks, zero spinlocks, and seamless first-touch migration
// for any thread already inside an SJLJ scope at startup.

#include <intrin.h>
#include <stdint.h>
#include <string.h>

#include "../registry.h"

namespace {

struct SjLjContext {
	SjLjContext *prev;
};

using Register_t    = void(__cdecl *)(SjLjContext *);
using Unregister_t  = void(__cdecl *)(SjLjContext *);
using GetSpecific_t = void *(__cdecl *)(uint32_t);
using SetSpecific_t = int(__cdecl *)(uint32_t, void *);

// Sentinel stored in our native TLS slot to distinguish "thread migrated & SjLj stack is empty (NULL)"
// from "0 = thread has not yet migrated its pre-existing fc_key value from winpthreads".
static void *const kEmptySentinel = (void *)(uintptr_t)1;

struct SjLjMod {
	const char *name;
	HMODULE mod;
	DWORD tlsSlot;
	volatile int32_t *pUseFcKey;
	volatile uint32_t *pFcKey;
	Register_t origReg;
	Unregister_t origUnreg;
	GetSpecific_t origGet;
	SetSpecific_t origSet;
	bool done;
};

static constexpr int kMaxMods = 4;
static SjLjMod g_mods[kMaxMods] = {
	{ "vorbisFile.dll" },
	{ "crashlog.dll" },
	{ "AZVoice.asi" },
	{ nullptr },
};

static BYTE *g_trampPage;
static size_t g_trampOff;
static int g_hookedCount;
static int g_tickTries;
static bool g_tickDone;

static __forceinline void *FastTlsGet(DWORD slot)
{
	if (slot < 64u)
		return (void *)__readfsdword(0xE10u + slot * 4u);
	void **exp = (void **)__readfsdword(0xF94u);
	return exp ? exp[slot - 64u] : nullptr;
}

static __forceinline void FastTlsSet(DWORD slot, void *val)
{
	if (slot < 64u) {
		__writefsdword(0xE10u + slot * 4u, (DWORD)val);
		return;
	}
	void **exp = (void **)__readfsdword(0xF94u);
	if (exp) {
		exp[slot - 64u] = val;
		return;
	}
	// First write on this thread when slot >= 64: allocate TEB.TlsExpansionSlots while preserving LastError.
	const DWORD err = __readfsdword(0x34u);
	TlsSetValue(slot, val);
	__writefsdword(0x34u, err);
}

template <int I>
static void __cdecl hkRegister(SjLjContext *fc)
{
	SjLjMod &m = g_mods[I];
	if (*m.pUseFcKey != 1) {
		m.origReg(fc);
		return;
	}
	void *cur = FastTlsGet(m.tlsSlot);
	if (!cur) {
		void *old = m.origGet(*m.pFcKey);
		cur = old ? old : kEmptySentinel;
	}
	fc->prev = (cur == kEmptySentinel) ? nullptr : (SjLjContext *)cur;
	FastTlsSet(m.tlsSlot, fc);
}

template <int I>
static void __cdecl hkUnregister(SjLjContext *fc)
{
	SjLjMod &m = g_mods[I];
	if (*m.pUseFcKey != 1) {
		m.origUnreg(fc);
		return;
	}
	SjLjContext *prev = fc->prev;
	FastTlsSet(m.tlsSlot, prev ? (void *)prev : kEmptySentinel);
}

template <int I>
static void *__cdecl hkGetSpecific(uint32_t key)
{
	SjLjMod &m = g_mods[I];
	if (*m.pUseFcKey == 1 && key == *m.pFcKey) {
		void *cur = FastTlsGet(m.tlsSlot);
		if (!cur) {
			void *old = m.origGet(key);
			FastTlsSet(m.tlsSlot, old ? old : kEmptySentinel);
			return old;
		}
		return (cur == kEmptySentinel) ? nullptr : cur;
	}
	return m.origGet(key);
}

template <int I>
static int __cdecl hkSetSpecific(uint32_t key, void *val)
{
	SjLjMod &m = g_mods[I];
	if (*m.pUseFcKey == 1 && key == *m.pFcKey) {
		FastTlsSet(m.tlsSlot, val ? val : kEmptySentinel);
		return 0;
	}
	return m.origSet(key, val);
}

struct HookTable {
	Register_t reg;
	Unregister_t unreg;
	GetSpecific_t get;
	SetSpecific_t set;
};

static const HookTable kHooks[kMaxMods] = {
	{ hkRegister<0>, hkUnregister<0>, hkGetSpecific<0>, hkSetSpecific<0> },
	{ hkRegister<1>, hkUnregister<1>, hkGetSpecific<1>, hkSetSpecific<1> },
	{ hkRegister<2>, hkUnregister<2>, hkGetSpecific<2>, hkSetSpecific<2> },
	{ hkRegister<3>, hkUnregister<3>, hkGetSpecific<3>, hkSetSpecific<3> },
};

static BYTE *AllocRawStub(size_t bytes)
{
	if (!g_trampPage) {
		g_trampPage = (BYTE *)VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
		if (!g_trampPage) return nullptr;
		g_trampOff = 0;
	}
	const size_t need = (bytes + 15) & ~size_t(15);
	if (g_trampOff + need > 4096) return nullptr;
	BYTE *stub = g_trampPage + g_trampOff;
	g_trampOff += need;
	return stub;
}

static BYTE *AllocTrampoline(const BYTE *src, size_t stolenLen)
{
	BYTE *stub = AllocRawStub(stolenLen + 5);
	if (!stub) return nullptr;
	memcpy(stub, src, stolenLen);
	stub[stolenLen] = 0xE9;
	int32_t rel = Rel32(stub + stolenLen, src + stolenLen);
	memcpy(stub + stolenLen + 1, &rel, 4);
	FlushInstructionCache(GetCurrentProcess(), stub, stolenLen + 5);
	return stub;
}

static bool WriteJmp(BYTE *site, const void *dest, size_t stolenLen)
{
	if (!site || !dest || stolenLen < 5 || stolenLen > 16) return false;
	if (!IsReadableRange(site, 8)) return false;

	BYTE patch[8];
	memcpy(patch, site, 8);
	patch[0] = 0xE9;
	int32_t rel = Rel32(site, dest);
	memcpy(patch + 1, &rel, 4);
	const size_t padEnd = stolenLen < 8 ? stolenLen : 8;
	for (size_t i = 5; i < padEnd; i++) patch[i] = 0x90;

	__try {
		DWORD oldProt = 0;
		if (!VirtualProtect(site, 8, PAGE_EXECUTE_READWRITE, &oldProt))
			return false;

		// Single atomic 8-byte LOCK CMPXCHG8B publishes the 5-byte JMP without tearing across cores
		// and never touches bytes past offset 7 (any tail byte of an overwritten prologue is unreachable).
		long long curQ = 0, newQ = 0;
		memcpy(&curQ, site, 8);
		memcpy(&newQ, patch, 8);
		const long long prevQ = _InterlockedCompareExchange64((volatile long long *)site, newQ, curQ);

		VirtualProtect(site, 8, oldProt, &oldProt);
		FlushInstructionCache(GetCurrentProcess(), site, 8);
		return prevQ == curQ;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

struct SjLjTargets {
	BYTE *fnReg;
	BYTE *fnUnreg;
	BYTE *fnGet;
	BYTE *fnSet;
	volatile int32_t *pUseFcKey;
	volatile uint32_t *pFcKey;
};

static bool MatchAt(HMODULE mod, const BYTE *p, size_t avail, SjLjTargets &out)
{
	if (avail < 0xE0) return false;
	// _Unwind_SjLj_Register prologue:
	//   53                   push ebx
	//   83 EC 18             sub esp, 0x18
	//   A1 [use_fc_key]      mov eax, [use_fc_key]
	//   8B 5C 24 20          mov ebx, [esp+0x20]
	//   85 C0                test eax, eax
	//   78 ??                js ...
	//   85 C0                test eax, eax
	//   75 [off1]            jne tls_path
	if (p[0] != 0x53 || p[1] != 0x83 || p[2] != 0xEC || p[3] != 0x18 || p[4] != 0xA1) return false;
	if (p[9] != 0x8B || p[10] != 0x5C || p[11] != 0x24 || p[12] != 0x20) return false;
	if (p[13] != 0x85 || p[14] != 0xC0 || p[15] != 0x78) return false;
	if (p[17] != 0x85 || p[18] != 0xC0 || p[19] != 0x75) return false;

	DWORD useFcAddr = 0;
	memcpy(&useFcAddr, p + 5, 4);
	if (!InModule(mod, (void *)useFcAddr) || !IsReadableRange((void *)useFcAddr, 4)) return false;

	const int8_t off1 = (int8_t)p[20];
	if (off1 < 8 || off1 > 0x40) return false;
	const size_t tlsOff = 21 + (size_t)off1;
	if (tlsOff + 0x25 > avail) return false;
	const BYTE *t = p + tlsOff;

	// Register TLS path:
	//   A1 [fc_key]          mov eax, [fc_key]
	//   89 04 24             mov [esp], eax
	//   E8 [rel_get]         call pthread_getspecific
	//   89 03                mov [ebx], eax
	//   A1 [fc_key2]         mov eax, [fc_key]
	//   89 5C 24 04          mov [esp+4], ebx
	//   89 04 24             mov [esp], eax
	//   E8 [rel_set]         call pthread_setspecific
	//   83 C4 18 5B C3       add esp, 0x18; pop ebx; ret
	if (t[0] != 0xA1 || t[5] != 0x89 || t[6] != 0x04 || t[7] != 0x24 || t[8] != 0xE8) return false;
	if (t[13] != 0x89 || t[14] != 0x03 || t[15] != 0xA1) return false;
	if (t[20] != 0x89 || t[21] != 0x5C || t[22] != 0x24 || t[23] != 0x04) return false;
	if (t[24] != 0x89 || t[25] != 0x04 || t[26] != 0x24 || t[27] != 0xE8) return false;
	if (t[32] != 0x83 || t[33] != 0xC4 || t[34] != 0x18 || t[35] != 0x5B || t[36] != 0xC3) return false;

	DWORD fcKey1 = 0, fcKey2 = 0;
	memcpy(&fcKey1, t + 1, 4);
	memcpy(&fcKey2, t + 16, 4);
	if (fcKey1 != fcKey2 || !InModule(mod, (void *)fcKey1) || !IsReadableRange((void *)fcKey1, 4)) return false;

	int32_t relGet = 0, relSet = 0;
	memcpy(&relGet, t + 9, 4);
	memcpy(&relSet, t + 28, 4);
	BYTE *fnGet = (BYTE *)(t + 8 + 5 + relGet);
	BYTE *fnSet = (BYTE *)(t + 27 + 5 + relSet);
	if (!InModule(mod, fnGet) || !InModule(mod, fnSet)) return false;
	if (!IsReadableRange(fnGet, 8) || !IsReadableRange(fnSet, 8)) return false;

	// Verify winpthreads pthread_getspecific & pthread_setspecific 7-byte prologues:
	//   55 57 56 53 83 EC ??   (push ebp; push edi; push esi; push ebx; sub esp, imm8)
	if (fnGet[0] != 0x55 || fnGet[1] != 0x57 || fnGet[2] != 0x56 || fnGet[3] != 0x53 || fnGet[4] != 0x83 || fnGet[5] != 0xEC)
		return false;
	if (fnSet[0] != 0x55 || fnSet[1] != 0x57 || fnSet[2] != 0x56 || fnSet[3] != 0x53 || fnSet[4] != 0x83 || fnSet[5] != 0xEC)
		return false;

	// Locate _Unwind_SjLj_Unregister right after _Unwind_SjLj_Register:
	//   53 83 EC 18 8B 44 24 20 8B 18 A1 [use_fc_key] 85 C0 78 ?? 85 C0 75 [off2]
	const size_t scanStart = tlsOff + 37;
	const size_t scanEnd   = (avail > 0x160 ? 0x160 : avail) - 0x45;
	for (size_t u = scanStart; u < scanEnd; u++) {
		const BYTE *q = p + u;
		if (q[0] != 0x53 || q[1] != 0x83 || q[2] != 0xEC || q[3] != 0x18) continue;
		if (q[4] != 0x8B || q[5] != 0x44 || q[6] != 0x24 || q[7] != 0x20 || q[8] != 0x8B || q[9] != 0x18 || q[10] != 0xA1) continue;
		DWORD useFc2 = 0;
		memcpy(&useFc2, q + 11, 4);
		if (useFc2 != useFcAddr) continue;
		if (q[15] != 0x85 || q[16] != 0xC0 || q[17] != 0x78) continue;
		if (q[19] != 0x85 || q[20] != 0xC0 || q[21] != 0x75) continue;

		const int8_t off2 = (int8_t)q[22];
		if (off2 < 6 || off2 > 0x38) continue;
		const size_t utOff = 23 + (size_t)off2;
		if (u + utOff + 22 > avail) continue;
		const BYTE *ut = q + utOff;
		// Unregister TLS path:
		//   A1 [fc_key3] 89 5C 24 04 89 04 24 E8 [rel_set2] 83 C4 18 5B C3
		if (ut[0] != 0xA1 || ut[5] != 0x89 || ut[6] != 0x5C || ut[7] != 0x24 || ut[8] != 0x04) continue;
		if (ut[9] != 0x89 || ut[10] != 0x04 || ut[11] != 0x24 || ut[12] != 0xE8) continue;
		if (ut[17] != 0x83 || ut[18] != 0xC4 || ut[19] != 0x18 || ut[20] != 0x5B || ut[21] != 0xC3) continue;

		DWORD fcKey3 = 0;
		memcpy(&fcKey3, ut + 1, 4);
		int32_t relSet2 = 0;
		memcpy(&relSet2, ut + 13, 4);
		BYTE *fnSet2 = (BYTE *)(ut + 12 + 5 + relSet2);
		if (fcKey3 != fcKey1 || fnSet2 != fnSet) continue;

		out.fnReg = (BYTE *)p;
		out.fnUnreg = (BYTE *)q;
		out.fnGet = fnGet;
		out.fnSet = fnSet;
		out.pUseFcKey = (volatile int32_t *)useFcAddr;
		out.pFcKey = (volatile uint32_t *)fcKey1;
		return true;
	}
	return false;
}

static bool ScanModule(HMODULE mod, SjLjTargets &out)
{
	__try {
		BYTE *base = (BYTE *)mod;
		BYTE *end  = ModuleEnd(mod);
		if (!base || !end || end <= base) return false;

		BYTE *cur = base;
		while (cur < end) {
			MEMORY_BASIC_INFORMATION mbi = {};
			if (!VirtualQuery(cur, &mbi, sizeof(mbi))) break;
			BYTE *regEnd = (BYTE *)mbi.BaseAddress + mbi.RegionSize;
			if (regEnd <= cur) break;
			if (regEnd > end) regEnd = end;

			if (mbi.State == MEM_COMMIT && IsExecutableReadableProtect(mbi.Protect)) {
				const size_t sz = (size_t)(regEnd - cur);
				if (sz >= 0xE0) {
					const size_t limit = sz - 0xE0;
					for (size_t i = 0; i <= limit; i++) {
						if (cur[i] != 0x53) continue;
						if (MatchAt(mod, cur + i, sz - i, out))
							return true;
					}
				}
			}
			cur = regEnd;
		}
		return false;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static bool InstallAtomicFastStubs(BYTE *fnReg, BYTE *fnUnreg, DWORD slot, const void *coldRegFn)
{
	// Only safe when slot < 64 (direct TEB.TlsSlots[slot] at fs:[0xE10 + slot*4]) and *pUseFcKey == 1.
	// Emits the lock-free 36-byte Register + 23-byte Unregister stubs into our private executable page
	// FIRST, flushes icache, then publishes each entry point with a single atomic 8-byte LOCK CMPXCHG8B
	// JMP — never overwriting 36 live code bytes inside vorbisFile.dll/crashlog.dll while other threads run.
	if (slot >= 64u) return false;
	const uint32_t tebOff = 0xE10u + slot * 4u;

	BYTE *regStub   = AllocRawStub(36);
	BYTE *unregStub = AllocRawStub(23);
	if (!regStub || !unregStub) return false;

	BYTE regCode[36];
	// 8B 54 24 04           mov edx, [esp+4]
	// 64 A1 [tebOff]        mov eax, fs:[tebOff]
	// 85 C0                 test eax, eax
	// 0F 84 [rel32 cold]    je coldRegFn
	// 31 C9                 xor ecx, ecx
	// 83 F8 01              cmp eax, 1
	// 0F 44 C1              cmove eax, ecx
	// 89 02                 mov [edx], eax
	// 64 89 15 [tebOff]     mov fs:[tebOff], edx
	// C3                    ret
	regCode[0] = 0x8B; regCode[1] = 0x54; regCode[2] = 0x24; regCode[3] = 0x04;
	regCode[4] = 0x64; regCode[5] = 0xA1; memcpy(regCode + 6, &tebOff, 4);
	regCode[10] = 0x85; regCode[11] = 0xC0;
	regCode[12] = 0x0F; regCode[13] = 0x84;
	int32_t relCold = (int32_t)((DWORD)coldRegFn - (DWORD)(regStub + 12 + 6));
	memcpy(regCode + 14, &relCold, 4);
	regCode[18] = 0x31; regCode[19] = 0xC9;
	regCode[20] = 0x83; regCode[21] = 0xF8; regCode[22] = 0x01;
	regCode[23] = 0x0F; regCode[24] = 0x44; regCode[25] = 0xC1;
	regCode[26] = 0x89; regCode[27] = 0x02;
	regCode[28] = 0x64; regCode[29] = 0x89; regCode[30] = 0x15; memcpy(regCode + 31, &tebOff, 4);
	regCode[35] = 0xC3;

	BYTE unregCode[23];
	// 8B 44 24 04           mov eax, [esp+4]
	// 8B 00                 mov eax, [eax]
	// BA 01 00 00 00        mov edx, 1
	// 85 C0                 test eax, eax
	// 0F 44 C2              cmove eax, edx
	// 64 A3 [tebOff]        mov fs:[tebOff], eax
	// C3                    ret
	unregCode[0] = 0x8B; unregCode[1] = 0x44; unregCode[2] = 0x24; unregCode[3] = 0x04;
	unregCode[4] = 0x8B; unregCode[5] = 0x00;
	unregCode[6] = 0xBA; unregCode[7] = 0x01; unregCode[8] = 0x00; unregCode[9] = 0x00; unregCode[10] = 0x00;
	unregCode[11] = 0x85; unregCode[12] = 0xC0;
	unregCode[13] = 0x0F; unregCode[14] = 0x44; unregCode[15] = 0xC2;
	unregCode[16] = 0x64; unregCode[17] = 0xA3; memcpy(unregCode + 18, &tebOff, 4);
	unregCode[22] = 0xC3;

	memcpy(regStub, regCode, sizeof(regCode));
	memcpy(unregStub, unregCode, sizeof(unregCode));
	FlushInstructionCache(GetCurrentProcess(), regStub, sizeof(regCode));
	FlushInstructionCache(GetCurrentProcess(), unregStub, sizeof(unregCode));

	return WriteJmp(fnReg, regStub, 9) &&
	       WriteJmp(fnUnreg, unregStub, 8);
}

static bool HookModuleSlot(int idx)
{
	SjLjMod &m = g_mods[idx];
	if (!m.name || m.done) return false;
	HMODULE mod = GetModuleHandleA(m.name);
	if (!mod) return false;

	m.done = true;
	m.mod = mod;

	SjLjTargets t = {};
	if (!ScanModule(mod, t)) {
		Log("ArizonaSjljTlsFast: %s has no MinGW SJLJ/winpthreads signature - skipped", m.name);
		return false;
	}

	DWORD slot = TlsAlloc();
	if (slot == TLS_OUT_OF_INDEXES) {
		Log("ArizonaSjljTlsFast: TlsAlloc failed for %s - skipped", m.name);
		return false;
	}

	// Build all 4 trampolines before touching any code bytes.
	BYTE *trGet   = AllocTrampoline(t.fnGet, 7);
	BYTE *trSet   = AllocTrampoline(t.fnSet, 7);
	BYTE *trReg   = AllocTrampoline(t.fnReg, 9);
	BYTE *trUnreg = AllocTrampoline(t.fnUnreg, 8);
	if (!trGet || !trSet || !trReg || !trUnreg) {
		TlsFree(slot);
		Log("ArizonaSjljTlsFast: trampoline alloc failed for %s - skipped", m.name);
		return false;
	}

	m.tlsSlot   = slot;
	m.pUseFcKey = t.pUseFcKey;
	m.pFcKey    = t.pFcKey;
	m.origGet   = (GetSpecific_t)trGet;
	m.origSet   = (SetSpecific_t)trSet;
	m.origReg   = (Register_t)trReg;
	m.origUnreg = (Unregister_t)trUnreg;

	// Hook pthread_getspecific/setspecific first so exception unwinding sees the same TEB slot immediately,
	// then publish either the atomic TEB TLS fast-stub (when *pUseFcKey == 1 && slot < 64) or the C++ hook.
	bool ok = WriteJmp(t.fnGet, (const void *)kHooks[idx].get, 7) &&
	          WriteJmp(t.fnSet, (const void *)kHooks[idx].set, 7);
	bool fastStub = false;
	if (ok) {
		if (*t.pUseFcKey == 1 && slot < 64u) {
			fastStub = InstallAtomicFastStubs(t.fnReg, t.fnUnreg, slot, (const void *)kHooks[idx].reg);
			ok = fastStub;
		} else {
			ok = WriteJmp(t.fnReg, (const void *)kHooks[idx].reg, 9) &&
			     WriteJmp(t.fnUnreg, (const void *)kHooks[idx].unreg, 8);
		}
	}
	if (!ok) {
		Log("ArizonaSjljTlsFast: failed to patch %s", m.name);
		return false;
	}

	g_hookedCount++;
	g_fixArizonaSjljTlsFast.active = true;
	Log("ArizonaSjljTlsFast: %s hooked (reg=+%05lX unreg=+%05lX get=+%05lX set=+%05lX tlsSlot=%lu fastStub=%d)",
	    m.name,
	    (DWORD)(t.fnReg - (BYTE *)mod),
	    (DWORD)(t.fnUnreg - (BYTE *)mod),
	    (DWORD)(t.fnGet - (BYTE *)mod),
	    (DWORD)(t.fnSet - (BYTE *)mod),
	    slot,
	    fastStub ? 1 : 0);
	return true;
}

static void TryHookLoaded()
{
	bool allDone = true;
	for (int i = 0; i < kMaxMods && g_mods[i].name; i++) {
		if (!g_mods[i].done) HookModuleSlot(i);
		if (!g_mods[i].done) allDone = false;
	}
	if (allDone) g_tickDone = true;
}

static void Start()
{
	TryHookLoaded();
}

} // namespace

void ArizonaSjljTlsFastTick()
{
	if (g_tickDone || !g_fixArizonaSjljTlsFast.enabled) return;
	TryHookLoaded();
	if (++g_tickTries >= 20) g_tickDone = true;
}

Fix g_fixArizonaSjljTlsFast = {
	.section = "ArizonaSjljTlsFast",
	.title = "Ускорение MinGW SJLJ (Arizona)",
	.gain = "-25–32% кадра",
	.summary = "Убирает спинлоки winpthreads и 9 WinAPI-вызовов на каждой C++-функции в vorbisFile.dll, crashlog.dll и AZVoice.asi.",
	.details = "Библиотеки лаунчера Arizona (vorbisFile.dll, crashlog.dll, AZVoice.asi) собраны 32-битным MinGW с SJLJ-исключениями поверх winpthreads. Вход и выход почти каждой C++-функции (тысячи раз за кадр) 3 раза вызывает pthread_getspecific/pthread_setspecific — это 6 атомарных спинлоков LOCK XCHG, 3× GetLastError, 3× TlsGetValue и 3× SetLastError (~30% всего CPU на ЦР).\n\n"
	           "Фикс по сигнатуре (без жёстких оффсетов) переводит контекст SJLJ напрямую в нативный слот Windows TEB TLS (1 инструкция без блокировок). Семантика C++-исключений, многопоточность и GetLastError сохраняются на 100%. Требуется перезапуск при переключении.",
	.defaultOn = true,
	.arizonaOnly = true,
	.atStart = Start,
};
