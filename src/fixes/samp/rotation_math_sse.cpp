#include "../registry.h"
#include "rotation_math_sse.h"
#include <atomic>

using Rotation = void (__thiscall *)(BYTE *, float, float, float);
static Rotation g_original;
static std::atomic<DWORD> g_fast, g_fallback;

static void __fastcall Hook(BYTE *object, void *, float x, float y, float z)
{
    if (GetCurrentThreadId() != g_mainThread) {
        g_original(object, x, y, z);
        return;
    }
    if (RotationMathSSE::Try(object, x, y, z)) {
        g_fast.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_fallback.fetch_add(1, std::memory_order_relaxed);
    g_original(object, x, y, z);
}

struct RotSpec {
    DWORD fnRva;
    DWORD radRva;
    DWORD siteRva;
};

static const RotSpec kRotSpecs[SAMP_VERSIONS] = {
    { 0xA2D60, 0xDA128,  0xA4699 }, // 0.3.7-R1
    { 0xA2F30, 0xDA138,  0xA4869 }, // 0.3.7-R2
    { 0xA7B30, 0xEC4F8,  0xA94F9 }, // 0.3.7-R3-1
    { 0xA83D0, 0xEC550,  0xA9D99 }, // 0.3.7-R4
    { 0xA83C0, 0xEC550,  0xA9D89 }, // 0.3.7-R5-1
    { 0xA7FB0, 0x11E648, 0xA9979 }, // 0.3.DL-R1
};

static bool OriginalBody(BYTE *samp, const RotSpec &spec)
{
    BYTE *body = samp + spec.fnRva;
    const DWORD radVa = (DWORD)(samp + spec.radRva);
    const int offsets[] = {10, 30, 60};
    for (int offset : offsets)
        if (*(DWORD *)(body + offset) != radVa) return false;
    if (*(DWORD *)radVa != 0x3C8EFA35) return false;
    uint32_t hash = 2166136261u;
    for (int i = 0; i < 255; i++) {
        if ((i >= 10 && i < 14) || (i >= 30 && i < 34) || (i >= 60 && i < 64)) continue;
        hash = (hash ^ body[i]) * 16777619u;
    }
    return hash == 0xC208ED08;
}

static bool Apply(BYTE *samp)
{
    if (g_sampVersion < 0 || g_sampVersion >= SAMP_VERSIONS) {
        Log("SampRotationSSE: unsupported SA-MP version - skipped");
        return true;
    }
    const RotSpec &spec = kRotSpecs[g_sampVersion];
    BYTE *site = samp + spec.siteRva;
    g_original = (Rotation)(samp + spec.fnRva);
    if (!OriginalBody(samp, spec) || !IsCallTo(site, (DWORD)g_original)) {
        Log("SampRotationSSE: rotation routine or call site differs - skipped");
        return true;
    }
    g_fixSampRotationSSE.active = RedirectCall(site, (void *)Hook);
    if (g_fixSampRotationSSE.active)
        Log("SampRotationSSE: SSE rotation active (%s, bounded angles and FPU state, original retained as fallback)", SampVersionName());
    return true;
}

static void Report(std::string &out, double secs)
{
    DWORD fast = g_fast.exchange(0, std::memory_order_relaxed);
    DWORD fallback = g_fallback.exchange(0, std::memory_order_relaxed);
    if (fast + fallback)
        Appendf(out, "SampRotationSSE: %.0f rotations/s SSE, %.0f/s original\n", fast / secs, fallback / secs);
}

Fix g_fixSampRotationSSE = {
    .section = "SampRotationSSE",
    .title = "Математика поворота объектов",
    .gain = "эксперимент",
    .summary = "Поворот объекта SA-MP: три пары sin/cos считаются на SSE с небольшой погрешностью.",
    .details = "При обработке поворота объекта SA-MP выполняет три fsin и три fcos. SSE считает три угла параллельно. "
               "Это приближение: на стенде ошибка элементов матрицы меньше 0.000001, побитового равенства нет. "
               "Углы вне [-360, 360], неподдерживаемый режим FPU и вызовы из других потоков идут в оригинал. "
               "Прирост FPS и совместимость в игре ещё проверяются.",
    .defaultOn = true,
    .atSamp = Apply,
    .report = Report,
};
