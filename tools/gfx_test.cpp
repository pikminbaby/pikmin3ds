// Host test for the 3DS software renderer: draws synthetic scenes through the
// same pc_gfx_* calls the game makes and writes PPM images.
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

int main()
{
	pc_gfx_init();
	GXColor black = { 20, 20, 60, 255 };
	pc_gfx_set_copy_clear(black, 0xFFFFFF);
	pc_gfx_copy_disp(0, GX_TRUE);

	// ---- 2D: textured quad + gradient quad + alpha quad
	Mtx44 P; ortho(P, 0, 480, 0, 640, 0, 1000);
	pc_gfx_set_projection(P, GX_ORTHOGRAPHIC);
	pc_gfx_set_viewport(0, 0, 640, 480, 0, 1);
	pc_gfx_set_scissor(0, 0, 640, 480);
	Mtx I = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
	pc_gfx_load_pos_mtx(I, 0); pc_gfx_set_current_mtx(0);
	pc_gfx_set_cull_mode(GX_CULL_NONE);
	pc_gfx_set_z_mode(GX_FALSE, GX_ALWAYS, GX_FALSE);
	pc_gfx_clear_vtx_desc();

	static unsigned char tex[64 * 64 * 2];
	make_checker(tex, 64, 64);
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

	pc_gfx_set_blend_mode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_COPY);
	pc_gfx_begin(GX_QUADS, GX_VTXFMT0, 4);
	pc_gfx_position(200, 150, -10); pc_gfx_color(255, 255, 0, 128);
	pc_gfx_position(500, 150, -10); pc_gfx_color(255, 255, 0, 128);
	pc_gfx_position(500, 300, -10); pc_gfx_color(255, 255, 0, 128);
	pc_gfx_position(200, 300, -10); pc_gfx_color(255, 255, 0, 128);
	pc_gfx_end();
	pc_gfx_set_blend_mode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_COPY);
	dump("/tmp/gfx_2d.ppm");

	// ---- 3D: cube from a display list with indexed arrays, lit
	pc_gfx_copy_disp(0, GX_TRUE);
	persp(P, 50, 4.0f / 3.0f, 1, 1000);
	pc_gfx_set_projection(P, GX_PERSPECTIVE);
	pc_gfx_set_z_mode(GX_TRUE, GX_LEQUAL, GX_TRUE);
	{
		const char* cm = getenv("CULLMODE");
		pc_gfx_set_cull_mode(cm ? (GXCullMode)atoi(cm) : GX_CULL_BACK);
	}

	static float pos[8][3] = { { -1, -1, -1 }, { 1, -1, -1 }, { 1, 1, -1 }, { -1, 1, -1 }, { -1, -1, 1 }, { 1, -1, 1 }, { 1, 1, 1 }, { -1, 1, 1 } };
	static float nrm[6][3] = { { 0, 0, -1 }, { 0, 0, 1 }, { -1, 0, 0 }, { 1, 0, 0 }, { 0, -1, 0 }, { 0, 1, 0 } };
	static float uv[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
	// GX treats CLOCKWISE (as seen on screen) triangles as front-facing (the original
	// game's models are wound that way), so list each face clockwise from outside.
	static int faces[6][4] = { { 2, 3, 0, 1 }, { 7, 6, 5, 4 }, { 3, 7, 4, 0 }, { 6, 2, 1, 5 }, { 4, 5, 1, 0 }, { 2, 6, 7, 3 } };
	static unsigned char dl[8 + 6 * (3 + 4 * 5)];
	size_t o = 0;
	for (int f = 0; f < 6; ++f) {
		dl[o++] = 0x80; dl[o++] = 0; dl[o++] = 4;
		for (int v = 0; v < 4; ++v) {
			dl[o++] = 0; dl[o++] = (unsigned char)faces[f][v];     // pos idx16
			dl[o++] = (unsigned char)f;                            // nrm idx8
			dl[o++] = 0; dl[o++] = (unsigned char)v;               // tex idx16
		}
	}
	pc_gfx_clear_vtx_desc();
	pc_gfx_set_vtx_desc(GX_VA_POS, GX_INDEX16);
	pc_gfx_set_vtx_desc(GX_VA_NRM, GX_INDEX8);
	pc_gfx_set_vtx_desc(GX_VA_TEX0, GX_INDEX16);
	pc_gfx_set_vtx_attr_fmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	pc_gfx_set_vtx_attr_fmt(GX_VTXFMT0, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
	pc_gfx_set_vtx_attr_fmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
	pc_gfx_set_array(GX_VA_POS, pos, 12);
	pc_gfx_set_array(GX_VA_NRM, nrm, 12);
	pc_gfx_set_array(GX_VA_TEX0, uv, 8);

	// light
	unsigned char lt[64] = {};
	pc_gfx_init_light_pos(lt, 5, 5, 5);
	pc_gfx_init_light_color(lt, GXColor{ 255, 255, 255, 255 });
	pc_gfx_init_light_attn(lt, 1, 0, 0, 1, 0, 0);
	pc_gfx_load_light(lt, 1);
	pc_gfx_set_chan_ctrl(GX_COLOR0A0, GX_TRUE, GX_SRC_REG, GX_SRC_REG, 1, GX_DF_CLAMP, GX_AF_SPOT);
	pc_gfx_set_chan_amb_color(GX_COLOR0A0, GXColor{ 60, 60, 60, 255 });
	pc_gfx_set_chan_mat_color(GX_COLOR0A0, GXColor{ 255, 255, 255, 255 });
	setup_modulate();
	pc_gfx_load_tex_obj(&to, GX_TEXMAP0);
	// model-view: rotate about y and x, push back 5
	float ay = 0.7f, ax = 0.5f;
	Mtx M;
	float cy = cosf(ay), sy = sinf(ay), cx = cosf(ax), sx = sinf(ax);
	// R = Rx * Ry
	M[0][0] = cy;       M[0][1] = 0;   M[0][2] = sy;       M[0][3] = 0;
	M[1][0] = sx * sy;  M[1][1] = cx;  M[1][2] = -sx * cy; M[1][3] = 0;
	M[2][0] = -cx * sy; M[2][1] = sx;  M[2][2] = cx * cy;  M[2][3] = -5;
	pc_gfx_load_pos_mtx(M, 0);
	pc_gfx_load_nrm_mtx(M, 0);
	pc_gfx_call_display_list(dl, (unsigned)o);
	{ const char* o = getenv("OUT3D"); dump(o ? o : "/tmp/gfx_3d.ppm"); }
	printf("tris=%u drawn=%u px=%u\n", gRStats.tris, gRStats.trisDrawn, gRStats.pixels);
	return 0;
}
