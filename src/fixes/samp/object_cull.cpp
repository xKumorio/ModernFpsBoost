// ModernFpsBoost - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Copying, redistribution or reuse of this file without the author's permission is prohibited.
// [SampObjectCull] SA-MP draws its server objects itself: CObjectPool::Draw / DrawLast (R1 samp+0xF6E0,
// samp+0xF720; every version through samp_addrs_gen.h) call CObject::Draw (samp+0xA48A0) for every object in the pool, and it checks only the
// draw distance - an object behind the camera is set up and drawn as one in front of it (on a mapped
// server ~700 calls and ~300 draws a frame, 10% of the frame).
// Before CObject::Draw the object's bounding sphere (its collision model's, moved by the entity's
// matrix) is tested against the camera (CCamera::IsSphereVisible); off screen only the position SA-MP
// keeps for its distance checks is updated (samp+0xA3970, the first thing Draw does) and the drawing is
// skipped. Objects never drawn yet (materials are made on the first draw) and models without a
// collision model always go through as before.

#include <math.h>
#include <stdint.h>

#include "../registry.h"

static const DWORD kIsSphereVisible = 0x420D40; // bool CCamera::IsSphereVisible(const CVector &, float)
static BYTE *const kCamera = (BYTE *)0xB6F028;
static BYTE **const kModelInfos = (BYTE **)0xA9B0C8;
static const DWORD kDummyVtbl = 0x863C40;

static DWORD g_draw, g_updatePos;
static DWORD g_drawn, g_culled;
static int g_entOff = 0x40, g_drawnOff = 0x118F;

static inline bool IsFiniteF(float v)
{
	uint32_t b = 0;
	memcpy(&b, &v, 4);
	return (b & 0x7F800000u) != 0x7F800000u;
}

static inline bool IsValidPtr(const void *p)
{
	const uintptr_t v = (uintptr_t)p;
	return v >= 0x10000u && v < 0xFFFE0000u;
}

static inline int LiveModelCount(const BYTE *const *ptrs)
{
	if (ptrs == (const BYTE *const *)kModelInfos) return 20000;
	if (*(const BYTE *)0x4C5956 == 0x81 && *(const BYTE *)0x4C5957 == 0xF9) {
		int32_t cnt = 0;
		memcpy(&cnt, (const void *)0x4C5958, 4);
		if (cnt >= 1000 && cnt <= 524288) return cnt;
	}
	return 65535;
}

static bool OnScreen(BYTE *ent)
{
	const BYTE *const *ptrs = *(const BYTE *const *const *)0x5343FD;
	int model = (*(const BYTE *)0x5343F7 == 0xB7) ? (int)*(const unsigned short *)(ent + 0x22) : (int)*(const short *)(ent + 0x22);
	if (!IsValidPtr(ptrs) || model < 0 || model == 0xFFFF || model >= LiveModelCount(ptrs)) return true;
	const BYTE *mi = ptrs[model];
	if (!IsValidPtr(mi)) return true;

	// Never cull models with 2dfx effects (streetlamps, point lights, neon glows, coronas, particles):
	// their light/glow reaches 10-30m into the scene even when the lamp mesh itself is just off-screen.
	if (*(const uint8_t *)(mi + 0x0D) != 0) return true;

	const BYTE *col = *(const BYTE *const *)(mi + 0x14);
	if (!IsValidPtr(col)) return true;

	float cx = *(const float *)(col + 0x18);
	float cy = *(const float *)(col + 0x1C);
	float cz = *(const float *)(col + 0x20);
	float r  = *(const float *)(col + 0x24);
	if (!IsFiniteF(cx) || !IsFiniteF(cy) || !IsFiniteF(cz) || !IsFiniteF(r) || r <= 0.05f || r > 500.0f)
		return true;

	// Union with visual RpAtomic::boundingSphere (+0x1C: center.xyz, +0x28: radius) when valid,
	// so SA-MP mapping objects whose visual mesh extends past their CColModel are never clipped.
	const BYTE *rwObj = *(const BYTE *const *)(ent + 0x18);
	if (rwObj && rwObj[0] == 1u /* rpATOMIC */ && (rwObj[0x4C] & 2u) == 0u) {
		const float sx = *(const float *)(rwObj + 0x1C);
		const float sy = *(const float *)(rwObj + 0x20);
		const float sz = *(const float *)(rwObj + 0x24);
		const float sr = *(const float *)(rwObj + 0x28);
		if (IsFiniteF(sx) && IsFiniteF(sy) && IsFiniteF(sz) && IsFiniteF(sr) && sr > 0.05f && sr < 500.0f) {
			const float dx = sx - cx, dy = sy - cy, dz = sz - cz;
			const float d = sqrtf(dx * dx + dy * dy + dz * dz);
			if (d + sr > r) {
				if (d + r <= sr) {
					cx = sx; cy = sy; cz = sz; r = sr;
				} else if (d > 1e-4f) {
					const float newR = 0.5f * (d + r + sr);
					const float t = (newR - r) / d;
					cx += dx * t; cy += dy * t; cz += dz * t;
					r = newR;
				}
			}
		}
	}

	float w[3];
	if (const float *m = *(const float **)(ent + 0x14)) {
		const float sx2 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
		const float sy2 = m[4] * m[4] + m[5] * m[5] + m[6] * m[6];
		const float sz2 = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
		const float maxS2 = (sx2 > sy2) ? ((sx2 > sz2) ? sx2 : sz2) : ((sy2 > sz2) ? sy2 : sz2);
		if (maxS2 > 1.001f && IsFiniteF(maxS2)) r *= sqrtf(maxS2);
		w[0] = m[12] + m[0] * cx + m[4] * cy + m[8] * cz;
		w[1] = m[13] + m[1] * cx + m[5] * cy + m[9] * cz;
		w[2] = m[14] + m[2] * cx + m[6] * cy + m[10] * cz;
	} else {
		const float *p = (const float *)(ent + 4);
		const float h = *(const float *)(ent + 0x10);
		if (h != 0.0f && IsFiniteF(h)) {
			const float c = cosf(h), s = sinf(h);
			w[0] = p[0] + c * cx - s * cy;
			w[1] = p[1] + s * cx + c * cy;
			w[2] = p[2] + cz;
		} else {
			w[0] = p[0] + cx;
			w[1] = p[1] + cy;
			w[2] = p[2] + cz;
		}
	}
	return ((bool(__thiscall *)(BYTE *, const float *, float))kIsSphereVisible)(kCamera, w, r + 2.0f);
}

static void __fastcall hkObjectDraw(BYTE *obj)
{
	BYTE *ent = *(BYTE **)(obj + g_entOff);
	if (ent && *(DWORD *)ent != kDummyVtbl && *(DWORD *)(obj + g_drawnOff) == 1 && !OnScreen(ent)) {
		((void(__thiscall *)(BYTE *))g_updatePos)(obj);
		g_culled++;
		return;
	}
	g_drawn++;
	((void(__thiscall *)(BYTE *))g_draw)(obj);
}

static bool Apply(BYTE *samp)
{
	if (!IsGta10US()) return true;
	BYTE *sites[] = { SampAt(S_OBJDRAW_SITE), SampAt(S_OBJDRAW_LAST_SITE) };
	g_draw = (DWORD)SampAt(S_OBJ_DRAW);
	g_updatePos = (DWORD)SampAt(S_OBJ_UPDATE_POS);
	if (!g_draw || !g_updatePos || !SampHas(S_OBJ_DRAWN) || !SampHas(S_ENT_GAME)) {
		Log("SampObjectCull: this SA-MP version is not in the table - skipped");
		return true;
	}
	g_entOff = SampVal(S_ENT_GAME);
	g_drawnOff = SampVal(S_OBJ_DRAWN);
	for (BYTE *s : sites)
		if (!s || !IsCallTo(s, g_draw)) {
			Log("SampObjectCull: a CObject::Draw call is not original - skipped");
			return true;
		}
	int rel[2];
	BYTE *addrs[2];
	const void *data[2];
	size_t sizes[2];
	for (int i = 0; i < 2; i++) {
		rel[i] = Rel32(sites[i], hkObjectDraw);
		addrs[i] = sites[i] + 1;
		data[i] = &rel[i];
		sizes[i] = 4;
	}
	if ((g_fixSampObjectCull.active = PatchMainThread(addrs, data, sizes, 2)))
		Log("SampObjectCull: SA-MP objects off screen are not drawn (samp+%X)", (DWORD)(sites[0] - samp));
	return true;
}

static void Report(std::string &out, double secs)
{
	if (g_drawn + g_culled)
		Appendf(out, Tr("SampObjectCull: объектов SA-MP %.0f/с нарисовано, %.0f/с пропущено (вне экрана)\n", "SampObjectCull: %.0f/s SA-MP objects drawn, %.0f/s culled (off-screen)\n"), g_drawn / secs, g_culled / secs);
	g_drawn = g_culled = 0;
}

Fix g_fixSampObjectCull = {
	.section = "SampObjectCull",
	.title = "Объекты SA-MP вне экрана",
	.gain = "до -5% кадра",
	.summary = "Объекты сервера (маппинг), которые не попадают в камеру, не рисуются.",
	.details = "SA-MP рисует объекты сервера сам и проверяет только дальность прорисовки: объект за спиной готовится и "
	           "рисуется так же, как перед глазами. На сервере с маппингом это ~700 объектов и ~10% кадра.\n\n"
	           "Теперь сначала проверяется, попадает ли объект в камеру (по его сфере). Не попадает — SA-MP только "
	           "обновляет его позицию, без отрисовки. На экране всё то же самое.",
	.defaultOn = false,
	.atSamp = Apply,
	.report = Report,
};
