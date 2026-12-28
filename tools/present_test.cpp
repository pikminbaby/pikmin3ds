// Host test of the 3DS present path (built with -D__3DS__ and host_shim): renders the same 2D
// scene at several render sizes and decodes the top-screen framebuffer into PPM files.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "pc_port/gl/pc_gfx.h"
#include "ctr_gfx_int.h"

static void dump(const char* name)
{
	FILE* f = fopen(name, "wb");
	fprintf(f, "P6\n%d %d\n255\n", RT_W, RT_H);
	for (int i = 0; i < RT_W * RT_H; ++i) {
		Pix p = gColor[i];
		fputc(p & 255, f); fputc((p >> 8) & 255, f); fputc((p >> 16) & 255, f);
	}
	fclose(f);
}

static void ortho(Mtx44 m, float t, float b, float l, float r, float n, float fa)
{
	memset(m, 0, sizeof(Mtx44));
	m[0][0] = 2 / (r - l); m[0][3] = -(r + l) / (r - l);
	m[1][1] = 2 / (t - b); m[1][3] = -(t + b) / (t - b);
	m[2][2] = -1 / (fa - n); m[2][3] = -fa / (fa - n);
	m[3][3] = 1;
}
static void persp(Mtx44 m, float fovy, float aspect, float n, float fa)
{
	memset(m, 0, sizeof(Mtx44));
	const float cot = 1.0f / tanf(fovy * 3.14159265f / 360.0f);
	m[0][0] = cot / aspect; m[1][1] = cot;
	m[2][2] = -n / (fa - n); m[2][3] = -fa * n / (fa - n);
	m[3][2] = -1;
}

// GC-format texture: RGB565, 4x4 tiles
static void make_checker(unsigned char* out, int w, int h)
{
	size_t o = 0;
	for (int ty = 0; ty < h; ty += 4)
		for (int tx = 0; tx < w; tx += 4)
			for (int y = 0; y < 4; ++y)
				for (int x = 0; x < 4; ++x) {
					int px = tx + x, py = ty + y;
					bool c = ((px / 8) + (py / 8)) & 1;
					unsigned r = c ? 31 : 4, g = c ? 20 : 8, b = c ? 2 : 28;
					// mark the top-left corner red so orientation is visible
					if (px < 6 && py < 6) { r = 31; g = 0; b = 0; }
					unsigned v = (r << 11) | (g << 5) | b;
					out[o++] = v >> 8; out[o++] = v & 255;
				}
}

static void setup_modulate()
{
	pc_gfx_set_num_tev_stages(1);
	pc_gfx_set_tev_order(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
	pc_gfx_set_tev_color_in(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO);
	pc_gfx_set_tev_alpha_in(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_TEXA, GX_CA_RASA, GX_CA_ZERO);
	pc_gfx_set_tev_color_op(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	pc_gfx_set_tev_alpha_op(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
}
static void setup_passclr()
{
	pc_gfx_set_num_tev_stages(1);
	pc_gfx_set_tev_order(GX_TEVSTAGE0, GX_TEXCOORD_NULL, GX_TEXMAP_NULL, GX_COLOR0A0);
	pc_gfx_set_tev_color_in(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_RASC);
	pc_gfx_set_tev_alpha_in(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA);
	pc_gfx_set_tev_color_op(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
	pc_gfx_set_tev_alpha_op(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
}


#include "3ds.h"
extern "C" { volatile unsigned gCtrFrame = 0; }

static void dump_fb(const char* name)
{
	unsigned char* fb = (unsigned char*)gfxGetFramebuffer(0, 0, 0, 0);
	FILE* f = fopen(name, "wb");
	fprintf(f, "P6\n%d %d\n255\n", SCR_W, SCR_H);
	for (int y = 0; y < SCR_H; ++y)
		for (int x = 0; x < SCR_W; ++x) {
			const unsigned char* p = fb + ((x * SCR_H) + (SCR_H - 1 - y)) * 3;
			fputc(p[2], f); fputc(p[1], f); fputc(p[0], f);
		}
	fclose(f);
}

static unsigned char tex[64 * 64 * 2];

static void scene()
{
	Mtx44 P; ortho(P, 0, 480, 0, 640, 0, 1000);
	pc_gfx_set_projection(P, GX_ORTHOGRAPHIC);
	pc_gfx_set_viewport(0, 0, 640, 480, 0, 1);
	pc_gfx_set_scissor(0, 0, 640, 480);
	Mtx I = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
	pc_gfx_load_pos_mtx(I, 0); pc_gfx_set_current_mtx(0);
	pc_gfx_set_cull_mode(GX_CULL_NONE);
	pc_gfx_set_z_mode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	pc_gfx_clear_vtx_desc();
	GXTexObj to;
	pc_gfx_init_tex_obj(&to, tex, 64, 64, GX_TF_RGB565, GX_REPEAT, GX_REPEAT, GX_FALSE);
	pc_gfx_load_tex_obj(&to, GX_TEXMAP0);
	setup_modulate();
	pc_gfx_set_chan_ctrl(GX_COLOR0A0, GX_FALSE, GX_SRC_REG, GX_SRC_VTX, 0, GX_DF_NONE, GX_AF_NONE);
	pc_gfx_begin(GX_QUADS, GX_VTXFMT0, 4);
	pc_gfx_position(40, 40, -10);   pc_gfx_color(255, 255, 255, 255); pc_gfx_texcoord(0, 0);
	pc_gfx_position(240, 40, -10);  pc_gfx_color(255, 255, 255, 255); pc_gfx_texcoord(2, 0);
	pc_gfx_position(240, 240, -10); pc_gfx_color(255, 255, 255, 255); pc_gfx_texcoord(2, 2);
	pc_gfx_position(40, 240, -10);  pc_gfx_color(255, 255, 255, 255); pc_gfx_texcoord(0, 2);
	pc_gfx_end();
	setup_passclr();
	pc_gfx_begin(GX_TRIANGLES, GX_VTXFMT0, 3);
	pc_gfx_position(300, 40, -10);  pc_gfx_color(255, 0, 0, 255);
	pc_gfx_position(600, 60, -10);  pc_gfx_color(0, 255, 0, 255);
	pc_gfx_position(400, 260, -10); pc_gfx_color(0, 0, 255, 255);
	pc_gfx_end();
}

int main()
{
	pc_gfx_init();
	make_checker(tex, 64, 64);
	pc_gfx_set_copy_clear(GXColor{ 20, 20, 60, 255 }, 0xFFFFFF);
	const int sizes[][2] = { { 320, 240 }, { 160, 120 }, { 224, 168 } };
	const char* names[] = { "/tmp/pres_full.ppm", "/tmp/pres_160.ppm", "/tmp/pres_224.ppm" };
	for (int i = 0; i < 3; ++i) {
		raster_set_size(sizes[i][0], sizes[i][1]);
		raster_clear(0xFF3C1414u, 1.0f);
		pc_gfx_set_viewport(0, 0, 640, 480, 0, 1); // marks the draw state dirty so the clip rect is rebuilt
		scene();
		pc_gfx_copy_disp(0, GX_TRUE);
		dump_fb(names[i]);
		printf("size %dx%d tris=%u px=%u\n", gRtW, gRtH, gRStats.trisDrawn, gRStats.pixels);
	}
	return 0;
}
