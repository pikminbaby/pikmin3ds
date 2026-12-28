// Fuzz test: random display lists (all primitive types, cull modes, matrices, vertex layouts) are
// rendered and the picture is hashed, to compare two renderer builds pixel for pixel.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include "pc_port/gl/pc_gfx.h"
#include "ctr_gfx_int.h"

static uint32_t rng_s = 12345;
static uint32_t rnd() { rng_s = rng_s * 1664525u + 1013904223u; return rng_s >> 8; }
static float frnd(float a, float b) { return a + (b - a) * (float)(rnd() & 0xFFFF) / 65535.f; }

static void persp(Mtx44 m, float fovy, float aspect, float n, float fa)
{
	memset(m, 0, sizeof(Mtx44));
	const float cot = 1.0f / tanf(fovy * 3.14159265f / 360.0f);
	m[0][0] = cot / aspect; m[1][1] = cot;
	m[2][2] = -n / (fa - n); m[2][3] = -fa * n / (fa - n);
	m[3][2] = -1;
}
static void ortho(Mtx44 m, float t, float b, float l, float r, float n, float fa)
{
	memset(m, 0, sizeof(Mtx44));
	m[0][0] = 2 / (r - l); m[0][3] = -(r + l) / (r - l);
	m[1][1] = 2 / (t - b); m[1][3] = -(t + b) / (t - b);
	m[2][2] = -1 / (fa - n); m[2][3] = -fa / (fa - n);
	m[3][3] = 1;
}

static uint32_t hash_fb()
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < RT_W * RT_H; ++i) { h ^= gColor[i]; h *= 16777619u; }
	return h;
}

static float pts[300][3];
static unsigned char cols[300][4];
static short spts[300][3];

int main(int argc, char** argv)
{
	const int variant = argc > 1 ? atoi(argv[1]) : 0;
	pc_gfx_init();
	pc_gfx_set_copy_clear(GXColor{ 10, 10, 30, 255 }, 0xFFFFFF);
	for (int i = 0; i < 300; ++i) {
		pts[i][0] = frnd(-6, 6); pts[i][1] = frnd(-6, 6); pts[i][2] = frnd(-6, 6);
		spts[i][0] = (short)(pts[i][0] * 256); spts[i][1] = (short)(pts[i][1] * 256); spts[i][2] = (short)(pts[i][2] * 256);
		for (int k = 0; k < 4; ++k) cols[i][k] = (unsigned char)(rnd() & 255);
		cols[i][3] = 255;
	}
	pc_gfx_set_scissor(0, 0, 640, 480);
	pc_gfx_set_viewport(0, 0, 640, 480, 0, 1);
	pc_gfx_set_z_mode(GX_TRUE, GX_LEQUAL, GX_TRUE);
	pc_gfx_set_num_tev_stages(1);
	pc_gfx_set_tev_order(GX_TEVSTAGE0, GX_TEXCOORD_NULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	if (variant & 4) {
		pc_gfx_set_tev_color_in(GX_TEVSTAGE0, GX_CC_RASC, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO);
		pc_gfx_set_tev_alpha_in(GX_TEVSTAGE0, GX_CA_RASA, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
	} else {
		pc_gfx_set_tev_color_in(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_RASC);
		pc_gfx_set_tev_alpha_in(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA);
	}
	pc_gfx_set_tev_color_op(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	pc_gfx_set_tev_alpha_op(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	pc_gfx_set_chan_ctrl(GX_COLOR0A0, GX_FALSE, GX_SRC_REG, GX_SRC_VTX, 0, GX_DF_NONE, GX_AF_NONE);

	uint32_t total = 2166136261u;
	for (int frame = 0; frame < 12; ++frame) {
		Mtx44 P;
		if (frame % 4 == 3) ortho(P, 8, -8, -8, 8, -50, 50);
		else persp(P, frnd(40, 100), 4.f / 3.f, frnd(0.2f, 2.f), 200.f);
		pc_gfx_set_projection(P, frame % 4 == 3 ? GX_ORTHOGRAPHIC : GX_PERSPECTIVE);
		pc_gfx_set_cull_mode((GXCullMode)(frame % 3));
		for (int slot = 0; slot < 2; ++slot) {
			const float ay = frnd(0, 6.28f), ax = frnd(-1, 1);
			const float cy = cosf(ay), sy = sinf(ay), cx = cosf(ax), sx = sinf(ax);
			Mtx M;
			M[0][0] = cy;       M[0][1] = 0;   M[0][2] = sy;       M[0][3] = frnd(-2, 2);
			M[1][0] = sx * sy;  M[1][1] = cx;  M[1][2] = -sx * cy; M[1][3] = frnd(-2, 2);
			M[2][0] = -cx * sy; M[2][1] = sx;  M[2][2] = cx * cy;  M[2][3] = frnd(-12, 0);
			pc_gfx_load_pos_mtx(M, slot * 3);
		}
		pc_gfx_set_current_mtx(0);
		pc_gfx_clear_vtx_desc();
		const bool useShort = (variant & 1) != 0, useMtx = (variant & 2) != 0, idx8 = false;
		(void)idx8;
		if (useMtx) pc_gfx_set_vtx_desc(GX_VA_PNMTXIDX, GX_DIRECT);
		pc_gfx_set_vtx_desc(GX_VA_POS, GX_INDEX16);
		pc_gfx_set_vtx_desc(GX_VA_CLR0, GX_INDEX16);
		if (useShort) pc_gfx_set_vtx_attr_fmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_S16, 8);
		else pc_gfx_set_vtx_attr_fmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
		pc_gfx_set_vtx_attr_fmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
		if (useShort) pc_gfx_set_array(GX_VA_POS, spts, 6); else pc_gfx_set_array(GX_VA_POS, pts, 12);
		pc_gfx_set_array(GX_VA_CLR0, cols, 4);
		const unsigned stride = (useMtx ? 1 : 0) + 2 + 2;

		static unsigned char dl[60000];
		size_t o = 0;
		const int ncmd = 40;
		for (int c = 0; c < ncmd; ++c) {
			static const unsigned char ops[4] = { 0x80, 0x90, 0x98, 0xA0 };
			const int t = (int)(rnd() % 4);
			unsigned cnt = t == 0 ? 4 * (1 + rnd() % 3) : t == 1 ? 3 * (1 + rnd() % 4) : 3 + rnd() % 8;
			if (o + 3 + cnt * stride > sizeof(dl)) break;
			dl[o++] = ops[t]; dl[o++] = (unsigned char)(cnt >> 8); dl[o++] = (unsigned char)(cnt & 255);
			const unsigned local = rnd() % 280; // keep neighbouring vertices close so triangles are plausible
			for (unsigned v = 0; v < cnt; ++v) {
				if (useMtx) dl[o++] = (unsigned char)((rnd() & 1) * 3);
				const unsigned pi = (local + rnd() % 20) % 300, ci = rnd() % 300;
				dl[o++] = (unsigned char)(pi >> 8); dl[o++] = (unsigned char)(pi & 255);
				dl[o++] = (unsigned char)(ci >> 8); dl[o++] = (unsigned char)(ci & 255);
			}
		}
		pc_gfx_call_display_list(dl, (unsigned)o);
		if (const char* dd = getenv("DUMPDIR")) {
			char nm[256]; snprintf(nm, sizeof(nm), "%s/f%02d.bin", dd, frame);
			FILE* f = fopen(nm, "wb"); fwrite(gColor, 4, RT_W * RT_H, f); fclose(f);
		}
		const uint32_t h = hash_fb();
		total = (total ^ h) * 16777619u;
		printf("frame %2d hash %08x tris %u drawn %u px %u\n", frame, h, gRStats.tris, gRStats.trisDrawn, gRStats.pixels);
		pc_gfx_copy_disp(0, GX_TRUE);
	}
	printf("TOTAL %08x\n", total);
	return 0;
}
