// Software triangle rasterizer for the GX renderer (see ctr_gfx.cpp).
// Scanline edge walker with plane-equation attributes, perspective-correct
// texture coordinates (exact every 8 pixels), z-buffer, blending and a small
// TEV interpreter with fast paths for the common one-stage materials.
#include "ctr_gfx_int.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#ifdef __3DS__
#include <3ds.h>
#endif

Pix* gColor = 0;
float* gDepth = 0;
RasterStats gRStats = {};
bool gFrameReady = false;
int gRtW = RT_W, gRtH = RT_H;

bool raster_init(void)
{
	if (gColor) return true;
	gColor = (Pix*)malloc(sizeof(Pix) * RT_W * RT_H);
	gDepth = (float*)malloc(sizeof(float) * RT_W * RT_H);
	if (!gColor || !gDepth) return false;
	raster_clear(0xFF000000u, 1.0f);
	return true;
}

void raster_set_size(int w, int h)
{
	if (w < 32) w = 32;
	if (h < 24) h = 24;
	if (w > RT_W) w = RT_W;
	if (h > RT_H) h = RT_H;
	gRtW = w;
	gRtH = h;
}

void raster_clear(Pix color, float z)
{
	if (!gColor) return;
	const int n = gRtW * gRtH;
	Pix* c = gColor;
	float* d = gDepth;
	for (int i = 0; i < n; ++i) { c[i] = color; d[i] = z; }
}

// ---------------------------------------------------------------------------
// Pixel helpers
// ---------------------------------------------------------------------------
static inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }
static inline Pix packp(int r, int g, int b, int a) { return (Pix)r | ((Pix)g << 8) | ((Pix)b << 16) | ((Pix)a << 24); }
static inline int fixc(float v) { return (int)((v < 0.f ? 0.f : (v > 255.f ? 255.f : v)) * 65536.f); }
static inline int fixd(float v) { return (int)(v * 65536.f); }

static inline bool ztest(uint8_t f, float z, float d)
{
	switch (f) {
	case 0: return false;
	case 1: return z < d;
	case 2: return z == d;
	case 3: return z <= d;
	case 4: return z > d;
	case 5: return z != d;
	case 6: return z >= d;
	default: return true;
	}
}

static inline int blend_fac(int mode, int other, int sa, int da)
{
	switch (mode) {
	case 0: return 0;
	case 1: return 256;
	case 2: return other + (other >> 7);
	case 3: return 256 - (other + (other >> 7));
	case 4: return sa + (sa >> 7);
	case 5: return 256 - (sa + (sa >> 7));
	case 6: return da + (da >> 7);
	default: return 256 - (da + (da >> 7));
	}
}

static inline void emit(const RasterCtx& C, Pix* cp, float* zp, float z, int r, int g, int b, int a)
{
	if (C.alphaTest && !C.alphaPass[a]) return;
	if (C.zUpd) *zp = z;
	if (!C.colUpd) return;
	switch (C.blendKind) {
	case 0:
		*cp = packp(r, g, b, C.alphaUpd ? a : (int)(*cp >> 24));
		return;
	case 1: {
		const Pix d = *cp;
		const int f = a + (a >> 7), gg = 256 - f;
		const int dr = d & 255, dg = (d >> 8) & 255, db = (d >> 16) & 255, da = d >> 24;
		*cp = packp((r * f + dr * gg) >> 8, (g * f + dg * gg) >> 8, (b * f + db * gg) >> 8,
		            C.alphaUpd ? ((a * f + da * gg) >> 8) : da);
		return;
	}
	case 2: {
		const Pix d = *cp;
		*cp = packp(clamp255(r + (int)(d & 255)), clamp255(g + (int)((d >> 8) & 255)),
		            clamp255(b + (int)((d >> 16) & 255)), C.alphaUpd ? clamp255(a + (int)(d >> 24)) : (int)(d >> 24));
		return;
	}
	case 4: {
		const Pix d = *cp;
		*cp = packp(clamp255((int)(d & 255) - r), clamp255((int)((d >> 8) & 255) - g),
		            clamp255((int)((d >> 16) & 255) - b), (int)(d >> 24));
		return;
	}
	default: {
		const Pix d = *cp;
		const int dr = d & 255, dg = (d >> 8) & 255, db = (d >> 16) & 255, da = d >> 24;
		const int fr = blend_fac(C.bsrc, dr, a, da), fg = blend_fac(C.bsrc, dg, a, da), fb = blend_fac(C.bsrc, db, a, da);
		const int fa = blend_fac(C.bsrc, da, a, da);
		const int gr = blend_fac(C.bdst, r, a, da), gg = blend_fac(C.bdst, g, a, da), gb = blend_fac(C.bdst, b, a, da);
		const int ga = blend_fac(C.bdst, a, a, da);
		*cp = packp(clamp255((r * fr + dr * gr) >> 8), clamp255((g * fg + dg * gg) >> 8),
		            clamp255((b * fb + db * gb) >> 8), C.alphaUpd ? clamp255((a * fa + da * ga) >> 8) : da);
		return;
	}
	}
}

// ---------------------------------------------------------------------------
// Texture addressing
// ---------------------------------------------------------------------------
static inline int wrapc(int x, int n, bool pow2, uint8_t mode)
{
	if (mode == 1) {
		if (pow2) return x & (n - 1);
		x %= n;
		return x < 0 ? x + n : x;
	}
	if (mode == 0) return x < 0 ? 0 : (x >= n ? n - 1 : x);
	const int p = n * 2;
	x %= p;
	if (x < 0) x += p;
	return x >= n ? p - 1 - x : x;
}

static inline Pix fetch(const TexImg* t, int u, int v)
{
	const int x = wrapc(u >> 16, t->w, t->pow2w, t->wrapS);
	const int y = wrapc(v >> 16, t->h, t->pow2h, t->wrapT);
	return t->px[y * t->w + x];
}

struct SegUV { int u, v, du, dv; };

static inline float reduce_coord(float u, uint8_t wrap, float W)
{
	if (wrap == 0) return u < -16000.f ? -16000.f : (u > 16000.f ? 16000.f : u);
	const float period = (wrap == 2) ? W * 2.f : W;
	u -= floorf(u / period) * period;
	return u;
}

static inline void seg_uv(const Sampler& S, const float* P, const float* dx, float k0, float k1, float invn, SegUV& o)
{
	const TexImg* t = S.tex;
	const int pl = S.plane;
	const float iw0 = P[1] + dx[1] * k0, iw1 = P[1] + dx[1] * k1;
	const float d0 = S.proj ? P[pl + 2] + dx[pl + 2] * k0 : iw0;
	const float d1 = S.proj ? P[pl + 2] + dx[pl + 2] * k1 : iw1;
	const float i0 = (d0 != 0.f) ? 1.f / d0 : 0.f;
	const float i1 = (d1 != 0.f) ? 1.f / d1 : 0.f;
	const float fw = (float)t->w, fh = (float)t->h;
	float u0 = (P[pl] + dx[pl] * k0) * i0 * fw;
	const float u1 = (P[pl] + dx[pl] * k1) * i1 * fw;
	float v0 = (P[pl + 1] + dx[pl + 1] * k0) * i0 * fh;
	const float v1 = (P[pl + 1] + dx[pl + 1] * k1) * i1 * fh;
	float du = (u1 - u0) * invn, dv = (v1 - v0) * invn;
	if (du > 4000.f) du = 4000.f; else if (du < -4000.f) du = -4000.f;
	if (dv > 4000.f) dv = 4000.f; else if (dv < -4000.f) dv = -4000.f;
	u0 = reduce_coord(u0, t->wrapS, fw);
	v0 = reduce_coord(v0, t->wrapT, fh);
	o.u = (int)(u0 * 65536.f);
	o.v = (int)(v0 * 65536.f);
	o.du = (int)(du * 65536.f);
	o.dv = (int)(dv * 65536.f);
}

// ---------------------------------------------------------------------------
// Fast spans: PASSCLR (ras), MODULATE (tex*ras), REPLACE (tex)
// ---------------------------------------------------------------------------
template <int MODE>
static void span_fast(const RasterCtx& C, int y, int x0, int x1, const float* P, const float* dx)
{
	Pix* cp = gColor + y * gRtW + x0;
	float* zp = gDepth + y * gRtW + x0;
	float z = P[0];
	const float dz = dx[0];
	int R = 0, G = 0, B = 0, A = 0, dR = 0, dG = 0, dB = 0, dA = 0;
	if (MODE != FM_REPL && C.fastRas >= 0) {
		const int cb = C.fastRas == 1 ? C.plCol1 : C.plCol0;
		R = fixc(P[cb]);     G = fixc(P[cb + 1]);     B = fixc(P[cb + 2]);     A = fixc(P[cb + 3]);
		dR = fixd(dx[cb]);   dG = fixd(dx[cb + 1]);   dB = fixd(dx[cb + 2]);   dA = fixd(dx[cb + 3]);
	}
	const Sampler* S = (MODE != FM_PASS && C.fastSamp >= 0) ? &C.samp[C.fastSamp] : 0;
	const TexImg* T = S ? S->tex : 0;
	const bool needTex = MODE != FM_PASS;
	int x = x0;
	while (x < x1) {
		int n = x1 - x;
		if (n > 8) n = 8;
		SegUV g = { 0, 0, 0, 0 };
		if (needTex && T) seg_uv(*S, P, dx, (float)(x - x0), (float)(x - x0 + n), 1.f / (float)n, g);
		for (int i = 0; i < n; ++i, ++cp, ++zp, z += dz) {
			if (!C.zEn || ztest(C.zFunc, z, *zp)) {
				int r, gg, b, a;
				if (MODE == FM_PASS) {
					r = clamp255(R >> 16); gg = clamp255(G >> 16); b = clamp255(B >> 16); a = clamp255(A >> 16);
				} else {
					const Pix t = T ? fetch(T, g.u, g.v) : 0xFFFFFFFFu;
					const int tr = t & 255, tg = (t >> 8) & 255, tb = (t >> 16) & 255, ta = t >> 24;
					if (MODE == FM_REPL) {
						r = tr; gg = tg; b = tb; a = ta;
					} else {
						const int rr = clamp255(R >> 16), rg = clamp255(G >> 16), rb = clamp255(B >> 16), ra = clamp255(A >> 16);
						r = (tr * (rr + (rr >> 7))) >> 8;
						gg = (tg * (rg + (rg >> 7))) >> 8;
						b = (tb * (rb + (rb >> 7))) >> 8;
						a = (ta * (ra + (ra >> 7))) >> 8;
					}
				}
				emit(C, cp, zp, z, r, gg, b, a);
			}
			R += dR; G += dG; B += dB; A += dA;
			g.u += g.du; g.v += g.dv;
		}
		x += n;
	}
}

// ---------------------------------------------------------------------------
// Generic TEV
// ---------------------------------------------------------------------------
static inline void carg(int id, const int reg[4][4], const int* ras, const int* tex, const TevStageC& st, int* o)
{
	switch (id) {
	case 0: o[0] = reg[0][0]; o[1] = reg[0][1]; o[2] = reg[0][2]; break;
	case 1: o[0] = o[1] = o[2] = reg[0][3]; break;
	case 2: o[0] = reg[1][0]; o[1] = reg[1][1]; o[2] = reg[1][2]; break;
	case 3: o[0] = o[1] = o[2] = reg[1][3]; break;
	case 4: o[0] = reg[2][0]; o[1] = reg[2][1]; o[2] = reg[2][2]; break;
	case 5: o[0] = o[1] = o[2] = reg[2][3]; break;
	case 6: o[0] = reg[3][0]; o[1] = reg[3][1]; o[2] = reg[3][2]; break;
	case 7: o[0] = o[1] = o[2] = reg[3][3]; break;
	case 8: o[0] = tex[0]; o[1] = tex[1]; o[2] = tex[2]; break;
	case 9: o[0] = o[1] = o[2] = tex[3]; break;
	case 10: o[0] = ras[0]; o[1] = ras[1]; o[2] = ras[2]; break;
	case 11: o[0] = o[1] = o[2] = ras[3]; break;
	case 12: o[0] = o[1] = o[2] = 255; break;
	case 13: o[0] = o[1] = o[2] = 128; break;
	case 14: o[0] = st.kc[0]; o[1] = st.kc[1]; o[2] = st.kc[2]; break;
	default: o[0] = o[1] = o[2] = 0; break;
	}
}

static inline int aarg(int id, const int reg[4][4], const int* ras, const int* tex, const TevStageC& st)
{
	switch (id) {
	case 0: return reg[0][3];
	case 1: return reg[1][3];
	case 2: return reg[2][3];
	case 3: return reg[3][3];
	case 4: return tex[3];
	case 5: return ras[3];
	case 6: return st.ka;
	default: return 0;
	}
}

static inline int tev_scale_clamp(int r, int bias, int scale, int clamp)
{
	r += bias == 1 ? 128 : (bias == 2 ? -128 : 0);
	switch (scale) {
	case 1: r *= 2; break;
	case 2: r *= 4; break;
	case 3: r >>= 1; break;
	default: break;
	}
	if (clamp) return r < 0 ? 0 : (r > 255 ? 255 : r);
	return r < -1024 ? -1024 : (r > 1023 ? 1023 : r);
}

static inline int tev_lerp(int a, int b, int c)
{
	const int c2 = c + (c >> 7);
	return (a * (256 - c2) + b * c2) >> 8;
}

static void tev_run(const RasterCtx& C, const int ras0[4], const int ras1[4], const Pix* texel, int* out)
{
	int reg[4][4];
	memcpy(reg, C.tevReg, sizeof(reg));
	for (int s = 0; s < C.nstg; ++s) {
		const TevStageC& st = C.stg[s];
		int ras[4] = { 0, 0, 0, 0 }, tex[4] = { 255, 255, 255, 255 };
		if (st.ras >= 0) {
			const int* src = st.ras == 1 ? ras1 : ras0;
			if (st.rasSwap == 0) { ras[0] = src[0]; ras[1] = src[1]; ras[2] = src[2]; ras[3] = src[3]; }
			else for (int i = 0; i < 4; ++i) ras[i] = src[C.swap[st.rasSwap][i]];
		}
		if (st.samp >= 0 && C.samp[st.samp].tex) {
			const Pix t = texel[st.samp];
			const int tv[4] = { (int)(t & 255), (int)((t >> 8) & 255), (int)((t >> 16) & 255), (int)(t >> 24) };
			if (st.texSwap == 0) { tex[0] = tv[0]; tex[1] = tv[1]; tex[2] = tv[2]; tex[3] = tv[3]; }
			else for (int i = 0; i < 4; ++i) tex[i] = tv[C.swap[st.texSwap][i]];
		}
		int in[4][3];
		for (int k = 0; k < 4; ++k) carg(st.cc[k], reg, ras, tex, st, in[k]);
		int cr[3];
		if (st.cop < 2) {
			for (int ch = 0; ch < 3; ++ch) {
				const int l = tev_lerp(in[0][ch] & 255, in[1][ch] & 255, in[2][ch] & 255);
				const int r = st.cop == 0 ? in[3][ch] + l : in[3][ch] - l;
				cr[ch] = tev_scale_clamp(r, st.cbias, st.cscale, st.cclamp);
			}
		} else {
			const int kind = (st.cop - 8) >> 1;
			const bool eq = (st.cop & 1) != 0;
			for (int ch = 0; ch < 3; ++ch) {
				bool cond;
				const int a8 = in[0][ch] & 255, b8 = in[1][ch] & 255;
				if (kind == 0) cond = eq ? ((in[0][0] & 255) == (in[1][0] & 255)) : ((in[0][0] & 255) > (in[1][0] & 255));
				else if (kind == 1) {
					const int va = ((in[0][1] & 255) << 8) | (in[0][0] & 255), vb = ((in[1][1] & 255) << 8) | (in[1][0] & 255);
					cond = eq ? va == vb : va > vb;
				} else if (kind == 2) {
					const int va = ((in[0][2] & 255) << 16) | ((in[0][1] & 255) << 8) | (in[0][0] & 255);
					const int vb = ((in[1][2] & 255) << 16) | ((in[1][1] & 255) << 8) | (in[1][0] & 255);
					cond = eq ? va == vb : va > vb;
				} else cond = eq ? a8 == b8 : a8 > b8;
				cr[ch] = tev_scale_clamp(in[3][ch] + (cond ? in[2][ch] : 0), st.cbias, st.cscale, st.cclamp);
			}
		}
		int ca;
		{
			const int a0 = aarg(st.ca[0], reg, ras, tex, st), a1 = aarg(st.ca[1], reg, ras, tex, st);
			const int a2 = aarg(st.ca[2], reg, ras, tex, st), a3 = aarg(st.ca[3], reg, ras, tex, st);
			if (st.aop < 2) {
				const int l = tev_lerp(a0 & 255, a1 & 255, a2 & 255);
				ca = tev_scale_clamp(st.aop == 0 ? a3 + l : a3 - l, st.abias, st.ascale, st.aclamp);
			} else {
				const bool eq = (st.aop & 1) != 0;
				const bool cond = eq ? ((a0 & 255) == (a1 & 255)) : ((a0 & 255) > (a1 & 255));
				ca = tev_scale_clamp(a3 + (cond ? a2 : 0), st.abias, st.ascale, st.aclamp);
			}
		}
		reg[st.cout][0] = cr[0]; reg[st.cout][1] = cr[1]; reg[st.cout][2] = cr[2];
		reg[st.aout][3] = ca;
	}
	out[0] = clamp255(reg[0][0]); out[1] = clamp255(reg[0][1]); out[2] = clamp255(reg[0][2]); out[3] = clamp255(reg[0][3]);
}

static void span_generic(const RasterCtx& C, int y, int x0, int x1, const float* P, const float* dx)
{
	Pix* cp = gColor + y * gRtW + x0;
	float* zp = gDepth + y * gRtW + x0;
	float z = P[0];
	const float dz = dx[0];
	int R0[4] = { 0, 0, 0, 0 }, dR0[4] = { 0, 0, 0, 0 }, R1[4] = { 0, 0, 0, 0 }, dR1[4] = { 0, 0, 0, 0 };
	if (C.plCol0 >= 0) for (int i = 0; i < 4; ++i) { R0[i] = fixc(P[C.plCol0 + i]); dR0[i] = fixd(dx[C.plCol0 + i]); }
	if (C.plCol1 >= 0) for (int i = 0; i < 4; ++i) { R1[i] = fixc(P[C.plCol1 + i]); dR1[i] = fixd(dx[C.plCol1 + i]); }
	SegUV g[MAXSAMP];
	Pix texel[MAXSAMP];
	int x = x0;
	while (x < x1) {
		int n = x1 - x;
		if (n > 8) n = 8;
		for (int s = 0; s < C.nsamp; ++s)
			if (C.samp[s].tex) seg_uv(C.samp[s], P, dx, (float)(x - x0), (float)(x - x0 + n), 1.f / (float)n, g[s]);
		for (int i = 0; i < n; ++i, ++cp, ++zp, z += dz) {
			if (!C.zEn || ztest(C.zFunc, z, *zp)) {
				for (int s = 0; s < C.nsamp; ++s)
					texel[s] = C.samp[s].tex ? fetch(C.samp[s].tex, g[s].u, g[s].v) : 0xFFFFFFFFu;
				const int ras0[4] = { clamp255(R0[0] >> 16), clamp255(R0[1] >> 16), clamp255(R0[2] >> 16), clamp255(R0[3] >> 16) };
				const int ras1[4] = { clamp255(R1[0] >> 16), clamp255(R1[1] >> 16), clamp255(R1[2] >> 16), clamp255(R1[3] >> 16) };
				int o[4];
				tev_run(C, ras0, ras1, texel, o);
				emit(C, cp, zp, z, o[0], o[1], o[2], o[3]);
			}
			for (int k = 0; k < 4; ++k) { R0[k] += dR0[k]; R1[k] += dR1[k]; }
			for (int s = 0; s < C.nsamp; ++s) { g[s].u += g[s].du; g[s].v += g[s].dv; }
		}
		x += n;
	}
}

// ---------------------------------------------------------------------------
// Triangle setup
// ---------------------------------------------------------------------------
static inline float plane_val(const RasterCtx& C, int k, const Vtx& v)
{
	switch (C.plKind[k]) {
	case 0: return v.sz;
	case 1: return v.iw;
	case 2: return v.a[C.plIdx[k]];
	default: return v.a[C.plIdx[k]] * v.iw;
	}
}

static void draw_screen_tri(const RasterCtx& C, const Vtx& V0, const Vtx& V1, const Vtx& V2)
{
	const float x0 = V0.sx, y0 = V0.sy, x1 = V1.sx, y1 = V1.sy, x2 = V2.sx, y2 = V2.sy;
	if (!(fabsf(x0) < 1.0e7f && fabsf(y0) < 1.0e7f && fabsf(x1) < 1.0e7f && fabsf(y1) < 1.0e7f &&
	      fabsf(x2) < 1.0e7f && fabsf(y2) < 1.0e7f))
		return;
	const float denom = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
	if (fabsf(denom) < 1.0e-6f) return;
	const bool front = denom > 0.f;
	switch (C.cull) {
	case 1: if (front) return; break;
	case 2: if (!front) return; break;
	case 3: return;
	default: break;
	}
	float miny = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
	float maxy = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);
	float minx = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
	float maxx = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
	if (maxy < (float)C.cy0 || miny > (float)C.cy1 || maxx < (float)C.cx0 || minx > (float)C.cx1) return;

	const float invd = 1.0f / denom;
	float P0[MAXPL], dxp[MAXPL], dyp[MAXPL], P[MAXPL];
	for (int k = 0; k < C.npl; ++k) {
		const float p0 = plane_val(C, k, V0), p1 = plane_val(C, k, V1), p2 = plane_val(C, k, V2);
		dxp[k] = ((p1 - p0) * (y2 - y0) - (p2 - p0) * (y1 - y0)) * invd;
		dyp[k] = ((p2 - p0) * (x1 - x0) - (p1 - p0) * (x2 - x0)) * invd;
		P0[k] = p0;
	}

	// sort vertices by y: a (top) b (mid) c (bottom)
	const Vtx* a = &V0; const Vtx* b = &V1; const Vtx* c = &V2;
	if (b->sy < a->sy) { const Vtx* t = a; a = b; b = t; }
	if (c->sy < a->sy) { const Vtx* t = a; a = c; c = t; }
	if (c->sy < b->sy) { const Vtx* t = b; b = c; c = t; }
	const float ya = a->sy, yb = b->sy, yc = c->sy;
	if (yc <= ya) return;

	float lo = ya - 0.5f, hi = yc - 0.5f;
	int ys = lo <= (float)C.cy0 ? C.cy0 : (int)ceilf(lo);
	int ye = hi >= (float)C.cy1 ? C.cy1 : (int)ceilf(hi);
	if (ys >= ye) return;

	const float invLong = 1.0f / (yc - ya);
	const float invUp = yb > ya ? 1.0f / (yb - ya) : 0.f;
	const float invLow = yc > yb ? 1.0f / (yc - yb) : 0.f;
	gRStats.trisDrawn++;
	gRStats.triMode[C.fastMode]++;

	for (int y = ys; y < ye; ++y) {
		const float py = (float)y + 0.5f;
		const float xl = a->sx + (c->sx - a->sx) * (py - ya) * invLong;
		float xs;
		if (py < yb) xs = a->sx + (b->sx - a->sx) * (py - ya) * invUp;
		else xs = b->sx + (c->sx - b->sx) * (py - yb) * invLow;
		const float fl = xl < xs ? xl : xs, fr = xl < xs ? xs : xl;
		const float l = fl - 0.5f, r = fr - 0.5f;
		if (l >= (float)C.cx1 || r <= (float)C.cx0) continue;
		const int xa = l <= (float)C.cx0 ? C.cx0 : (int)ceilf(l);
		const int xb = r >= (float)C.cx1 ? C.cx1 : (int)ceilf(r);
		if (xa >= xb) continue;
		const float ox = (float)xa + 0.5f - x0, oy = py - y0;
		for (int k = 0; k < C.npl; ++k) P[k] = P0[k] + dxp[k] * ox + dyp[k] * oy;
		gRStats.spans++;
		gRStats.pixels += (unsigned)(xb - xa);
		gRStats.pxMode[C.fastMode] += (unsigned)(xb - xa);
		switch (C.fastMode) {
		case FM_PASS: span_fast<FM_PASS>(C, y, xa, xb, P, dxp); break;
		case FM_MOD:  span_fast<FM_MOD>(C, y, xa, xb, P, dxp); break;
		case FM_REPL: span_fast<FM_REPL>(C, y, xa, xb, P, dxp); break;
		default:      span_generic(C, y, xa, xb, P, dxp); break;
		}
	}
}

static inline void to_screen(const RasterCtx& C, Vtx& v)
{
	const float iw = 1.0f / v.c[3];
	v.iw = iw;
	v.sx = C.vpCx + v.c[0] * iw * C.vpHx;
	v.sy = C.vpCy - v.c[1] * iw * C.vpHy;
	float z = v.c[2] * iw + 1.0f;
	v.sz = z < 0.f ? 0.f : (z > 1.f ? 1.f : z);
}

static inline void lerp_vtx(Vtx& o, const Vtx& p, const Vtx& q, float t)
{
	for (int i = 0; i < 4; ++i) o.c[i] = p.c[i] + (q.c[i] - p.c[i]) * t;
	for (int i = 0; i < NATTR; ++i) o.a[i] = p.a[i] + (q.a[i] - p.a[i]) * t;
}

void raster_tri(const RasterCtx& C, const Vtx& A, const Vtx& B, const Vtx& Cc)
{
	gRStats.tris++;
	const Vtx* in[3] = { &A, &B, &Cc };
	float d[3];
	int outside = 0;
	for (int i = 0; i < 3; ++i) {
		d[i] = in[i]->c[2] + in[i]->c[3];
		if (d[i] < 0.f) ++outside;
	}
	if (outside == 3) return;
	if (outside == 0) {
		// all in front of the near plane: trivial reject against the side planes
		unsigned oc[3];
		for (int i = 0; i < 3; ++i) {
			const float w = in[i]->c[3];
			oc[i] = (in[i]->c[0] < -w ? 1u : 0u) | (in[i]->c[0] > w ? 2u : 0u) |
			        (in[i]->c[1] < -w ? 4u : 0u) | (in[i]->c[1] > w ? 8u : 0u);
		}
		if (oc[0] & oc[1] & oc[2]) return;
		if (!(A.c[3] > 1e-7f && B.c[3] > 1e-7f && Cc.c[3] > 1e-7f)) return;
		Vtx v0 = A, v1 = B, v2 = Cc;
		to_screen(C, v0); to_screen(C, v1); to_screen(C, v2);
		draw_screen_tri(C, v0, v1, v2);
		return;
	}
	Vtx poly[4];
	int n = 0;
	for (int i = 0; i < 3; ++i) {
		const int j = (i + 1) % 3;
		if (d[i] >= 0.f) poly[n++] = *in[i];
		if ((d[i] >= 0.f) != (d[j] >= 0.f)) {
			const float t = d[i] / (d[i] - d[j]);
			lerp_vtx(poly[n], *in[i], *in[j], t);
			++n;
		}
	}
	if (n < 3) return;
	for (int i = 0; i < n; ++i) {
		if (!(poly[i].c[3] > 1e-7f)) return;
		to_screen(C, poly[i]);
	}
	for (int i = 1; i + 1 < n; ++i) draw_screen_tri(C, poly[0], poly[i], poly[i + 1]);
}

// ---------------------------------------------------------------------------
// Present
// ---------------------------------------------------------------------------
void raster_present(void)
{
#ifdef __3DS__
	u8* fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
	if (!fb) return;
	const int xoff = (SCR_W - RT_W) / 2;
	if (gRtW == RT_W && gRtH == RT_H) {
		for (int yb = 0; yb < RT_H; yb += 16) {
			for (int x = 0; x < RT_W; ++x) {
				u8* o = fb + ((x + xoff) * SCR_H + (SCR_H - 1 - (yb + 15))) * 3;
				const Pix* s = gColor + (yb + 15) * RT_W + x;
				for (int k = 0; k < 16; ++k, o += 3, s -= RT_W) {
					const Pix p = *s;
					o[0] = (u8)(p >> 16);
					o[1] = (u8)(p >> 8);
					o[2] = (u8)p;
				}
			}
		}
	} else {
		// smaller render size: nearest-neighbour stretch to 320x240
		static short xmap[RT_W];
		static int mapW = 0, mapH = 0;
		static short ymap[RT_H];
		if (mapW != gRtW || mapH != gRtH) {
			for (int x = 0; x < RT_W; ++x) xmap[x] = (short)((x * gRtW) / RT_W);
			for (int y = 0; y < RT_H; ++y) ymap[y] = (short)((y * gRtH) / RT_H);
			mapW = gRtW; mapH = gRtH;
		}
		const Pix* rows[16];
		for (int yb = 0; yb < RT_H; yb += 16) {
			for (int k = 0; k < 16; ++k) rows[k] = gColor + ymap[yb + 15 - k] * gRtW;
			for (int x = 0; x < RT_W; ++x) {
				u8* o = fb + ((x + xoff) * SCR_H + (SCR_H - 1 - (yb + 15))) * 3;
				const int sx = xmap[x];
				for (int k = 0; k < 16; ++k, o += 3) {
					const Pix p = rows[k][sx];
					o[0] = (u8)(p >> 16);
					o[1] = (u8)(p >> 8);
					o[2] = (u8)p;
				}
			}
		}
	}
	gFrameReady = true;
#else
	gFrameReady = true;
#endif
}
