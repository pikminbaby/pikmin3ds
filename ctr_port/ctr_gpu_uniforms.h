// What the vertex shader (gx_vs.v.pica) gets as uniforms, computed from the GX state.
// Pure arithmetic with no 3DS dependencies, so the PC test can run the shader's math against the CPU path.
#pragma once
#include "ctr_gpu.h"

struct GpuUniforms {
	float proj[4][4];                       // tilt * projection rows
	float pal[GPU_PAL_MAX * 3][4];          // palette matrix rows
	int npal;
	bool lit, matVtx, aMatVtx, ambVtx, lon[GPU_NLIGHT];
	float matc[4], ambc[4], diffsel[4];
	float lpos[GPU_NLIGHT][4], ldir[GPU_NLIGHT][4], lcol[GPU_NLIGHT][4], lata[GPU_NLIGHT][4], latk[GPU_NLIGHT][4];
	float tgr[GPU_NUNIT * 3][4];            // per unit: row0, row1, select(tc0, tc1, tc2, pos)
	float tgb[GPU_NUNIT][4];                // per unit: select(normal)
};

static inline void gpu_pack4(float* d, float x, float y, float z, float w) { d[0] = x; d[1] = y; d[2] = z; d[3] = w; }

// M65 (user-approved trade "simpler lighting"): at most this many lights per draw, the strongest by colour; the vertex
// shader spends ~26 instructions per light, which in Forest of Hope is most of the graphics chip's time. gfx.txt
// lights=N (1..4, default 1; M68 tried 4: slower, bulborbs still white). Set in ctr_gpu.cpp.
extern int gCtrMaxLights;
static inline void gpu_pack_uniforms(const GpuState& s, const GpuPalette& pal, GpuUniforms& u)
{
	// projection with the screen tilt: (x', y') = (c.y, -c.x)
	const float* P = s.proj;
	gpu_pack4(u.proj[0], P[4], P[5], P[6], P[7]);
	gpu_pack4(u.proj[1], -P[0], -P[1], -P[2], -P[3]);
	gpu_pack4(u.proj[2], P[8], P[9], P[10], P[11]);
	gpu_pack4(u.proj[3], P[12], P[13], P[14], P[15]);

	u.npal = pal.n;
	for (int m = 0; m < pal.n; ++m) {
		const float* r = pal.m[m];
		gpu_pack4(u.pal[m * 3 + 0], r[0], r[1], r[2], r[3]);
		gpu_pack4(u.pal[m * 3 + 1], r[4], r[5], r[6], r[7]);
		gpu_pack4(u.pal[m * 3 + 2], r[8], r[9], r[10], r[11]);
	}

	const GpuChan& c = s.chan;
	u.lit = c.lit != 0; u.matVtx = c.matVtx != 0; u.aMatVtx = c.aMatVtx != 0; u.ambVtx = c.ambVtx != 0;
	gpu_pack4(u.matc, c.mat[0], c.mat[1], c.mat[2], c.mat[3]);
	gpu_pack4(u.ambc, 0, 0, 0, 1);
	gpu_pack4(u.diffsel, 0, 0, 0, 0);
	for (int k = 0; k < GPU_NLIGHT; ++k) {
		u.lon[k] = false;
		gpu_pack4(u.lpos[k], 0, 0, 0, 0); gpu_pack4(u.ldir[k], 0, 0, 0, 0); gpu_pack4(u.lcol[k], 0, 0, 0, 0);
		gpu_pack4(u.lata[k], 1, 0, 0, 0); gpu_pack4(u.latk[k], 1, 0, 0, 0);
	}
	if (c.lit) {
		gpu_pack4(u.ambc, c.amb[0], c.amb[1], c.amb[2], 1.0f);
		gpu_pack4(u.diffsel, c.diffUseN, c.diffConst, 0.0f, 0.0f);
		int pick[GPU_NLIGHT]; int np = 0;
		const int nl = c.nlight < GPU_NLIGHT ? c.nlight : GPU_NLIGHT;
		for (int k = 0; k < nl; ++k) pick[np++] = k;
		if (gCtrMaxLights < np) {
			// keep the strongest (order kept, so slot use is the same as before when nothing is dropped)
			for (int a = 0; a < np; ++a) for (int b = a + 1; b < np; ++b) {
				const float sa = c.light[pick[a]].col[0] + c.light[pick[a]].col[1] + c.light[pick[a]].col[2];
				const float sb = c.light[pick[b]].col[0] + c.light[pick[b]].col[1] + c.light[pick[b]].col[2];
				if (sb > sa) { const int t = pick[a]; pick[a] = pick[b]; pick[b] = t; }
			}
			np = gCtrMaxLights > 0 ? gCtrMaxLights : 0;
		}
		for (int k = 0; k < np; ++k) {
			const GpuLight& l = c.light[pick[k]];
			u.lon[k] = true;
			gpu_pack4(u.lpos[k], l.pos[0], l.pos[1], l.pos[2], 0.0f);
			gpu_pack4(u.ldir[k], l.ndir[0], l.ndir[1], l.ndir[2], 0.0f);
			gpu_pack4(u.lcol[k], l.col[0], l.col[1], l.col[2], 0.0f);
			gpu_pack4(u.lata[k], l.a[0], l.a[1], l.a[2], 0.0f);
			gpu_pack4(u.latk[k], l.k[0], l.k[1], l.k[2], 0.0f);
		}
	}

	// texture coordinate generators, with the power-of-two padding folded into the matrix rows
	for (int t = 0; t < GPU_NUNIT; ++t) {
		const GpuTexgen& g = s.tg[t];
		float sx = 1.0f, sy = 1.0f;
		if (s.tex[t]) {
			int pw = 1, ph = 1, w = 1, h = 1;
			ctr_gpu_tex_size(s.tex[t], &pw, &ph, &w, &h);
			sx = (float)w / (float)pw; sy = (float)h / (float)ph;
		}
		gpu_pack4(u.tgr[t * 3 + 0], g.row0[0] * sx, g.row0[1] * sx, g.row0[2] * sx, g.row0[3] * sx);
		gpu_pack4(u.tgr[t * 3 + 1], g.row1[0] * sy, g.row1[1] * sy, g.row1[2] * sy, g.row1[3] * sy);
		gpu_pack4(u.tgr[t * 3 + 2], g.selTc[0], g.selTc[1], g.selTc[2], g.selPos);
		gpu_pack4(u.tgb[t], g.selNrm, 0.0f, 0.0f, 0.0f);
	}
}
