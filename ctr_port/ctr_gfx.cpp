// GX renderer for the 3DS: a CPU software renderer behind the pc_gfx_* API that
// the PC port's game code already calls.
//
//   state setters  -> plain tables here
//   display lists  -> decoded here (vertices, BP/XF register writes)
//   vertices       -> view-space transform, GX lighting, texgen, projection
//   triangles      -> ctr_raster.cpp (z-buffer, TEV, blending)
//   GXCopyDisp     -> converts the 320x240 colour buffer to the top screen
#ifdef __3DS__
#include <3ds.h>
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <initializer_list>
#include "pc_port/gl/pc_gfx.h"
#include "pc_port/gl/pc_gx_xf_load.h"
#include "ctr_gfx_int.h"
#include "ctr_gpu.h"
#include "ctr_trace.h"
#include "ctr_prof.h"

#ifndef __3DS__
volatile unsigned gCtrFrame = 0;
#endif

uint64_t gCtrIdleTicks = 0; // time the game spent deliberately waiting (frame limiter + v-sync)
extern "C" uint64_t ctr_tick_now(void) { return prof_now(); }
// the game thread's frame, phase by phase (ctr_phase.h): each mark closes the running phase
static uint64_t sPhAcc[CTRP_COUNT];
static uint64_t sPhLast = 0;
static int sPhCur = 0;
extern "C" void ctr_prof_mark(int phase)
{
	const uint64_t now = prof_now();
	if (sPhLast) sPhAcc[sPhCur] += now - sPhLast;
	sPhLast = now;
	sPhCur = (phase >= 0 && phase < CTRP_COUNT) ? phase : 0;
}
extern unsigned gAudDecodes; extern uint64_t gAudDecodeTk; size_t pc_audio_cache_bytes(void);
extern uint64_t gAudTickTk;   // pc_audio.cpp: game thread time in the music sequencer (inside "poll")
static void phase_report(unsigned n)
{
	if (!n) n = 1;
	printf("[main] music sequencer (in poll) %.1f ms per frame | waves decoded %.1f per frame (%.1f ms), wave cache %u KB\n",
	       PROF_MS(gAudTickTk) / n, (double)gAudDecodes / n, PROF_MS(gAudDecodeTk) / n, (unsigned)(pc_audio_cache_bytes() >> 10));
	gAudTickTk = 0; gAudDecodes = 0; gAudDecodeTk = 0;
	double m[CTRP_COUNT], tot = 0;
	for (int i = 0; i < CTRP_COUNT; ++i) { m[i] = PROF_MS(sPhAcc[i]) / n; tot += m[i]; sPhAcc[i] = 0; }
	printf("[main] ms per frame: update %.1f | sim %.1f | ai %.1f | draw %.1f | done %.1f | msgs %.1f | retrace %.1f | overlays %.1f"
	       " | present %.1f | poll %.1f | copydisp %.1f | input %.1f | loop %.1f | after %.1f | sleep %.1f | total %.1f\n",
	       m[CTRP_UPDATE], m[CTRP_SIM], m[CTRP_AI], m[CTRP_DRAW], m[CTRP_DONE], m[CTRP_MSGS], m[CTRP_RETRACE], m[CTRP_OVERLAY],
	       m[CTRP_PRESENT], m[CTRP_POLL], m[CTRP_COPYDISP], m[CTRP_INPUT], m[CTRP_LOOP], m[CTRP_AFTER], m[CTRP_SLEEP], tot);
	const double w = m[CTRP_W_SOUND] + m[CTRP_W_MAP] + m[CTRP_W_TEKI] + m[CTRP_W_PIKI] + m[CTRP_W_PANIM] + m[CTRP_W_NAVI] + m[CTRP_W_OBJ] +
	                 m[CTRP_W_SHADOW] + m[CTRP_W_XLU] + m[CTRP_W_WORK] + m[CTRP_W_PELLET] + m[CTRP_W_PLANT];
	if (w > 0.05)
		printf("[main] world draw ms per frame: sound %.1f | map %.1f | enemies %.1f | pikmin %.1f (of it animation %.1f) | captains+boss %.1f"
		       " | items %.1f | gates/bridges %.1f | pellets %.1f | plants %.1f | shadows %.1f | water/effects %.1f | total %.1f\n",
		       m[CTRP_W_SOUND], m[CTRP_W_MAP], m[CTRP_W_TEKI], m[CTRP_W_PIKI] + m[CTRP_W_PANIM], m[CTRP_W_PANIM], m[CTRP_W_NAVI], m[CTRP_W_OBJ],
		       m[CTRP_W_WORK], m[CTRP_W_PELLET], m[CTRP_W_PLANT], m[CTRP_W_SHADOW], m[CTRP_W_XLU], w);
}

extern bool gFrameReady;

// The state setters' bodies. The pc_gfx_* functions call them directly, or, with the render thread on (fast mode,
// ctr_rt.inc), record the call and the worker thread calls them when it draws the frame.
static void impl_set_projection(const f32 (*mtx)[4]);
static void impl_set_viewport(f32 x, f32 y, f32 w, f32 h);
static void impl_set_scissor(u32 x, u32 y, u32 w, u32 h);
static void impl_load_pos_mtx(const f32 (*mtx)[4], u32 id);
static void impl_set_current_mtx(u32 id);
static void impl_load_nrm_mtx(const f32 (*mtx)[4], u32 id);
static void impl_load_tex_mtx(const f32 (*mtx)[4], u32 id);
static void impl_set_tex_coord_gen(GXTexCoordID coord, GXTexGenType type, GXTexGenSrc src, u32 mtx);
static void impl_set_z_mode(GXBool en, GXCompare f, GXBool upd);
static void impl_set_blend_mode(GXBlendMode t, GXBlendFactor s, GXBlendFactor d, GXLogicOp op);
static void impl_set_cull_mode(GXCullMode m);
static void impl_set_pipeline_state(const PcGfxPipelineState& s);
static void impl_set_color_update(GXBool u);
static void impl_set_alpha_update(GXBool u);
static void impl_set_alpha_compare(GXCompare c0, u8 r0, GXAlphaOp op, GXCompare c1, u8 r1);
static void impl_set_fog(int enabled, float startZ, float endZ, float nearZ, float farZ, unsigned char r, unsigned char g, unsigned char b);
static void impl_set_fog_allowed(int allowed);
static void impl_bottom_pass(int on);
static void impl_set_chan_ctrl(GXChannelID chan, GXBool en, GXColorSrc amb, GXColorSrc mat, u32 mask, GXDiffuseFn diff, GXAttnFn attn);
static void impl_set_chan_mat_color(GXChannelID chan, GXColor c);
static void impl_set_chan_amb_color(GXChannelID chan, GXColor c);
static void impl_load_light(const void* o, u32 mask);
static void impl_set_tev_order(GXTevStageID stage, GXTexCoordID coord, GXTexMapID map, GXChannelID chan);
static void impl_set_num_tev_stages(u8 n);
static void impl_set_num_chans(u8 n);
static void impl_set_tev_color_in(GXTevStageID s, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d);
static void impl_set_tev_alpha_in(GXTevStageID s, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d);
static void impl_set_tev_color_op(GXTevStageID s, GXTevOp op, GXTevBias bias, GXTevScale sc, GXBool clamp, GXTevRegID out);
static void impl_set_tev_alpha_op(GXTevStageID s, GXTevOp op, GXTevBias bias, GXTevScale sc, GXBool clamp, GXTevRegID out);
static void impl_set_tev_color(GXTevRegID r, GXColor c);
static void impl_set_tev_color_s10(GXTevRegID r, GXColorS10 c);
static void impl_set_tev_kcolor(GXTevKColorID id, GXColor c);
static void impl_set_tev_kcolor_sel(GXTevStageID s, GXTevKColorSel sel);
static void impl_set_tev_kalpha_sel(GXTevStageID s, GXTevKAlphaSel sel);
static void impl_set_tev_swap_mode(GXTevStageID s, GXTevSwapSel ras, GXTevSwapSel tex);
static void impl_set_tev_swap_mode_table(GXTevSwapSel t, GXTevColorChan r, GXTevColorChan g, GXTevColorChan b, GXTevColorChan a);

namespace {

typedef uint8_t u8_;

// ---------------------------------------------------------------------------
// Time / logging
// ---------------------------------------------------------------------------
static unsigned now_ms()
{
#ifdef __3DS__
	return (unsigned)osGetTime();
#else
	return 0;
#endif
}

static void note_once(const char* what, unsigned a = 0)
{
	static const char* seen[24];
	static unsigned seenA[24];
	static int n = 0;
#ifdef __3DS__
	static LightLock lock = 1;               // the render thread's worker notes things too
	LightLock_Lock(&lock);
#endif
	bool fresh = n < 24;
	for (int i = 0; fresh && i < n; ++i)
		if (seen[i] == what && seenA[i] == a) fresh = false;
	if (fresh) { seen[n] = what; seenA[n++] = a; }
#ifdef __3DS__
	LightLock_Unlock(&lock);
#endif
	if (!fresh) return;
	printf("[gfx] %s (%u)\n", what, a);
	fflush(stdout);
}

// ---------------------------------------------------------------------------
// Self-profile (printed into the log every ~2 s)
// ---------------------------------------------------------------------------
struct ProfAcc {
	uint64_t dl, imm, prim, tex, texDec, ctx, present, clear;
	unsigned ctxBuilds, texLoads, texDecodes, dlCount;
} gP;

struct ProfEnt {
	uint32_t sig;
	uint64_t ticks;
	unsigned px, tris, calls;
	uint8_t nstg, fast, blend, bsrc, bdst, z, aTest, nsamp, cull;
	uint8_t cc[4][4], ca[4][4], cop[4], aop[4], bias[4], scale[4], ras[4], out[4];
	int8_t samp[4];
};
ProfEnt gPE[40];
int gPEn = 0;

// ---------------------------------------------------------------------------
// GX state
// ---------------------------------------------------------------------------
float gPos[64][12];
float gNrm[64][9];
float gTexM[64][12];
float gProj[16];
// Set while the bottom screen is being drawn with the game's own 2D code (ctr_radar.cpp): GX's 640x480 maps to 320x240.
static int gCtrBottomPass = 0;
// GXSetFog, as the game asks for it (the GPU path draws it; the CPU renderer ignores it)
static int gFogReq = 0, gFogAllowed = 1;
static float gFogStart = 0.f, gFogEnd = 0.f;
static uint32_t gFogRGB = 0;
float gClipM[64][16];   // projection * position matrix, per matrix id (lazy)
bool gClipOk[64];
unsigned gCurMtx = 0;

float gVpX = 0, gVpY = 0, gVpW = 640, gVpH = 480;
unsigned gScX = 0, gScY = 0, gScW = 640, gScH = 480;

int gVtxDesc[GX_VA_MAX_ATTR];
uint32_t gVtxSerial = 1;   // M54: bumped on every vertex layout change (see gpu_ctx_hash)
struct VFmt { int cnt, type, frac; };
VFmt gVtxFmt[8][GX_VA_MAX_ATTR];
struct VArr { const uint8_t* base; unsigned stride; };
VArr gVtxArr[GX_VA_MAX_ATTR];

struct Chan {
	bool en; int matSrc, ambSrc; unsigned mask; int diff, attn;
	bool aEn; int aMatSrc, aAmbSrc; unsigned aMask; int aDiff, aAttn;
	float mat[4], amb[4];
};
Chan gCh[2];
struct Light { float pos[3], dir[3], a[3], k[3], col[4]; bool active; };
Light gLights[8];

struct TevS {
	int cc[4], ca[4];
	int cop, cbias, cscale, cclamp, cout;
	int aop, abias, ascale, aclamp, aout;
	int texMap, texCoord; bool texEn; int ras;
	int kcsel, kasel; int rasSwap, texSwap;
};
TevS gTev[MAXSTG];
int gNumTev = 1;
// M69b: GXSetNumChans (was ignored). With fewer than 2 colour channels GX hands TEV zero for channel 1; the port used
// channel 1's stale material colour (often white), which turned bulborbs white and pellets grey. -1 = never set.
int gNumChans = -1;
int gTevReg[4][4];
int gKonst[4][4];
int gSwapTbl[4][4] = { { 0, 1, 2, 3 }, { 0, 0, 0, 3 }, { 1, 1, 1, 3 }, { 2, 2, 2, 3 } };

struct TGen { bool active; int type, src, mtx; };
TGen gTG[8];

PcGfxPipelineState gPipe;
int gAlphaC0 = GX_ALWAYS, gAlphaC1 = GX_ALWAYS, gAlphaOp = GX_AOP_AND, gAlphaR0 = 0, gAlphaR1 = 0;
bool gColorUpd = true, gAlphaUpd = true;
Pix gClearColor = 0xFF000000u;
float gClearZ = 1.0f;
bool gDirty = true;
bool gInited = false;
bool gGpuOn = false;                 // PICA200 renderer active (else the CPU rasterizer)
uint32_t gRcSerial = 0;              // bumped whenever the material context is rebuilt
uint32_t gAlphaTblSerial = 0;        // bumped whenever gRC.alphaPass is rebuilt
int gSampMap[MAXSAMP], gSampCoord[MAXSAMP]; // GX texmap / texcoord set of each sampler in gRC
unsigned gFrameSerial = 1;

// Render thread (fast mode, ctr_rt.inc). While it runs, the GX state above belongs to the worker thread; the game's
// thread (the front end) keeps its own copy of the few things it reads itself.
bool gRt = false;
// render thread: bumped whenever something the draw state is built from may have changed (ctr_rt.inc); the worker
// rebuilds the state only then, instead of before every display list
unsigned gWEpoch = 1, gWRebuilds = 0;
unsigned gFeCurMtx = 0;                    // for the matrix of immediate-mode vertices
PcGfxPipelineState gFePipe;                // what pc_gfx_get_pipeline_state returns
int gFeAlphaC0 = GX_ALWAYS, gFeAlphaC1 = GX_ALWAYS, gFeAlphaOp = GX_AOP_AND, gFeAlphaR0 = 0, gFeAlphaR1 = 0;
const TexImg* gFeTexSel[8];                // texture of each texmap, in the front end's texture cache
static void rt_emit_loadtex(int id, const TexImg* t);
static void rt_grave(void* p);             // free p once the worker is done with the frame being recorded

// ---------------------------------------------------------------------------
// Textures
// ---------------------------------------------------------------------------
struct TexObjData {
	const void* img;
	uint16_t w, h;
	uint8_t fmt, wrapS, wrapT, ci;
	const void* pal;
	uint16_t npal;
	uint8_t palFmt, pad;
};
struct TlutData { const void* lut; uint16_t n; uint8_t fmt; uint8_t pad; };
TlutData gTlut[32];

enum { TEX_RGBA_RAW = 0xFF };

struct TexEntry {
	bool used;
	const void* img; const void* pal;
	uint16_t w, h, npal;
	uint8_t fmt, palFmt;
	uint32_t sig;
	unsigned lastFrame, checkedFrame;
	unsigned bornFrame;   // M51: the pixels are re-checked every frame only while young or once they were seen to change
	bool dynamic;
	TexImg tex;
	size_t bytes;
};
enum { TEXTAB = 1024, TEXBUDGET = 12 * 1024 * 1024 };
TexEntry* gTexTab = 0;
size_t gTexBytes = 0;
unsigned gTexCreated = 0, gTexReleased = 0, gTexPeak = 0;
const TexImg* gTexSel[8];

static inline uint32_t pack(int r, int g, int b, int a) { return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24); }
static inline int e5(int v) { return (v << 3) | (v >> 2); }
static inline int e6(int v) { return (v << 2) | (v >> 4); }

static size_t tex_bytes(int w, int h, int fmt)
{
	int tw = 4, th = 4, bpt = 32;
	switch (fmt) {
	case GX_TF_I4: tw = 8; th = 8; break;
	case GX_TF_I8: case GX_TF_IA4: tw = 8; th = 4; break;
	case GX_TF_IA8: case GX_TF_RGB565: case GX_TF_RGB5A3: break;
	case GX_TF_RGBA8: bpt = 64; break;
	case GX_TF_CMPR: tw = 8; th = 8; break;
	case GX_TF_C4: tw = 8; th = 8; break;
	case GX_TF_C8: tw = 8; th = 4; break;
	case GX_TF_C14X2: break;
	case TEX_RGBA_RAW: return (size_t)w * h * 4;
	default: return 0;
	}
	return (size_t)((w + tw - 1) / tw) * ((h + th - 1) / th) * bpt;
}

static uint32_t sig_of(const void* img, size_t n)
{
	const uint8_t* p = (const uint8_t*)img;
	uint32_t h = 2166136261u;
	size_t step = (n / 4) / 128;
	if (step < 1) step = 1;
	for (size_t i = 0; i + 4 <= n; i += step * 4) {
		uint32_t w;
		memcpy(&w, p + i, 4);
		h = (h ^ w) * 16777619u;
	}
	return h;
}

static uint32_t pal_color(const uint8_t* p, int fmt)
{
	const unsigned v = ((unsigned)p[0] << 8) | p[1];
	if (fmt == GX_TL_IA8) return pack(v >> 8, v >> 8, v >> 8, v & 255);
	if (fmt == GX_TL_RGB565) return pack(e5(v >> 11), e6((v >> 5) & 63), e5(v & 31), 255);
	if (v & 0x8000) return pack(e5((v >> 10) & 31), e5((v >> 5) & 31), e5(v & 31), 255);
	return pack(((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17, ((v >> 12) & 7) * 255 / 7);
}

static void decode_tex(const TexObjData& d, uint32_t* out)
{
	const int w = d.w, h = d.h, fmt = d.fmt;
	const uint8_t* src = (const uint8_t*)d.img;
	if (fmt == TEX_RGBA_RAW) { memcpy(out, src, (size_t)w * h * 4); return; }
	int tw = 4, th = 4, bpt = 32;
	switch (fmt) {
	case GX_TF_I4: tw = 8; th = 8; break;
	case GX_TF_I8: case GX_TF_IA4: tw = 8; th = 4; break;
	case GX_TF_RGBA8: bpt = 64; break;
	case GX_TF_CMPR: tw = 8; th = 8; break;
	case GX_TF_C4: tw = 8; th = 8; break;
	case GX_TF_C8: tw = 8; th = 4; break;
	default: break;
	}
	const bool known = tex_bytes(w, h, fmt) != 0;
	if (!known) {
		note_once("texture format not decoded", fmt);
		const uint32_t fill = (fmt == GX_TF_Z8 || fmt == GX_TF_Z16 || fmt == GX_TF_Z24X8) ? 0xFFFFFFFFu : 0u;
		for (int i = 0; i < w * h; ++i) out[i] = fill;
		return;
	}
	const uint8_t* pal = (const uint8_t*)d.pal;
	if ((fmt == GX_TF_C4 || fmt == GX_TF_C8 || fmt == GX_TF_C14X2) && !pal) {
		for (int i = 0; i < w * h; ++i) out[i] = 0;
		return;
	}
	size_t tile = 0;
	for (int ty = 0; ty < h; ty += th) {
		for (int tx = 0; tx < w; tx += tw, tile += bpt) {
			const uint8_t* t = src + tile;
			for (int y = 0; y < th; ++y) {
				const int py = ty + y;
				if (py >= h) break;
				for (int x = 0; x < tw; ++x) {
					const int px = tx + x;
					if (px >= w) break;
					const int idx = y * tw + x;
					uint32_t c = 0xFFFFFFFFu;
					switch (fmt) {
					case GX_TF_I4: {
						const int b = t[idx >> 1];
						const int i = ((idx & 1) ? b : (b >> 4)) & 15;
						c = pack(i * 17, i * 17, i * 17, i * 17);
						break;
					}
					case GX_TF_I8: { const int i = t[idx]; c = pack(i, i, i, i); break; }
					case GX_TF_IA4: { const int b = t[idx]; const int a = (b >> 4) * 17, i = (b & 15) * 17; c = pack(i, i, i, a); break; }
					case GX_TF_IA8: { const int a = t[idx * 2], i = t[idx * 2 + 1]; c = pack(i, i, i, a); break; }
					case GX_TF_RGB565: {
						const unsigned v = ((unsigned)t[idx * 2] << 8) | t[idx * 2 + 1];
						c = pack(e5(v >> 11), e6((v >> 5) & 63), e5(v & 31), 255);
						break;
					}
					case GX_TF_RGB5A3: c = pal_color(t + idx * 2, GX_TL_RGB5A3); break;
					case GX_TF_RGBA8: c = pack(t[idx * 2 + 1], t[32 + idx * 2], t[33 + idx * 2], t[idx * 2]); break;
					case GX_TF_CMPR: {
						const uint8_t* e = t + ((y >> 2) * 2 + (x >> 2)) * 8;
						const unsigned c0 = ((unsigned)e[0] << 8) | e[1], c1 = ((unsigned)e[2] << 8) | e[3];
						int col[4][4];
						col[0][0] = e5(c0 >> 11); col[0][1] = e6((c0 >> 5) & 63); col[0][2] = e5(c0 & 31); col[0][3] = 255;
						col[1][0] = e5(c1 >> 11); col[1][1] = e6((c1 >> 5) & 63); col[1][2] = e5(c1 & 31); col[1][3] = 255;
						if (c0 > c1) {
							for (int k = 0; k < 3; ++k) {
								col[2][k] = (2 * col[0][k] + col[1][k]) / 3;
								col[3][k] = (col[0][k] + 2 * col[1][k]) / 3;
							}
							col[2][3] = col[3][3] = 255;
						} else {
							for (int k = 0; k < 3; ++k) { col[2][k] = (col[0][k] + col[1][k]) / 2; col[3][k] = 0; }
							col[2][3] = 255; col[3][3] = 0;
						}
						const int sel = (e[4 + (y & 3)] >> (6 - (x & 3) * 2)) & 3;
						c = pack(col[sel][0], col[sel][1], col[sel][2], col[sel][3]);
						break;
					}
					case GX_TF_C4: {
						const int b = t[idx >> 1];
						const int i = (idx & 1) ? (b & 15) : (b >> 4);
						c = (i < d.npal) ? pal_color(pal + i * 2, d.palFmt) : 0;
						break;
					}
					case GX_TF_C8: {
						const int i = t[idx];
						c = (i < d.npal) ? pal_color(pal + i * 2, d.palFmt) : 0;
						break;
					}
					case GX_TF_C14X2: {
						const int i = (((int)t[idx * 2] << 8) | t[idx * 2 + 1]) & 0x3FFF;
						c = (i < d.npal) ? pal_color(pal + i * 2, d.palFmt) : 0;
						break;
					}
					default: break;
					}
					out[py * w + px] = c;
				}
			}
		}
	}
}

static void tex_free(TexEntry& e)
{
	if (gRt) {
		// the worker keeps its own copy of the selection: tell it first, then free (ctr_gpu_tex_free records that too)
		for (int i = 0; i < 8; ++i) if (gFeTexSel[i] == &e.tex) { gFeTexSel[i] = 0; rt_emit_loadtex(i, 0); }
	} else {
		for (int i = 0; i < 8; ++i) if (gTexSel[i] == &e.tex) { gTexSel[i] = 0; gDirty = true; }
	}
	if (e.tex.gpu) { gTexBytes -= e.bytes; gTexReleased++; ctr_gpu_tex_free(e.tex.gpu); }
	else if (e.tex.px) { free(e.tex.px); gTexBytes -= e.bytes; gTexReleased++; }
	memset(&e, 0, sizeof(e));
}

static void tex_evict(bool all)
{
	for (int i = 0; i < TEXTAB; ++i)
		if (gTexTab[i].used && (all || gTexTab[i].lastFrame + 1 < gFrameSerial)) tex_free(gTexTab[i]);
}

// decode target for GPU uploads (kept between calls)
static uint32_t* gpu_scratch(size_t bytes)
{
	static uint32_t* buf = 0;
	static size_t cap = 0;
	if (bytes > cap) {
		uint32_t* p = (uint32_t*)realloc(buf, bytes);
		if (!p) return 0;
		buf = p; cap = bytes;
	}
	return buf;
}

// textures that did not fit recently: not retried every frame (each retry decodes the whole image again)
static uint32_t gTexFailKey[32], gTexFailFrame[32];

static const TexImg* tex_create_gpu(const TexObjData& d, uint32_t key, size_t nbytes, int freeSlot, int oldest)
{
	for (int i = 0; i < 32; ++i)
		if (gTexFailKey[i] == key && gFrameSerial - gTexFailFrame[i] < 90) return 0;
	uint32_t* tmp = gpu_scratch((size_t)d.w * d.h * 4);
	if (!tmp) return 0;
	{
		const uint64_t t0 = prof_now();
		decode_tex(d, tmp);
		gP.texDec += prof_now() - t0;
		++gP.texDecodes;
	}
	// The game's text: its font sheet (bigFont, 504x1008 IA4) is kept at full size, as RGBA4 -- IA4 has 4 bits a
	// channel, so that is exact, and half the memory of RGBA8 (1 MB). Halved twice it had 6-pixel letters nobody
	// could read; halved once (M26) 12-pixel ones, still soft. If it does not fit, the halved path below is used.
	GpuTexture* g = 0;
	if (d.fmt == GX_TF_IA4 && (d.w > 256 || d.h > 256) && d.w <= 1024 && d.h <= 1024) g = ctr_gpu_tex_create_4bit(tmp, d.w, d.h);
	if (!g) {
	// The top screen is 400x240: anything bigger than 256 texels on a side is halved (a quarter of the memory).
	// Intensity+alpha textures are halved only above 512.
	const int maxSide = (d.fmt == GX_TF_IA4 || d.fmt == GX_TF_IA8) ? 512 : 256;
	int uw = d.w, uh = d.h;
	while (uw > maxSide || uh > maxSide) {
		const int nw = uw > 1 ? uw / 2 : 1, nh = uh > 1 ? uh / 2 : 1;
		for (int y = 0; y < nh; ++y)
			for (int x = 0; x < nw; ++x) {
				const int x0 = x * uw / nw, y0 = y * uh / nh;
				const int x1 = (x0 + 1 < uw) ? x0 + 1 : x0, y1 = (y0 + 1 < uh) ? y0 + 1 : y0;
				const uint32_t a = tmp[y0 * uw + x0], b = tmp[y0 * uw + x1], c = tmp[y1 * uw + x0], e = tmp[y1 * uw + x1];
				uint32_t o = 0;
				for (int sh = 0; sh < 32; sh += 8)
					o |= ((((a >> sh) & 255) + ((b >> sh) & 255) + ((c >> sh) & 255) + ((e >> sh) & 255) + 2) >> 2) << sh;
				tmp[y * nw + x] = o;     // in place: the read position is always at or after the write position
			}
		uw = nw; uh = nh;
	}
	g = ctr_gpu_tex_create(tmp, uw, uh);
	if (!g) { tex_evict(false); g = ctr_gpu_tex_create(tmp, uw, uh); }
	}
	if (!g) {
		static int rr = 0;
		gTexFailKey[rr] = key; gTexFailFrame[rr] = gFrameSerial; rr = (rr + 1) & 31;
	}
	// (no "evict everything" retry: that also threw out the textures this frame still uses, so every frame re-made all
	// of them -- the 1 FPS in the first level. A texture that does not fit is drawn untextured for now.)
	if (!g) { note_once("gpu: texture does not fit in memory", (unsigned)d.w * d.h); return 0; }
	int use = freeSlot >= 0 ? freeSlot : oldest;
	if (use < 0) use = (int)(key & (TEXTAB - 1));
	if (gTexTab[use].used) tex_free(gTexTab[use]);
	TexEntry& e = gTexTab[use];
	e.used = true; e.img = d.img; e.pal = d.pal; e.w = d.w; e.h = d.h; e.npal = d.npal;
	e.fmt = d.fmt; e.palFmt = d.palFmt;
	e.tex.px = 0; e.tex.gpu = g; e.tex.w = d.w; e.tex.h = d.h;
	e.tex.wrapS = d.wrapS; e.tex.wrapT = d.wrapT;
	e.tex.pow2w = (d.w & (d.w - 1)) == 0; e.tex.pow2h = (d.h & (d.h - 1)) == 0;
	e.bytes = ctr_gpu_tex_bytes(g);
	e.lastFrame = e.checkedFrame = e.bornFrame = gFrameSerial;
	e.dynamic = false;
	e.sig = nbytes ? sig_of(d.img, nbytes) : 0;
	gTexBytes += e.bytes;
	if (gTexBytes > gTexPeak) gTexPeak = (unsigned)gTexBytes;
	gTexCreated++;
	return &e.tex;
}

static const TexImg* tex_lookup(const TexObjData& d)
{
	if (!d.img || !d.w || !d.h) return 0;
	if (!gTexTab) {
		gTexTab = (TexEntry*)calloc(TEXTAB, sizeof(TexEntry));
		if (!gTexTab) return 0;
	}
	const size_t nbytes = tex_bytes(d.w, d.h, d.fmt);
	const uint32_t key = ((uint32_t)(uintptr_t)d.img * 2654435761u) ^ ((uint32_t)(uintptr_t)d.pal * 40503u) ^
	                     ((unsigned)d.w << 16) ^ ((unsigned)d.h << 4) ^ d.fmt ^ ((unsigned)d.palFmt << 9);
	int slot = -1, freeSlot = -1, oldest = -1;
	for (int p = 0; p < 8; ++p) {
		const int i = (int)((key + (unsigned)p * 7u) & (TEXTAB - 1));
		TexEntry& e = gTexTab[i];
		if (!e.used) { if (freeSlot < 0) freeSlot = i; continue; }
		if (e.img == d.img && e.pal == d.pal && e.w == d.w && e.h == d.h && e.fmt == d.fmt && e.palFmt == d.palFmt) { slot = i; break; }
		if (oldest < 0 || e.lastFrame < gTexTab[oldest].lastFrame) oldest = i;
	}
	if (slot >= 0) {
		TexEntry& e = gTexTab[slot];
		e.lastFrame = gFrameSerial;
		// M51: sampling a texture's memory for changes costs cache misses for every texture every frame (~2 ms with a
		// big squad). Textures that have never changed and are past their first second are checked every 8th frame.
		const bool young = gFrameSerial - e.bornFrame < 60;
		const bool due = (e.dynamic || young) ? e.checkedFrame != gFrameSerial : gFrameSerial - e.checkedFrame >= 8;
		if (due && nbytes) {
			e.checkedFrame = gFrameSerial;
			const uint32_t s = sig_of(d.img, nbytes);
			if (s != e.sig) {
				e.sig = s;
				e.dynamic = true;
				const uint64_t t0 = prof_now();
				if (e.tex.gpu) {
					uint32_t* tmp = gpu_scratch((size_t)d.w * d.h * 4);
					if (tmp) { decode_tex(d, tmp); ctr_gpu_tex_update(e.tex.gpu, tmp, d.w, d.h); }
				} else {
					decode_tex(d, e.tex.px);
				}
				gP.texDec += prof_now() - t0;
				++gP.texDecodes;
			}
		}
		return &e.tex;
	}
	// new texture
	const size_t px = (size_t)d.w * d.h * 4;
	if (px > 4 * 1024 * 1024) return 0;
	if (gGpuOn) return tex_create_gpu(d, key, nbytes, freeSlot, oldest);
	if (gTexBytes + px > (size_t)TEXBUDGET) tex_evict(false);
	if (gTexBytes + px > (size_t)TEXBUDGET) tex_evict(true);
	uint32_t* mem = (uint32_t*)malloc(px);
	if (!mem) {
		tex_evict(true);
		mem = (uint32_t*)malloc(px);
		if (!mem) return 0;
	}
	int use = freeSlot >= 0 ? freeSlot : oldest;
	if (use < 0) use = (int)(key & (TEXTAB - 1));
	if (gTexTab[use].used) tex_free(gTexTab[use]);
	TexEntry& e = gTexTab[use];
	e.used = true; e.img = d.img; e.pal = d.pal; e.w = d.w; e.h = d.h; e.npal = d.npal;
	e.fmt = d.fmt; e.palFmt = d.palFmt;
	e.tex.px = mem; e.tex.w = d.w; e.tex.h = d.h;
	e.tex.wrapS = d.wrapS; e.tex.wrapT = d.wrapT;
	e.tex.pow2w = (d.w & (d.w - 1)) == 0; e.tex.pow2h = (d.h & (d.h - 1)) == 0;
	e.bytes = px;
	e.lastFrame = e.checkedFrame = e.bornFrame = gFrameSerial;
	e.dynamic = false;
	e.sig = nbytes ? sig_of(d.img, nbytes) : 0;
	gTexBytes += px;
	if (gTexBytes > gTexPeak) gTexPeak = (unsigned)gTexBytes;
	gTexCreated++;
	{
		const uint64_t t0 = prof_now();
		decode_tex(d, mem);
		gP.texDec += prof_now() - t0;
		++gP.texDecodes;
	}
	return &e.tex;
}

static const TexImg* tex_for_obj(const GXTexObj* obj)
{
	TexObjData d;
	memcpy(&d, obj, sizeof(d));
	const TexImg* t = tex_lookup(d);
	if (!t) return 0;
	// wrap modes belong to the object, not to the cached pixels
	TexEntry* e = (TexEntry*)((const uint8_t*)t - offsetof(TexEntry, tex));
	e->tex.wrapS = d.wrapS; e->tex.wrapT = d.wrapT;
	return t;
}

// ---------------------------------------------------------------------------
// Per-draw context
// ---------------------------------------------------------------------------
struct ShadeCtx {
	bool lit0, lit1;
	bool needNrm, needCol1;
	unsigned usedCoords;
	bool tgProj[4];
} gSC;
RasterCtx gRC;

static void build_ctx()
{
	const uint64_t profT0 = prof_now();
	gDirty = false;
	RasterCtx& C = gRC;
	ShadeCtx& S = gSC;
	memset(&S, 0, sizeof(S));

	// clip rect = scissor ∩ viewport ∩ screen
	{
		const float kx = (float)gRtW / 640.0f, ky = (float)gRtH / 480.0f;
		float sx0 = gScX * kx, sy0 = gScY * ky, sx1 = (gScX + gScW) * kx, sy1 = (gScY + gScH) * ky;
		float vx0 = gVpX * kx, vy0 = gVpY * ky, vx1 = (gVpX + gVpW) * kx, vy1 = (gVpY + gVpH) * ky;
		float x0 = sx0 > vx0 ? sx0 : vx0, y0 = sy0 > vy0 ? sy0 : vy0;
		float x1 = sx1 < vx1 ? sx1 : vx1, y1 = sy1 < vy1 ? sy1 : vy1;
		C.cx0 = x0 < 0 ? 0 : (int)floorf(x0 + 0.5f);
		C.cy0 = y0 < 0 ? 0 : (int)floorf(y0 + 0.5f);
		C.cx1 = x1 > gRtW ? gRtW : (int)floorf(x1 + 0.5f);
		C.cy1 = y1 > gRtH ? gRtH : (int)floorf(y1 + 0.5f);
		C.vpCx = (gVpX + gVpW * 0.5f) * kx;
		C.vpCy = (gVpY + gVpH * 0.5f) * ky;
		C.vpHx = gVpW * 0.5f * kx;
		C.vpHy = gVpH * 0.5f * ky;
	}
	C.zEn = gPipe.zCompare != 0; C.zFunc = (uint8_t)gPipe.zFunc; C.zUpd = gPipe.zUpdate != 0;
	C.colUpd = gColorUpd; C.alphaUpd = gAlphaUpd;
	C.cull = (uint8_t)gPipe.cull;
	switch (gPipe.blendType) {
	case GX_BM_BLEND:
		C.bsrc = (uint8_t)gPipe.blendSrc; C.bdst = (uint8_t)gPipe.blendDst;
		if (C.bsrc == GX_BL_SRCALPHA && C.bdst == GX_BL_INVSRCALPHA) C.blendKind = 1;
		else if (C.bsrc == GX_BL_ONE && C.bdst == GX_BL_ONE) C.blendKind = 2;
		else if (C.bsrc == GX_BL_ONE && C.bdst == GX_BL_ZERO) C.blendKind = 0;
		else C.blendKind = 3;
		break;
	case GX_BM_SUBTRACT: C.blendKind = 4; break;
	default: C.blendKind = 0; break;
	}
	// alpha test table
	{
		bool always = gAlphaC0 == GX_ALWAYS && gAlphaC1 == GX_ALWAYS && gAlphaOp != GX_AOP_XOR && gAlphaOp != GX_AOP_XNOR;
		C.alphaTest = !always;
		// the 256-entry table is only rebuilt when the compare settings change
		static int lastKey[5] = { -1, -1, -1, -1, -1 };
		const int key[5] = { (int)gAlphaC0, (int)gAlphaR0, (int)gAlphaC1, (int)gAlphaR1, (int)gAlphaOp };
		const bool sameKey = memcmp(lastKey, key, sizeof(key)) == 0;
		if (C.alphaTest && !sameKey) {
			memcpy(lastKey, key, sizeof(key));
			++gAlphaTblSerial;
			for (int a = 0; a < 256; ++a) {
				auto cmp = [&](int comp, int ref) -> bool {
					switch (comp) {
					case GX_NEVER: return false;
					case GX_LESS: return a < ref;
					case GX_EQUAL: return a == ref;
					case GX_LEQUAL: return a <= ref;
					case GX_GREATER: return a > ref;
					case GX_NEQUAL: return a != ref;
					case GX_GEQUAL: return a >= ref;
					default: return true;
					}
				};
				const bool p0 = cmp(gAlphaC0, gAlphaR0), p1 = cmp(gAlphaC1, gAlphaR1);
				bool r;
				switch (gAlphaOp) {
				case GX_AOP_AND: r = p0 && p1; break;
				case GX_AOP_OR: r = p0 || p1; break;
				case GX_AOP_XOR: r = p0 != p1; break;
				default: r = p0 == p1; break;
				}
				C.alphaPass[a] = r ? 1 : 0;
			}
		}
	}

	// lighting needs
	S.lit0 = gCh[0].en || gCh[0].aEn;
	S.lit1 = gCh[1].en || gCh[1].aEn;

	// TEV program
	int nst = gNumTev < 1 ? 1 : (gNumTev > MAXSTG ? MAXSTG : gNumTev);
	C.nstg = nst;
	C.nsamp = 0;
	C.plCol1 = -1;
	bool needCol1 = false;
	for (int s = 0; s < nst; ++s) {
		const TevS& t = gTev[s];
		TevStageC& o = C.stg[s];
		for (int k = 0; k < 4; ++k) { o.cc[k] = (uint8_t)t.cc[k]; o.ca[k] = (uint8_t)t.ca[k]; }
		o.cop = (uint8_t)t.cop; o.cbias = (uint8_t)t.cbias; o.cscale = (uint8_t)t.cscale; o.cclamp = (uint8_t)t.cclamp; o.cout = (uint8_t)(t.cout & 3);
		o.aop = (uint8_t)t.aop; o.abias = (uint8_t)t.abias; o.ascale = (uint8_t)t.ascale; o.aclamp = (uint8_t)t.aclamp; o.aout = (uint8_t)(t.aout & 3);
		o.ras = (int8_t)t.ras;
		o.rasSwap = (uint8_t)(t.rasSwap & 3); o.texSwap = (uint8_t)(t.texSwap & 3);
		if (t.ras == 1) needCol1 = true;
		// konst
		{
			const int sel = t.kcsel;
			if (sel < 8) { const int v = (8 - sel) * 255 / 8; o.kc[0] = o.kc[1] = o.kc[2] = (int16_t)v; }
			else if (sel >= 12 && sel <= 15) { const int* k = gKonst[sel - 12]; o.kc[0] = (int16_t)k[0]; o.kc[1] = (int16_t)k[1]; o.kc[2] = (int16_t)k[2]; }
			else if (sel >= 16) { const int ch = (sel - 16) >> 2, kk = (sel - 16) & 3; o.kc[0] = o.kc[1] = o.kc[2] = (int16_t)gKonst[kk][ch]; }
			else o.kc[0] = o.kc[1] = o.kc[2] = 255;
			const int as = t.kasel;
			if (as < 8) o.ka = (int16_t)((8 - as) * 255 / 8);
			else if (as >= 16) { const int ch = (as - 16) >> 2, kk = (as - 16) & 3; o.ka = (int16_t)gKonst[kk][ch]; }
			else o.ka = 255;
		}
		o.samp = -1;
		if (t.texEn && t.texMap >= 0 && t.texMap < 8) {
			const int coord = t.texCoord > 3 ? 3 : t.texCoord;
			const TexImg* img = gTexSel[t.texMap];
			int si = -1;
			for (int q = 0; q < C.nsamp; ++q)
				if (C.samp[q].tex == img && C.samp[q].plane == coord) { si = q; break; }
			if (si < 0 && C.nsamp < MAXSAMP) {
				si = C.nsamp++;
				C.samp[si].tex = img;
				C.samp[si].plane = coord; // fixed up below
				C.samp[si].proj = false;
				gSampMap[si] = t.texMap; gSampCoord[si] = t.texCoord;
			}
			o.samp = (int8_t)si;
			S.usedCoords |= 1u << coord;
		}
	}
	S.needCol1 = needCol1;

	// planes
	int np = 0;
	C.plKind[np] = 0; C.plIdx[np++] = 0;     // z
	C.plKind[np] = 1; C.plIdx[np++] = 0;     // 1/w
	C.plCol0 = np;
	for (int k = 0; k < 4; ++k) { C.plKind[np] = 2; C.plIdx[np++] = (uint8_t)k; }
	if (needCol1) {
		C.plCol1 = np;
		for (int k = 0; k < 4; ++k) { C.plKind[np] = 2; C.plIdx[np++] = (uint8_t)(4 + k); }
	}
	for (int q = 0; q < C.nsamp; ++q) {
		const int coord = C.samp[q].plane;
		const bool proj = gTG[coord].active && gTG[coord].type == GX_TG_MTX3X4;
		S.tgProj[coord] = proj;
		C.samp[q].proj = proj;
		C.samp[q].plane = np;
		for (int k = 0; k < (proj ? 3 : 2); ++k) { C.plKind[np] = 3; C.plIdx[np] = (uint8_t)(8 + coord * 3 + k); ++np; }
	}
	C.npl = np;

	// fast path detection
	C.fastMode = FM_GENERIC;
	C.fastSamp = -1; C.fastRas = -1;
	if (nst == 1) {
		const TevS& t = gTev[0];
		const bool plain = t.cop == GX_TEV_ADD && t.aop == GX_TEV_ADD && t.cbias == GX_TB_ZERO && t.abias == GX_TB_ZERO &&
		                   t.cscale == GX_CS_SCALE_1 && t.ascale == GX_CS_SCALE_1 && t.cout == GX_TEVPREV && t.aout == GX_TEVPREV &&
		                   t.rasSwap == 0 && t.texSwap == 0;
		auto cm = [&](int a, int b, int c, int d) { return t.cc[0] == a && t.cc[1] == b && t.cc[2] == c && t.cc[3] == d; };
		auto am = [&](int a, int b, int c, int d) { return t.ca[0] == a && t.ca[1] == b && t.ca[2] == c && t.ca[3] == d; };
		if (plain) {
			if ((cm(GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_RASC) && am(GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_RASA)) ||
			    (cm(GX_CC_RASC, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO) && am(GX_CA_RASA, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO))) {
				C.fastMode = FM_PASS; C.fastRas = t.ras;
			} else if (cm(GX_CC_ZERO, GX_CC_TEXC, GX_CC_RASC, GX_CC_ZERO) && am(GX_CA_ZERO, GX_CA_TEXA, GX_CA_RASA, GX_CA_ZERO)) {
				C.fastMode = FM_MOD; C.fastRas = t.ras; C.fastSamp = C.stg[0].samp;
			} else if ((cm(GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC) && am(GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA)) ||
			           (cm(GX_CC_TEXC, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO) && am(GX_CA_TEXA, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO))) {
				C.fastMode = FM_REPL; C.fastSamp = C.stg[0].samp;
			}
			if ((C.fastMode == FM_MOD || C.fastMode == FM_REPL) && C.fastSamp < 0) {
				// texture stage without a texture: fall back to the generic path
				C.fastMode = FM_GENERIC;
			}
		}
	}
	for (int i = 0; i < 4; ++i) for (int k = 0; k < 4; ++k) { C.tevReg[i][k] = gTevReg[i][k]; }
	{
		// channel 1: unlit with a register material is just that colour; a lit specular channel is left out rather
		// than replaced by the diffuse channel 0 (adding the diffuse light twice washed the colours out)
		const Chan& c1 = gCh[1];
		C.col1Kind = 0; C.a1Kind = 0;
		for (int k = 0; k < 4; ++k) C.col1[k] = (int16_t)(c1.mat[k] * 255.f + 0.5f);
		if (!c1.en) {
			if (c1.matSrc == GX_SRC_REG) C.col1Kind = 1;
		} else if (c1.attn == GX_AF_SPEC) {
			// material x (ambient + highlight): keep the ambient part, drop the highlight
			if (c1.matSrc == GX_SRC_REG && c1.ambSrc == GX_SRC_REG) {
				C.col1Kind = 1;
				for (int k = 0; k < 3; ++k) C.col1[k] = (int16_t)(c1.mat[k] * (c1.amb[k] < 0.f ? 0.f : (c1.amb[k] > 1.f ? 1.f : c1.amb[k])) * 255.f + 0.5f);
			} else C.col1Kind = 2;
		}
		if (!c1.aEn && c1.aMatSrc == GX_SRC_REG) C.a1Kind = 1;
		if (gNumChans >= 0 && gNumChans < 2) { C.col1Kind = 2; C.a1Kind = 2; for (int k = 0; k < 4; ++k) C.col1[k] = 0; }
	}
	for (int i = 0; i < 4; ++i) for (int k = 0; k < 4; ++k) C.swap[i][k] = (uint8_t)gSwapTbl[i][k];

	// identify this material set-up for the profile table
	{
		uint32_t h = 2166136261u;
		auto mix = [&](uint32_t v) { h = (h ^ v) * 16777619u; };
		mix((uint32_t)C.nstg | ((uint32_t)C.fastMode << 8) | ((uint32_t)C.blendKind << 12) | ((uint32_t)C.nsamp << 16));
		mix((uint32_t)C.bsrc | ((uint32_t)C.bdst << 4) | ((uint32_t)C.zEn << 8) | ((uint32_t)C.zFunc << 9) | ((uint32_t)C.zUpd << 12) |
		    ((uint32_t)C.alphaTest << 13) | ((uint32_t)C.cull << 14));
		for (int st = 0; st < C.nstg; ++st) {
			const TevStageC& t = C.stg[st];
			mix(t.cc[0] | (t.cc[1] << 4) | (t.cc[2] << 8) | (t.cc[3] << 12) | (t.ca[0] << 16) | (t.ca[1] << 19) | (t.ca[2] << 22) | (t.ca[3] << 25));
			mix(t.cop | (t.cbias << 4) | (t.cscale << 6) | (t.cclamp << 8) | (t.cout << 9) | (t.aop << 11) | (t.abias << 15) | (t.ascale << 17) |
			    (t.aclamp << 19) | (t.aout << 20) | ((uint32_t)(t.ras + 1) << 22) | ((uint32_t)(t.samp + 1) << 25));
		}
		C.sig = h;
	}
	++gRcSerial;
	gP.ctx += prof_now() - profT0;
	gP.ctxBuilds++;
	}

static inline void ensure_ctx()
{
	if (gDirty) build_ctx();
}

// ---------------------------------------------------------------------------
// Vertex shading
// ---------------------------------------------------------------------------
struct RawVtx {
	float pos[3];
	float nrm[3];
	uint8_t c0[4], c1[4];
	float tc[4][2];
	unsigned mtx;
};

static inline float clampf01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }

static void lights_diffuse(const Chan& ch, bool alpha, const float* P, const float* N, float* out /*rgb or a*/)
{
	const unsigned mask = alpha ? ch.aMask : ch.mask;
	const int diff = alpha ? ch.aDiff : ch.diff;
	const int attn = alpha ? ch.aAttn : ch.attn;
	for (int i = 0; i < 8; ++i) {
		if (!(mask & (1u << i)) || !gLights[i].active) continue;
		const Light& L = gLights[i];
		float lx = L.pos[0] - P[0], ly = L.pos[1] - P[1], lz = L.pos[2] - P[2];
		const float dist = sqrtf(lx * lx + ly * ly + lz * lz);
		const float inv = 1.0f / (dist > 0.001f ? dist : 0.001f);
		lx *= inv; ly *= inv; lz *= inv;
		float d = 1.0f;
		if (diff != GX_DF_NONE) {
			d = N[0] * lx + N[1] * ly + N[2] * lz;
			if (diff == GX_DF_CLAMP && d < 0.f) d = 0.f;
		}
		float at = 1.0f;
		if (attn != GX_AF_NONE) {
			float aat = L.a[0];
			const float dl = sqrtf(L.dir[0] * L.dir[0] + L.dir[1] * L.dir[1] + L.dir[2] * L.dir[2]);
			if ((L.a[1] != 0.f || L.a[2] != 0.f) && dl > 1e-6f) {
				float cosA = -(lx * L.dir[0] + ly * L.dir[1] + lz * L.dir[2]) / dl;
				if (cosA < 0.f) cosA = 0.f;
				aat += L.a[1] * cosA + L.a[2] * cosA * cosA;
			}
			const float dat = L.k[0] + L.k[1] * dist + L.k[2] * dist * dist;
			at = dat > 1e-5f ? (aat > 0.f ? aat : 0.f) / dat : 0.f;
		}
		const float f = d * at;
		if (alpha) out[0] += f * L.col[3];
		else { out[0] += f * L.col[0]; out[1] += f * L.col[1]; out[2] += f * L.col[2]; }
	}
}

static void shade_vertex(const RawVtx& rv, Vtx& o, bool withClip = true)
{
	const unsigned id = rv.mtx < 64 ? rv.mtx : 0;
	const float* m = gPos[id];
	const float x = rv.pos[0], y = rv.pos[1], z = rv.pos[2];
	float P[3];
	P[0] = m[0] * x + m[1] * y + m[2] * z + m[3];
	P[1] = m[4] * x + m[5] * y + m[6] * z + m[7];
	P[2] = m[8] * x + m[9] * y + m[10] * z + m[11];
	if (withClip) {
		const float* g = gProj;
		o.c[0] = g[0] * P[0] + g[1] * P[1] + g[2] * P[2] + g[3];
		o.c[1] = g[4] * P[0] + g[5] * P[1] + g[6] * P[2] + g[7];
		o.c[2] = g[8] * P[0] + g[9] * P[1] + g[10] * P[2] + g[11];
		o.c[3] = g[12] * P[0] + g[13] * P[1] + g[14] * P[2] + g[15];
	}

	const bool needN = gSC.lit0 || gSC.lit1 || (gSC.usedCoords != 0);
	float N[3] = { 0, 0, 1 };
	if (needN) {
		const float* n = gNrm[id];
		N[0] = n[0] * rv.nrm[0] + n[1] * rv.nrm[1] + n[2] * rv.nrm[2];
		N[1] = n[3] * rv.nrm[0] + n[4] * rv.nrm[1] + n[5] * rv.nrm[2];
		N[2] = n[6] * rv.nrm[0] + n[7] * rv.nrm[1] + n[8] * rv.nrm[2];
	}
	float Nn[3] = { N[0], N[1], N[2] };
	if (gSC.lit0 || gSC.lit1) {
		const float l = sqrtf(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]);
		if (l > 1e-6f) { Nn[0] /= l; Nn[1] /= l; Nn[2] /= l; } else { Nn[0] = 0; Nn[1] = 0; Nn[2] = 1; }
	}

	// colour channels
	for (int c = 0; c < (gSC.needCol1 ? 2 : 1); ++c) {
		const Chan& ch = gCh[c];
		const uint8_t* vc = c == 0 ? rv.c0 : rv.c1;
		float rgba[4];
		// material
		float mat[3], ma;
		if (ch.matSrc == GX_SRC_VTX) { mat[0] = vc[0]; mat[1] = vc[1]; mat[2] = vc[2]; }
		else { mat[0] = ch.mat[0] * 255.f; mat[1] = ch.mat[1] * 255.f; mat[2] = ch.mat[2] * 255.f; }
		if (ch.aMatSrc == GX_SRC_VTX) ma = vc[3]; else ma = ch.mat[3] * 255.f;
		if (!ch.en) { rgba[0] = mat[0]; rgba[1] = mat[1]; rgba[2] = mat[2]; }
		else {
			float lit[3];
			if (ch.ambSrc == GX_SRC_VTX) { lit[0] = vc[0] / 255.f; lit[1] = vc[1] / 255.f; lit[2] = vc[2] / 255.f; }
			else { lit[0] = ch.amb[0]; lit[1] = ch.amb[1]; lit[2] = ch.amb[2]; }
			if (c == 1 && ch.attn == GX_AF_SPEC) {
				// specular: quadratic ratio in N.H (light 7 carries the half vector)
				for (int i = 0; i < 8; ++i) {
					if (!(ch.mask & (1u << i)) || !gLights[i].active) continue;
					const Light& L = gLights[i];
					const float hl = sqrtf(L.dir[0] * L.dir[0] + L.dir[1] * L.dir[1] + L.dir[2] * L.dir[2]);
					float ct = hl > 1e-6f ? (Nn[0] * L.dir[0] + Nn[1] * L.dir[1] + Nn[2] * L.dir[2]) / hl : 0.f;
					if (ct < 0.f) ct = 0.f;
					const float num = L.a[0] + L.a[1] * ct + L.a[2] * ct * ct;
					const float den = L.k[0] + L.k[1] * ct + L.k[2] * ct * ct;
					float at = den > 1e-5f ? (num > 0.f ? num : 0.f) / den : 0.f;
					if (at > 1.f) at = 1.f;
					lit[0] += at * L.col[0]; lit[1] += at * L.col[1]; lit[2] += at * L.col[2];
					break;
				}
			} else {
				lights_diffuse(ch, false, P, Nn, lit);
			}
			rgba[0] = mat[0] * clampf01(lit[0]);
			rgba[1] = mat[1] * clampf01(lit[1]);
			rgba[2] = mat[2] * clampf01(lit[2]);
		}
		if (!ch.aEn) rgba[3] = ma;
		else {
			float la = ch.aAmbSrc == GX_SRC_VTX ? vc[3] / 255.f : ch.amb[3];
			lights_diffuse(ch, true, P, Nn, &la);
			rgba[3] = ma * clampf01(la);
		}
		float* dst = &o.a[c * 4];
		dst[0] = rgba[0]; dst[1] = rgba[1]; dst[2] = rgba[2]; dst[3] = rgba[3];
	}
	if (!gSC.needCol1) { o.a[4] = o.a[5] = o.a[6] = o.a[7] = 0.f; }

	// texture coordinates
	for (int c = 0; c < 4; ++c) {
		float* d = &o.a[8 + c * 3];
		if (!(gSC.usedCoords & (1u << c))) { d[0] = d[1] = d[2] = 0.f; continue; }
		const TGen& tg = gTG[c];
		const int src = tg.active ? tg.src : (GX_TG_TEX0 + c);
		float in[3];
		if (src == GX_TG_POS) { in[0] = P[0]; in[1] = P[1]; in[2] = P[2]; }
		else if (src == GX_TG_NRM) { in[0] = N[0]; in[1] = N[1]; in[2] = N[2]; }
		else if (src >= GX_TG_TEX0 && src <= GX_TG_TEX7) {
			const int n = src - GX_TG_TEX0;
			in[0] = n < 4 ? rv.tc[n][0] : 0.f; in[1] = n < 4 ? rv.tc[n][1] : 0.f; in[2] = 1.f;
		} else if (src >= GX_TG_TEXCOORD0 && src <= GX_TG_TEXCOORD6) {
			const int n = src - GX_TG_TEXCOORD0;
			in[0] = n < 4 ? rv.tc[n][0] : 0.f; in[1] = n < 4 ? rv.tc[n][1] : 0.f; in[2] = 1.f;
		} else { in[0] = in[1] = in[2] = 0.f; }
		const int mi = tg.active ? tg.mtx : (int)GX_IDENTITY;
		if (mi == (int)GX_IDENTITY || mi >= 64 || mi < 0) {
			d[0] = in[0]; d[1] = in[1]; d[2] = 1.f;
		} else {
			const float* t = gTexM[mi];
			d[0] = t[0] * in[0] + t[1] * in[1] + t[2] * in[2] + t[3];
			d[1] = t[4] * in[0] + t[5] * in[1] + t[6] * in[2] + t[7];
			d[2] = gSC.tgProj[c] ? (t[8] * in[0] + t[9] * in[1] + t[10] * in[2] + t[11]) : 1.f;
		}
	}
}

// ---------------------------------------------------------------------------
// Primitive buffer / assembly
// ---------------------------------------------------------------------------
Vtx* gVb = 0;
uint8_t* gVf = 0;      // per-vertex flags of the display-list path: low 5 bits = clip outcode, 0x80 = needs shading
uint16_t* gTri = 0;    // accepted triangles (index triples) of the current primitive command
int gTriCap = 0;
int gVn = 0, gVcap = 0;

static bool vb_reserve(int n)
{
	if (n <= gVcap) return true;
	int cap = gVcap ? gVcap : 1024;
	while (cap < n) cap *= 2;
	if (cap > 65536 + 8) cap = 65536 + 8;
	if (cap < n) return false;
	Vtx* p = (Vtx*)realloc(gVb, sizeof(Vtx) * (size_t)cap);
	if (!p) return false;
	gVb = p;
	uint8_t* f = (uint8_t*)realloc(gVf, (size_t)cap);
	if (!f) return false;
	gVf = f; gVcap = cap;
	return true;
}

static bool tri_reserve(int n)
{
	if (n <= gTriCap) return true;
	int cap = gTriCap ? gTriCap : 3072;
	while (cap < n) cap *= 2;
	uint16_t* p = (uint16_t*)realloc(gTri, sizeof(uint16_t) * (size_t)cap);
	if (!p) return false;
	gTri = p; gTriCap = cap;
	return true;
}

static void draw_prim(int type, const Vtx* v, int n)
{
	switch (type) {
	case GX_QUADS:
		for (int i = 0; i + 3 < n; i += 4) {
			raster_tri(gRC, v[i], v[i + 1], v[i + 2]);
			raster_tri(gRC, v[i], v[i + 2], v[i + 3]);
		}
		break;
	case GX_TRIANGLES:
		for (int i = 0; i + 2 < n; i += 3) raster_tri(gRC, v[i], v[i + 1], v[i + 2]);
		break;
	case GX_TRIANGLESTRIP:
		for (int i = 0; i + 2 < n; ++i) {
			if (i & 1) raster_tri(gRC, v[i + 1], v[i], v[i + 2]);
			else raster_tri(gRC, v[i], v[i + 1], v[i + 2]);
		}
		break;
	case GX_TRIANGLEFAN:
		for (int i = 1; i + 1 < n; ++i) raster_tri(gRC, v[0], v[i], v[i + 1]);
		break;
	default:
		note_once("line/point primitive ignored", (unsigned)type);
		break;
	}
}

static ProfEnt* prof_find(const RasterCtx& C)
{
	for (int i = 0; i < gPEn; ++i) if (gPE[i].sig == C.sig) return &gPE[i];
	ProfEnt* e = &gPE[gPEn < 39 ? gPEn : 39];
	if (gPEn < 39) {
		++gPEn;
		memset(e, 0, sizeof(*e));
		e->sig = C.sig;
		e->nstg = (uint8_t)C.nstg; e->fast = (uint8_t)C.fastMode; e->blend = C.blendKind; e->bsrc = C.bsrc; e->bdst = C.bdst;
		e->z = (uint8_t)((C.zEn ? 1 : 0) | (C.zUpd ? 2 : 0) | (C.zFunc << 4)); e->aTest = C.alphaTest; e->nsamp = (uint8_t)C.nsamp; e->cull = C.cull;
		for (int i = 0; i < 4 && i < C.nstg; ++i) {
			const TevStageC& t = C.stg[i];
			for (int k = 0; k < 4; ++k) { e->cc[i][k] = t.cc[k]; e->ca[i][k] = t.ca[k]; }
			e->cop[i] = t.cop; e->aop[i] = t.aop;
			e->bias[i] = (uint8_t)(t.cbias | (t.abias << 2)); e->scale[i] = (uint8_t)(t.cscale | (t.ascale << 2));
			e->ras[i] = (uint8_t)(t.ras + 1); e->out[i] = (uint8_t)(t.cout | (t.aout << 2)); e->samp[i] = t.samp;
		}
	}
	return e;
}

static void draw_prim_timed(int type, const Vtx* v, int n)
{
	const uint64_t t0 = prof_now();
	const unsigned px0 = gRStats.pixels, tr0 = gRStats.trisDrawn;
	draw_prim(type, v, n);
	const uint64_t dt = prof_now() - t0;
	gP.prim += dt;
	ProfEnt* e = prof_find(gRC);
	e->ticks += dt; e->px += gRStats.pixels - px0; e->tris += gRStats.trisDrawn - tr0; e->calls++;
}

// ---------------------------------------------------------------------------
// Vertex data decoding
// ---------------------------------------------------------------------------
static inline bool ptr_ok(const void* p)
{
#ifdef __3DS__
	const uintptr_t a = (uintptr_t)p;
	return a >= 0x00100000u && a < 0x1F000000u;
#else
	return p != 0;
#endif
}

static inline unsigned comp_size(int type)
{
	if (type == GX_F32) return 4;
	if (type == GX_S16 || type == GX_U16) return 2;
	return 1;
}

static inline unsigned color_size(int type)
{
	if (type == GX_RGB565 || type == GX_RGBA4) return 2;
	if (type == GX_RGB8 || type == GX_RGBA6) return 3;
	return 4;
}

static unsigned attr_size(int attr, const VFmt& f)
{
	if (attr >= GX_VA_PNMTXIDX && attr <= GX_VA_TEX7MTXIDX) return 1;
	if (attr == GX_VA_POS) return (f.cnt == GX_POS_XYZ ? 3 : 2) * comp_size(f.type);
	if (attr == GX_VA_NRM || attr == GX_VA_NBT) return (f.cnt == GX_NRM_NBT ? 9u : 3u) * comp_size(f.type);
	if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) return color_size(f.type);
	if (attr >= GX_VA_TEX0 && attr <= GX_VA_TEX7) return (f.cnt == GX_TEX_ST ? 2u : 1u) * comp_size(f.type);
	return 0;
}

static inline float rd_f(const uint8_t* p, int type, int frac)
{
	switch (type) {
	case GX_F32: { float f; memcpy(&f, p, 4); return f; }
	case GX_S16: { int16_t v; memcpy(&v, p, 2); return (float)v / (float)(1 << frac); }
	case GX_U16: { uint16_t v; memcpy(&v, p, 2); return (float)v / (float)(1 << frac); }
	case GX_S8: return (float)(int8_t)*p / (float)(1 << frac);
	case GX_U8: return (float)*p / (float)(1 << frac);
	}
	return 0.f;
}

static inline void rd_color(const uint8_t* p, int type, uint8_t* c)
{
	if (type == GX_RGBA8 || type == GX_RGBX8) { c[0] = p[0]; c[1] = p[1]; c[2] = p[2]; c[3] = p[3]; }
	else if (type == GX_RGB8 || type == GX_RGBA6) { c[0] = p[0]; c[1] = p[1]; c[2] = p[2]; c[3] = 255; }
	else if (type == GX_RGB565) {
		uint16_t v; memcpy(&v, p, 2);
		c[0] = (uint8_t)e5((v >> 11) & 31); c[1] = (uint8_t)e6((v >> 5) & 63); c[2] = (uint8_t)e5(v & 31); c[3] = 255;
	} else if (type == GX_RGBA4) {
		uint16_t v; memcpy(&v, p, 2);
		c[0] = (uint8_t)(((v >> 12) & 15) * 17); c[1] = (uint8_t)(((v >> 8) & 15) * 17);
		c[2] = (uint8_t)(((v >> 4) & 15) * 17); c[3] = (uint8_t)((v & 15) * 17);
	} else { c[0] = c[1] = c[2] = c[3] = 255; }
}

static inline void raw_defaults(RawVtx& v)
{
	v.pos[0] = v.pos[1] = v.pos[2] = 0.f;
	v.nrm[0] = 0.f; v.nrm[1] = 0.f; v.nrm[2] = 1.f;
	v.c0[0] = v.c0[1] = v.c0[2] = v.c0[3] = 255;
	v.c1[0] = v.c1[1] = v.c1[2] = v.c1[3] = 255;
	for (int i = 0; i < 4; ++i) { v.tc[i][0] = 0.f; v.tc[i][1] = 0.f; }
	v.mtx = gRt ? gFeCurMtx : gCurMtx;
}

// ---------------------------------------------------------------------------
// BP / XF register writes found inside display lists
// ---------------------------------------------------------------------------
static inline float bits_to_float(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static inline int sext11(uint32_t v) { v &= 0x7FF; if (v & 0x400) v -= 0x800; return (int)v; }

static void handle_bp_reg(uint32_t hex)
{
	const uint32_t reg = (hex >> 24) & 0xFF;
	if (reg == 0x41) {
		const bool blend = (hex & 1) != 0, logic = ((hex >> 1) & 1) != 0, sub = ((hex >> 11) & 1) != 0;
		const GXBlendMode mode = sub ? GX_BM_SUBTRACT : logic ? GX_BM_LOGIC : blend ? GX_BM_BLEND : GX_BM_NONE;
		impl_set_blend_mode(mode, (GXBlendFactor)((hex >> 8) & 7), (GXBlendFactor)((hex >> 5) & 7), (GXLogicOp)((hex >> 12) & 15));
		impl_set_color_update((GXBool)((hex >> 3) & 1));
		impl_set_alpha_update((GXBool)((hex >> 4) & 1));
	} else if (reg >= 0xE0 && reg <= 0xE7) {
		static uint32_t pendingRa[4];
		const uint32_t pair = (reg - 0xE0) >> 1;
		if (((reg - 0xE0) & 1) == 0) pendingRa[pair] = hex & 0xFFFFFF;
		else {
			const uint32_t ra = pendingRa[pair], bg = hex & 0xFFFFFF;
			if ((ra & 0x800000) || (bg & 0x800000)) {
				gKonst[pair][0] = (int)(ra & 0xFF); gKonst[pair][1] = (int)((bg >> 12) & 0xFF);
				gKonst[pair][2] = (int)(bg & 0xFF); gKonst[pair][3] = (int)((ra >> 12) & 0xFF);
			} else {
				gTevReg[pair][0] = sext11(ra & 0x7FF); gTevReg[pair][1] = sext11((bg >> 12) & 0x7FF);
				gTevReg[pair][2] = sext11(bg & 0x7FF); gTevReg[pair][3] = sext11((ra >> 12) & 0x7FF);
			}
			gDirty = true;
		}
	} else if (reg >= 0x80 && reg <= 0x87) {
		const uint32_t s0 = (reg - 0x80) * 2, s1 = s0 + 1;
		if (s0 < MAXSTG) {
			gTev[s0].texMap = (int)(hex & 7); gTev[s0].texCoord = (int)((hex >> 3) & 7);
			gTev[s0].texEn = ((hex >> 6) & 1) != 0;
			const uint32_t ras = (hex >> 7) & 7; gTev[s0].ras = ras == 7 ? -1 : ras == 1 ? 1 : 0;
		}
		if (s1 < MAXSTG) {
			gTev[s1].texMap = (int)((hex >> 12) & 7); gTev[s1].texCoord = (int)((hex >> 15) & 7);
			gTev[s1].texEn = ((hex >> 18) & 1) != 0;
			const uint32_t ras = (hex >> 19) & 7; gTev[s1].ras = ras == 7 ? -1 : ras == 1 ? 1 : 0;
		}
		gDirty = true;
	} else if (reg >= 0xC0 && reg <= 0xDF) {
		const uint32_t idx = reg - 0xC0, stage = idx >> 1;
		if (stage < MAXSTG) {
			TevS& st = gTev[stage];
			const uint32_t biasBits = (hex >> 16) & 3, opBit = (hex >> 18) & 1, scaleBits = (hex >> 20) & 3;
			if ((idx & 1) == 0) {
				st.cc[0] = (int)((hex >> 12) & 15); st.cc[1] = (int)((hex >> 8) & 15);
				st.cc[2] = (int)((hex >> 4) & 15); st.cc[3] = (int)(hex & 15);
				st.cop = biasBits == 3 ? (int)(8 + scaleBits * 2 + opBit) : (opBit ? GX_TEV_SUB : GX_TEV_ADD);
				st.cbias = biasBits == 3 ? 0 : (int)biasBits;
				st.cclamp = (int)((hex >> 19) & 1);
				st.cscale = biasBits == 3 ? 0 : (int)scaleBits;
				st.cout = (int)((hex >> 22) & 3);
			} else {
				st.rasSwap = (int)(hex & 3); st.texSwap = (int)((hex >> 2) & 3);
				st.ca[0] = (int)((hex >> 13) & 7); st.ca[1] = (int)((hex >> 10) & 7);
				st.ca[2] = (int)((hex >> 7) & 7); st.ca[3] = (int)((hex >> 4) & 7);
				st.aop = biasBits == 3 ? (int)(8 + scaleBits * 2 + opBit) : (opBit ? GX_TEV_SUB : GX_TEV_ADD);
				st.abias = biasBits == 3 ? 0 : (int)biasBits;
				st.aclamp = (int)((hex >> 19) & 1);
				st.ascale = biasBits == 3 ? 0 : (int)scaleBits;
				st.aout = (int)((hex >> 22) & 3);
			}
			gDirty = true;
		}
	} else if (reg >= 0xF6 && reg <= 0xFD) {
		const uint32_t index = reg - 0xF6, even = index * 2;
		if (even < MAXSTG) { gTev[even].kcsel = (int)((hex >> 4) & 31); gTev[even].kasel = (int)((hex >> 9) & 31); }
		if (even + 1 < MAXSTG) { gTev[even + 1].kcsel = (int)((hex >> 14) & 31); gTev[even + 1].kasel = (int)((hex >> 19) & 31); }
		int* tbl = gSwapTbl[index >> 1];
		if ((index & 1) == 0) { tbl[0] = (int)(hex & 3); tbl[1] = (int)((hex >> 2) & 3); }
		else { tbl[2] = (int)(hex & 3); tbl[3] = (int)((hex >> 2) & 3); }
		gDirty = true;
	} else if (reg == 0xF3) {
		impl_set_alpha_compare((GXCompare)((hex >> 16) & 7), (u8)(hex & 0xFF), (GXAlphaOp)((hex >> 22) & 3),
		                         (GXCompare)((hex >> 19) & 7), (u8)((hex >> 8) & 0xFF));
	} else if (reg == 0xFE) {
		gNumTev = (int)((hex >> 10) & 15) + 1;
		gDirty = true;
	}
}

static void decode_xf_channel(Chan& ch, uint32_t control, bool alpha)
{
	const int matSrc = (control & 1) ? GX_SRC_VTX : GX_SRC_REG;
	const bool en = (control & 2) != 0;
	const int ambSrc = (control & (1u << 6)) ? GX_SRC_VTX : GX_SRC_REG;
	const unsigned mask = ((control >> 2) & 0xFu) | ((control >> 7) & 0xF0u);
	const int diff = (int)((control >> 7) & 3);
	const bool b9 = (control & (1u << 9)) != 0, b10 = (control & (1u << 10)) != 0;
	const int attn = !b10 ? GX_AF_NONE : (b9 ? GX_AF_SPOT : GX_AF_SPEC);
	if (alpha) { ch.aMatSrc = matSrc; ch.aEn = en; ch.aAmbSrc = ambSrc; ch.aMask = mask; ch.aDiff = diff; ch.aAttn = attn; }
	else { ch.matSrc = matSrc; ch.en = en; ch.ambSrc = ambSrc; ch.mask = mask; ch.diff = diff; ch.attn = attn; }
}

static void handle_xf_regs(uint32_t addrBase, uint32_t numWords, const uint32_t* words)
{
	if (addrBase < 0x0180 && numWords == 12 && (addrBase % 12) == 0) {
		const uint32_t id = addrBase / 4;
		if (id < 64) { for (int i = 0; i < 12; ++i) gPos[id][i] = bits_to_float(words[i]); gClipOk[id] = false; }
		return;
	}
	if (addrBase >= 0x0400 && addrBase < 0x0400 + 24 * 9 && numWords == 9 && ((addrBase - 0x0400) % 9) == 0) {
		const uint32_t id = ((addrBase - 0x0400) / 9) * 3;
		if (id < 64) for (int i = 0; i < 9; ++i) gNrm[id][i] = bits_to_float(words[i]);
		return;
	}
	gDirty = true;
	for (uint32_t w = 0; w < numWords; ++w) {
		const uint32_t addr = addrBase + w, hex = words[w];
		switch (addr) {
		case GX_XF_REG_AMBIENT0: case GX_XF_REG_AMBIENT1: {
			Chan& ch = gCh[addr - GX_XF_REG_AMBIENT0];
			ch.amb[0] = ((hex >> 24) & 255) / 255.f; ch.amb[1] = ((hex >> 16) & 255) / 255.f;
			ch.amb[2] = ((hex >> 8) & 255) / 255.f; ch.amb[3] = (hex & 255) / 255.f;
			break;
		}
		case GX_XF_REG_MATERIAL0: case GX_XF_REG_MATERIAL1: {
			Chan& ch = gCh[addr - GX_XF_REG_MATERIAL0];
			ch.mat[0] = ((hex >> 24) & 255) / 255.f; ch.mat[1] = ((hex >> 16) & 255) / 255.f;
			ch.mat[2] = ((hex >> 8) & 255) / 255.f; ch.mat[3] = (hex & 255) / 255.f;
			if (addr == GX_XF_REG_MATERIAL1) gDirty = true;
			break;
		}
		case GX_XF_REG_COLOR0CNTRL: case GX_XF_REG_COLOR1CNTRL: decode_xf_channel(gCh[addr - GX_XF_REG_COLOR0CNTRL], hex, false); break;
		case GX_XF_REG_ALPHA0CNTRL: case GX_XF_REG_ALPHA1CNTRL: decode_xf_channel(gCh[addr - GX_XF_REG_ALPHA0CNTRL], hex, true); break;
		default: break;
		}
	}
}

static void handle_indexed_xf(uint8_t command, uint32_t header)
{
	const uint32_t index = header >> 16, size = ((header >> 12) & 15) + 1, addr = header & 0xFFF;
	const VArr& a = gVtxArr[GX_POS_MTX_ARRAY + ((command - 0x20) >> 3)];
	if (!a.base || a.stride == 0 || !ptr_ok(a.base)) return;
	const uint8_t* src = a.base + (size_t)index * a.stride;
	if (!ptr_ok(src)) return;
	uint32_t words[16] = {};
	memcpy(words, src, size * 4);
	handle_xf_regs(addr, size, words);
}

static inline bool be32(const uint8_t*& c, const uint8_t* e, uint32_t& v)
{
	if (e - c < 4) return false;
	v = ((uint32_t)c[0] << 24) | ((uint32_t)c[1] << 16) | ((uint32_t)c[2] << 8) | c[3];
	c += 4;
	return true;
}

// ---------------------------------------------------------------------------
// Display list interpreter
// ---------------------------------------------------------------------------
unsigned gDrawCalls = 0, gDLs = 0, gVerts = 0;

// One vertex record of a primitive command is described by a "plan": which attributes are
// present, where they sit in the record and how to read them. Built once per command.
struct VStep { int attr, desc, cnt, type, frac; unsigned off, size; };
struct VPlan {
	unsigned stride;
	int n;
	VStep st[24];
	int posStep;   // index into st[] of the position, -1 if none
	int mtxOff;    // byte offset of PNMTXIDX inside the record, -1 if none
};

static bool build_plan(int fmt, VPlan& pl)
{
	pl.stride = 0; pl.n = 0; pl.posStep = -1; pl.mtxOff = -1;
	for (int attr = GX_VA_PNMTXIDX; attr <= GX_VA_TEX7; ++attr) {
		int a = attr;
		int desc = gVtxDesc[a];
		if (desc == GX_NONE) {
			if (a == GX_VA_NRM && gVtxDesc[GX_VA_NBT] != GX_NONE) { a = GX_VA_NBT; desc = gVtxDesc[a]; }
			else continue;
		}
		if (pl.n >= 24) return false;
		VStep& t = pl.st[pl.n];
		t.attr = a; t.desc = desc; t.off = pl.stride;
		if (a <= GX_VA_TEX7MTXIDX) {
			if (desc != GX_DIRECT) return false;
			t.size = 1; t.cnt = t.type = t.frac = 0;
			if (a == GX_VA_PNMTXIDX) pl.mtxOff = (int)t.off;
		} else {
			const VFmt& f = gVtxFmt[fmt][a];
			t.cnt = f.cnt; t.type = f.type; t.frac = f.frac;
			if (desc == GX_DIRECT) {
				t.size = attr_size(a, f);
				if (!t.size) return false;
			} else {
				t.size = desc == GX_INDEX8 ? 1 : 2;
			}
			if (a == GX_VA_POS) pl.posStep = pl.n;
		}
		pl.stride += t.size;
		++pl.n;
	}
	return true;
}

static inline const uint8_t* plan_element(const VStep& t, const uint8_t* p)
{
	static const uint8_t zero[64] = {};
	if (t.desc == GX_DIRECT) return p + t.off;
	unsigned idx;
	if (t.desc == GX_INDEX8) idx = p[t.off];
	else idx = ((unsigned)p[t.off] << 8) | p[t.off + 1];
	const VArr& arr = gVtxArr[t.attr];
	if (!arr.base || !arr.stride) return 0;
	const uint8_t* el = arr.base + (size_t)idx * arr.stride;
	return ptr_ok(el) ? el : zero;
}

// everything about one vertex record
static void plan_decode_full(const VPlan& pl, const uint8_t* p, RawVtx& rv)
{
	raw_defaults(rv);
	for (int i = 0; i < pl.n; ++i) {
		const VStep& t = pl.st[i];
		const int a = t.attr;
		if (a <= GX_VA_TEX7MTXIDX) {
			if (a == GX_VA_PNMTXIDX) rv.mtx = p[t.off];
			continue;
		}
		const uint8_t* el = plan_element(t, p);
		if (!el) continue;
		if (a == GX_VA_POS) {
			const unsigned cs = comp_size(t.type);
			rv.pos[0] = rd_f(el, t.type, t.frac);
			rv.pos[1] = rd_f(el + cs, t.type, t.frac);
			rv.pos[2] = t.cnt == GX_POS_XYZ ? rd_f(el + 2 * cs, t.type, t.frac) : 0.f;
		} else if (a == GX_VA_CLR0) rd_color(el, t.type, rv.c0);
		else if (a == GX_VA_CLR1) rd_color(el, t.type, rv.c1);
		else if (a == GX_VA_NRM || a == GX_VA_NBT) {
			const unsigned cs = comp_size(t.type);
			rv.nrm[0] = rd_f(el, t.type, t.frac); rv.nrm[1] = rd_f(el + cs, t.type, t.frac); rv.nrm[2] = rd_f(el + 2 * cs, t.type, t.frac);
		} else if (a >= GX_VA_TEX0 && a <= GX_VA_TEX7) {
			const int tc = a - GX_VA_TEX0;
			if (tc < 4) {
				const unsigned cs = comp_size(t.type);
				rv.tc[tc][0] = rd_f(el, t.type, t.frac);
				rv.tc[tc][1] = t.cnt == GX_TEX_ST ? rd_f(el + cs, t.type, t.frac) : 0.f;
			}
		}
	}
}

static const float* clip_matrix(unsigned id)
{
	if (id >= 64) id = 0;
	if (!gClipOk[id]) {
		const float* m = gPos[id];
		const float* p = gProj;
		float* o = gClipM[id];
		for (int r = 0; r < 4; ++r) {
			const float p0 = p[r * 4], p1 = p[r * 4 + 1], p2 = p[r * 4 + 2];
			o[r * 4 + 0] = p0 * m[0] + p1 * m[4] + p2 * m[8];
			o[r * 4 + 1] = p0 * m[1] + p1 * m[5] + p2 * m[9];
			o[r * 4 + 2] = p0 * m[2] + p1 * m[6] + p2 * m[10];
			o[r * 4 + 3] = p0 * m[3] + p1 * m[7] + p2 * m[11] + p[r * 4 + 3];
		}
		gClipOk[id] = true;
	}
	return gClipM[id];
}

// Triangle visibility decided from clip-space coordinates alone: outside one clip plane,
// or facing the wrong way. Anything that touches the near plane is left to the rasterizer.
static inline bool tri_visible(int a, int b, int c, int cull)
{
	const unsigned oa = gVf[a] & 31u, ob = gVf[b] & 31u, oc = gVf[c] & 31u;
	if (oa & ob & oc) return false;
	if (cull == 0 || ((oa | ob | oc) & 16u)) return true;
	if (cull == 3) return false;
	const float* A = gVb[a].c; const float* B = gVb[b].c; const float* C = gVb[c].c;
	if (!(A[3] > 1e-7f && B[3] > 1e-7f && C[3] > 1e-7f)) return true;
	const float det = A[0] * (B[1] * C[3] - C[1] * B[3]) - A[1] * (B[0] * C[3] - C[0] * B[3]) + A[3] * (B[0] * C[1] - C[0] * B[1]);
	// front-facing in GX (clockwise on screen) <=> det < 0
	if (det < 0.f) return cull != 1;
	if (det > 0.f) return cull != 2;
	return true;
}

// Returns false if the data ran out (the display list is abandoned).
static bool run_prim_cmd(uint8_t opcode, uint8_t fmt, unsigned count, const uint8_t*& cur, const uint8_t* end)
{
	VPlan pl;
	if (!build_plan(fmt, pl)) { note_once("display list: unsupported vertex layout"); return false; }
	const size_t bytes = (size_t)count * pl.stride;
	if ((size_t)(end - cur) < bytes) { note_once("display list: vertex data ran out"); return false; }
	const uint8_t* base = cur;
	cur += bytes;
	gVerts += count;
	const bool visible = (opcode >= GX_QUADS && opcode <= GX_TRIANGLEFAN);
	if (!visible || count < 3) return true;
	if (!vb_reserve((int)count) || !tri_reserve((int)count * 3)) { note_once("vertex buffer allocation failed"); return false; }
	++gDrawCalls;
	const int n = (int)count;

	// pass 1: positions only -> clip space + outcodes
	{
		const VStep* ps = pl.posStep >= 0 ? &pl.st[pl.posStep] : 0;
		const unsigned curMtx = gCurMtx;
		for (int i = 0; i < n; ++i) {
			const uint8_t* p = base + (size_t)i * pl.stride;
			float x = 0.f, y = 0.f, z = 0.f;
			if (ps) {
				const uint8_t* el = plan_element(*ps, p);
				if (el) {
					const unsigned cs = comp_size(ps->type);
					x = rd_f(el, ps->type, ps->frac);
					y = rd_f(el + cs, ps->type, ps->frac);
					z = ps->cnt == GX_POS_XYZ ? rd_f(el + 2 * cs, ps->type, ps->frac) : 0.f;
				}
			}
			const unsigned mid = pl.mtxOff >= 0 ? p[pl.mtxOff] : curMtx;
			const float* cm = clip_matrix(mid);
			float* c = gVb[i].c;
			const float c0 = cm[0] * x + cm[1] * y + cm[2] * z + cm[3];
			const float c1 = cm[4] * x + cm[5] * y + cm[6] * z + cm[7];
			const float c2 = cm[8] * x + cm[9] * y + cm[10] * z + cm[11];
			const float c3 = cm[12] * x + cm[13] * y + cm[14] * z + cm[15];
			c[0] = c0; c[1] = c1; c[2] = c2; c[3] = c3;
			gVf[i] = (uint8_t)((c0 < -c3 ? 1u : 0u) | (c0 > c3 ? 2u : 0u) | (c1 < -c3 ? 4u : 0u) | (c1 > c3 ? 8u : 0u) | (c2 < -c3 ? 16u : 0u));
		}
	}

	// pass 2: which triangles can be seen? (index triples into the vertex array)
	const int cull = (int)gRC.cull;
	int nt = 0;
	uint16_t* T = gTri;
	#define PIKI_TRI(a, b, c) do { if (tri_visible((a), (b), (c), cull)) { T[nt * 3] = (uint16_t)(a); T[nt * 3 + 1] = (uint16_t)(b); T[nt * 3 + 2] = (uint16_t)(c); ++nt; } } while (0)
	switch (opcode) {
	case GX_QUADS:
		for (int i = 0; i + 3 < n; i += 4) { PIKI_TRI(i, i + 1, i + 2); PIKI_TRI(i, i + 2, i + 3); }
		break;
	case GX_TRIANGLES:
		for (int i = 0; i + 2 < n; i += 3) PIKI_TRI(i, i + 1, i + 2);
		break;
	case GX_TRIANGLESTRIP:
		for (int i = 0; i + 2 < n; ++i) { if (i & 1) PIKI_TRI(i + 1, i, i + 2); else PIKI_TRI(i, i + 1, i + 2); }
		break;
	case GX_TRIANGLEFAN:
		for (int i = 1; i + 1 < n; ++i) PIKI_TRI(0, i, i + 1);
		break;
	default: break;
	}
	#undef PIKI_TRI
	{
		const int total = opcode == GX_QUADS ? (n / 4) * 2 : opcode == GX_TRIANGLES ? n / 3 : n - 2;
		if (total > nt) gRStats.tris += (unsigned)(total - nt); // rejected here; raster_tri counts the rest
	}
	if (nt == 0) return true;

	// pass 3: full attribute decode + lighting only for the vertices those triangles use
	for (int i = 0; i < nt * 3; ++i) gVf[T[i]] |= 0x80;
	for (int i = 0; i < n; ++i) {
		if (!(gVf[i] & 0x80)) continue;
		RawVtx rv;
		plan_decode_full(pl, base + (size_t)i * pl.stride, rv);
		shade_vertex(rv, gVb[i], false);
	}

	// pass 4: rasterize
	const unsigned px0 = gRStats.pixels, tr0 = gRStats.trisDrawn;
	for (int i = 0; i < nt; ++i) raster_tri(gRC, gVb[T[i * 3]], gVb[T[i * 3 + 1]], gVb[T[i * 3 + 2]]);
	ProfEnt* e = prof_find(gRC);
	e->px += gRStats.pixels - px0; e->tris += gRStats.trisDrawn - tr0; e->calls++;
	return true;
}

#include "ctr_gfx_gpu.inc"
#include "ctr_rt.inc"

static void run_display_list(const void* list, unsigned nbytes)
{
if (gGpuOn) { gpu_call_display_list(list, nbytes); return; }
if (!list || !nbytes || !ptr_ok(list)) return;
	++gDLs;
	const uint8_t* cur = (const uint8_t*)list;
	const uint8_t* end = cur + nbytes;
	while (cur < end) {
		const uint8_t cmd = *cur++;
		if (cmd == 0 || cmd == GX_CMD_NOP) continue;
		if (cmd == GX_CMD_LOAD_BP_REG) { uint32_t h; if (!be32(cur, end, h)) break; handle_bp_reg(h); continue; }
		if (cmd == GX_CMD_LOAD_XF_REG) {
			PcGxXfLoad xf;
			if (!pc_gx_decode_xf_load(cur, end, xf)) break;
			handle_xf_regs(xf.addrBase, xf.numWords, xf.words);
			continue;
		}
		if (cmd == GX_CMD_CALL_DL) { uint32_t a, s; if (!be32(cur, end, a) || !be32(cur, end, s)) break; note_once("nested display list skipped"); continue; }
		if (cmd == GX_CMD_INVL_VC) continue;
		if (cmd == GX_CMD_LOAD_CP_REG) { if (end - cur < 5) break; cur += 5; continue; }
		if (cmd >= 0x20 && cmd <= 0x3F) { uint32_t h; if (!be32(cur, end, h)) break; handle_indexed_xf((uint8_t)(cmd & 0xF8), h); continue; }

		const uint8_t opcode = cmd & GX_OPCODE_MASK, fmt = cmd & GX_VAT_MASK;
		if (opcode < GX_CMD_DRAW_QUADS || opcode > GX_CMD_DRAW_POINTS) { note_once("display list: unknown command", cmd); break; }
		if (end - cur < 2) break;
		const unsigned count = ((unsigned)cur[0] << 8) | cur[1];
		cur += 2;
		ensure_ctx();
		if (!run_prim_cmd(opcode, fmt, count, cur, end)) break;
	}
}

// immediate mode
bool gInPrim = false;
int gPrimType = 0;
RawVtx gCur;
bool gHaveCur = false;

static void imm_flush_vertex()
{
	if (!gHaveCur) return;
	gHaveCur = false;
	if (gGpuOn) {
		if (gVn >= 65536 || !imm_reserve(gVn + 1)) return;
		gImmRaw[gVn++] = gCur;
		++gVerts;
		return;
	}
	if (gVn >= 65536 || !vb_reserve(gVn + 1)) return;
	shade_vertex(gCur, gVb[gVn++]);
	++gVerts;
}

} // namespace

// The back end's calls from the front end that have to wait for the worker (render thread only, see ctr_gpu.h)
void ctr_rt_emit_bottom_begin(uint32_t clearRgba) { rtw(RC_BOTBEGIN, { clearRgba }); }
void ctr_rt_emit_bottom_end(void) { rtw(RC_BOTEND, {}); }
void ctr_rt_emit_bottom_draw(const GpuState& s, const GpuPalette& pal, const GpuGeom& g)
{
	const int n = pal.n < 1 ? 1 : (pal.n > GPU_PAL_MAX ? GPU_PAL_MAX : pal.n);
	const unsigned ws = (unsigned)((sizeof(GpuState) + 3) / 4);
	uint32_t* p = rt_rec(RC_BOTDRAW, ws + 1 + (unsigned)n * 12 + 2 * PTRW + 2);
	if (!p) return;
	p[ws - 1] = 0;
	memcpy(p, &s, sizeof(s));
	uint32_t* q = p + ws;
	q[0] = (uint32_t)n;
	memcpy(q + 1, pal.m, sizeof(pal.m[0]) * (size_t)n);
	q += 1 + n * 12;
	put_ptr(q, g.v); put_ptr(q + PTRW, g.idx);
	q[2 * PTRW] = (uint32_t)g.nv; q[2 * PTRW + 1] = (uint32_t)g.ni;
}
void ctr_rt_emit_tex_free(GpuTexture* t)
{
	uint32_t* p = rt_rec(RC_TEXFREE, PTRW);
	if (p) put_ptr(p, t);
	// (lost for lack of memory: the texture is leaked, never freed while the worker may still use it)
}
void ctr_rt_emit_tex_update(GpuTexture* t, const GpuTexUpdate& u)
{
	uint32_t* p = rt_rec(RC_TEXUPD, PTRW + (unsigned)(sizeof(u) / 4));
	if (!p) return;
	put_ptr(p, t);
	memcpy(p + PTRW, &u, sizeof(u));
}

// sdmc:/pikmin/gfx.txt settings for other parts of the port (e.g. memreclaim=0 in sysNew.cpp)
extern "C" int ctr_cfg_int(const char* key, int def) { return cfg_int(key, def); }
// the game is closing (ctr_main.cpp, before gfxExit)
extern "C" void ctr_gfx_shutdown(void) { rt_stop(); }
// closing from the HOME menu (ctr_main.cpp ctr_quit_now): true if nothing is drawing any more
extern "C" int ctr_gfx_quit_fast(void) { return rt_quit_fast() ? 1 : 0; }
// the core the render thread runs on, -1 = none (the audio thread keeps off it, ctr_sdl.cpp)
extern "C" int ctr_gfx_rt_core(void)
{
#ifdef __3DS__
	return gRt ? gRtCore : -1;
#else
	return -1;
#endif
}

// ---------------------------------------------------------------------------
// State setter bodies (see the declarations at the top). Moved here unchanged from the pc_gfx_* functions below.
// ---------------------------------------------------------------------------
static Chan* chan_of(GXChannelID chan)
{
	if (chan == GX_COLOR0 || chan == GX_ALPHA0 || chan == GX_COLOR0A0) return &gCh[0];
	if (chan == GX_COLOR1 || chan == GX_ALPHA1 || chan == GX_COLOR1A1) return &gCh[1];
	return 0;
}

static void impl_set_projection(const f32 (*mtx)[4])
{
	if (!mtx) return;
	for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) gProj[r * 4 + c] = mtx[r][c];
	memset(gClipOk, 0, sizeof(gClipOk));
}

static void impl_set_viewport(f32 x, f32 y, f32 w, f32 h)
{
	gVpX = x; gVpY = y; gVpW = w; gVpH = h;
	gDirty = true;
}

static void impl_set_scissor(u32 x, u32 y, u32 w, u32 h)
{
	gScX = x; gScY = y; gScW = w; gScH = h;
	gDirty = true;
}

static void impl_load_pos_mtx(const f32 (*mtx)[4], u32 id)
{
	if (id >= 64 || !mtx) return;
	for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c) gPos[id][r * 4 + c] = mtx[r][c];
	gClipOk[id] = false;
}

static void impl_set_current_mtx(u32 id)
{ if (id < 64) gCurMtx = id; }

static void impl_load_nrm_mtx(const f32 (*mtx)[4], u32 id)
{
	if (id >= 64 || !mtx) return;
	for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) gNrm[id][r * 3 + c] = mtx[r][c];
}

static void impl_load_tex_mtx(const f32 (*mtx)[4], u32 id)
{
	if (id >= 64 || !mtx) return;
	for (int r = 0; r < 3; ++r) for (int c = 0; c < 4; ++c) gTexM[id][r * 4 + c] = mtx[r][c];
}

static void impl_set_tex_coord_gen(GXTexCoordID coord, GXTexGenType type, GXTexGenSrc src, u32 mtx)
{
	if ((int)coord < 0 || (int)coord >= 8) return;
	gTG[coord].active = true; gTG[coord].type = type; gTG[coord].src = src; gTG[coord].mtx = (int)mtx;
	gDirty = true;
}

static void impl_set_z_mode(GXBool en, GXCompare f, GXBool upd)
{
	gPipe.zCompare = en; gPipe.zFunc = f; gPipe.zUpdate = upd; gDirty = true;
}

static void impl_set_blend_mode(GXBlendMode t, GXBlendFactor s, GXBlendFactor d, GXLogicOp op)
{
	gPipe.blendType = t; gPipe.blendSrc = s; gPipe.blendDst = d; gPipe.blendOp = op; gDirty = true;
}

static void impl_set_cull_mode(GXCullMode m)
{ gPipe.cull = m; gDirty = true; }

static void impl_set_pipeline_state(const PcGfxPipelineState& s)
{ gPipe = s; gDirty = true; }

static void impl_set_color_update(GXBool u)
{ gColorUpd = u != 0; gDirty = true; }

static void impl_set_alpha_update(GXBool u)
{ gAlphaUpd = u != 0; gDirty = true; }

static void impl_set_alpha_compare(GXCompare c0, u8 r0, GXAlphaOp op, GXCompare c1, u8 r1)
{
	gAlphaC0 = c0; gAlphaR0 = r0; gAlphaOp = op; gAlphaC1 = c1; gAlphaR1 = r1; gDirty = true;
}

static void impl_set_fog(int enabled, float startZ, float endZ, float nearZ, float farZ, unsigned char r, unsigned char g, unsigned char b)
{
	gFogReq = enabled != 0 && endZ != startZ && farZ > nearZ;
	gFogStart = startZ; gFogEnd = endZ;
	gFogRGB = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
	static bool reported = false;
	if (gFogReq && !reported) {
		reported = true;
		printf("[gfx] fog: %.0f..%.0f (view %.0f..%.0f) colour %d,%d,%d\n", startZ, endZ, nearZ, farZ, r, g, b);
	}
}

static void impl_set_fog_allowed(int allowed)
{ gFogAllowed = allowed != 0; }

static void impl_set_chan_ctrl(GXChannelID chan, GXBool en, GXColorSrc amb, GXColorSrc mat, u32 mask, GXDiffuseFn diff, GXAttnFn attn)
{
	Chan* ch = 0;
	if (chan == GX_COLOR0 || chan == GX_ALPHA0 || chan == GX_COLOR0A0) ch = &gCh[0];
	else if (chan == GX_COLOR1 || chan == GX_ALPHA1 || chan == GX_COLOR1A1) ch = &gCh[1];
	if (!ch) return;
	if (chan == GX_COLOR0 || chan == GX_COLOR1 || chan == GX_COLOR0A0 || chan == GX_COLOR1A1) {
		ch->en = en != 0; ch->matSrc = mat; ch->ambSrc = amb; ch->mask = mask; ch->diff = diff; ch->attn = attn;
	}
	if (chan == GX_ALPHA0 || chan == GX_ALPHA1 || chan == GX_COLOR0A0 || chan == GX_COLOR1A1) {
		ch->aEn = en != 0; ch->aMatSrc = mat; ch->aAmbSrc = amb; ch->aMask = mask; ch->aDiff = diff; ch->aAttn = attn;
	}
	gDirty = true;
}

static void impl_set_chan_mat_color(GXChannelID chan, GXColor c)
{
	Chan* ch = chan_of(chan);
	if (!ch) return;
	ch->mat[0] = c.r / 255.f; ch->mat[1] = c.g / 255.f; ch->mat[2] = c.b / 255.f; ch->mat[3] = c.a / 255.f;
	if (ch == &gCh[1]) gDirty = true; // channel 1's colour can be a combiner constant (see build_ctx)
}

static void impl_set_chan_amb_color(GXChannelID chan, GXColor c)
{
	Chan* ch = chan_of(chan);
	if (!ch) return;
	ch->amb[0] = c.r / 255.f; ch->amb[1] = c.g / 255.f; ch->amb[2] = c.b / 255.f; ch->amb[3] = c.a / 255.f;
	if (ch == &gCh[1]) gDirty = true; // M69: channel 1's constant is material x ambient (build_ctx), like the material colour
}

static void impl_load_light(const void* o, u32 mask)
{
	if (!o) return;
	const u8* raw = (const u8*)o;
	for (int i = 0; i < 8; ++i) {
		if (!(mask & (1u << i))) continue;
		Light& L = gLights[i];
		const f32* p = (const f32*)(raw + 0x28); const f32* k = (const f32*)(raw + 0x1C);
		const f32* d = (const f32*)(raw + 0x34); const f32* a = (const f32*)(raw + 0x10);
		for (int j = 0; j < 3; ++j) { L.pos[j] = p[j]; L.k[j] = k[j]; L.dir[j] = d[j]; L.a[j] = a[j]; }
		for (int j = 0; j < 4; ++j) L.col[j] = raw[0x0C + j] / 255.f;
		L.active = true;
	}
	gDirty = true;
}

static void impl_set_tev_order(GXTevStageID stage, GXTexCoordID coord, GXTexMapID map, GXChannelID chan)
{
	if (stage < 0 || stage >= MAXSTG) return;
	TevS& t = gTev[stage];
	t.texMap = map;
	t.texCoord = ((int)coord >= 8 || (int)coord < 0) ? 0 : coord;
	t.texEn = (int)map >= GX_TEXMAP0 && (int)map < 8;
	if (chan == GX_COLOR_NULL || chan == GX_COLOR_ZERO) t.ras = -1;
	else if (chan == GX_COLOR1 || chan == GX_ALPHA1 || chan == GX_COLOR1A1) t.ras = 1;
	else t.ras = 0;
	gDirty = true;
}

static void impl_set_num_tev_stages(u8 n)
{ gNumTev = n; gDirty = true; }
static void impl_set_num_chans(u8 n)
{ if (gNumChans != (int)n) { gNumChans = n; gDirty = true; } }

static void impl_set_tev_color_in(GXTevStageID s, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d)
{
	if (s < 0 || s >= MAXSTG) return;
	gTev[s].cc[0] = a; gTev[s].cc[1] = b; gTev[s].cc[2] = c; gTev[s].cc[3] = d; gDirty = true;
}

static void impl_set_tev_alpha_in(GXTevStageID s, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d)
{
	if (s < 0 || s >= MAXSTG) return;
	gTev[s].ca[0] = a; gTev[s].ca[1] = b; gTev[s].ca[2] = c; gTev[s].ca[3] = d; gDirty = true;
}

static void impl_set_tev_color_op(GXTevStageID s, GXTevOp op, GXTevBias bias, GXTevScale sc, GXBool clamp, GXTevRegID out)
{
	if (s < 0 || s >= MAXSTG) return;
	TevS& t = gTev[s]; t.cop = op; t.cbias = bias; t.cscale = sc; t.cclamp = clamp != 0; t.cout = out; gDirty = true;
}

static void impl_set_tev_alpha_op(GXTevStageID s, GXTevOp op, GXTevBias bias, GXTevScale sc, GXBool clamp, GXTevRegID out)
{
	if (s < 0 || s >= MAXSTG) return;
	TevS& t = gTev[s]; t.aop = op; t.abias = bias; t.ascale = sc; t.aclamp = clamp != 0; t.aout = out; gDirty = true;
}

static void impl_set_tev_color(GXTevRegID r, GXColor c)
{
	if ((int)r < 0 || (int)r > 3) return;
	gTevReg[r][0] = c.r; gTevReg[r][1] = c.g; gTevReg[r][2] = c.b; gTevReg[r][3] = c.a; gDirty = true;
}

static void impl_set_tev_color_s10(GXTevRegID r, GXColorS10 c)
{
	if ((int)r < 0 || (int)r > 3) return;
	gTevReg[r][0] = c.r; gTevReg[r][1] = c.g; gTevReg[r][2] = c.b; gTevReg[r][3] = c.a; gDirty = true;
}

static void impl_set_tev_kcolor(GXTevKColorID id, GXColor c)
{
	if ((int)id < 0 || (int)id > 3) return;
	gKonst[id][0] = c.r; gKonst[id][1] = c.g; gKonst[id][2] = c.b; gKonst[id][3] = c.a; gDirty = true;
}

static void impl_set_tev_kcolor_sel(GXTevStageID s, GXTevKColorSel sel)
{ if (s >= 0 && s < MAXSTG) { gTev[s].kcsel = sel; gDirty = true; } }

static void impl_set_tev_kalpha_sel(GXTevStageID s, GXTevKAlphaSel sel)
{ if (s >= 0 && s < MAXSTG) { gTev[s].kasel = sel; gDirty = true; } }

static void impl_set_tev_swap_mode(GXTevStageID s, GXTevSwapSel ras, GXTevSwapSel tex)
{
	if (s < 0 || s >= MAXSTG) return;
	gTev[s].rasSwap = ras; gTev[s].texSwap = tex; gDirty = true;
}

static void impl_set_tev_swap_mode_table(GXTevSwapSel t, GXTevColorChan r, GXTevColorChan g, GXTevColorChan b, GXTevColorChan a)
{
	if ((int)t < 0 || (int)t > 3) return;
	gSwapTbl[t][0] = r; gSwapTbl[t][1] = g; gSwapTbl[t][2] = b; gSwapTbl[t][3] = a; gDirty = true;
}

static void impl_bottom_pass(int on)
{
	gCtrBottomPass = on;
	gDirty = true;
}

// ===========================================================================
// pc_gfx_* API
// ===========================================================================
extern "C" {

static void init_defaults()
{
	for (int i = 0; i < 64; ++i) {
		memset(gPos[i], 0, sizeof(gPos[i])); gPos[i][0] = gPos[i][5] = gPos[i][10] = 1.f;
		memset(gNrm[i], 0, sizeof(gNrm[i])); gNrm[i][0] = gNrm[i][4] = gNrm[i][8] = 1.f;
		memset(gTexM[i], 0, sizeof(gTexM[i])); gTexM[i][0] = gTexM[i][5] = gTexM[i][10] = 1.f;
	}
	memset(gProj, 0, sizeof(gProj)); gProj[0] = gProj[5] = gProj[10] = gProj[15] = 1.f;
	memset(gClipOk, 0, sizeof(gClipOk));
	for (int i = 0; i < GX_VA_MAX_ATTR; ++i) gVtxDesc[i] = GX_NONE;
	memset(gVtxFmt, 0, sizeof(gVtxFmt));
	memset(gVtxArr, 0, sizeof(gVtxArr));
	++gVtxSerial;
	memset(gCh, 0, sizeof(gCh));
	for (int c = 0; c < 2; ++c) {
		gCh[c].matSrc = gCh[c].aMatSrc = GX_SRC_VTX;
		gCh[c].ambSrc = gCh[c].aAmbSrc = GX_SRC_REG;
		gCh[c].diff = gCh[c].aDiff = GX_DF_NONE;
		gCh[c].attn = gCh[c].aAttn = GX_AF_NONE;
		for (int k = 0; k < 4; ++k) gCh[c].mat[k] = 1.f;
	}
	memset(gLights, 0, sizeof(gLights));
	memset(gTev, 0, sizeof(gTev));
	for (int s = 0; s < MAXSTG; ++s) {
		TevS& t = gTev[s];
		t.cc[0] = t.cc[1] = t.cc[2] = GX_CC_ZERO; t.cc[3] = GX_CC_RASC;
		t.ca[0] = t.ca[1] = t.ca[2] = GX_CA_ZERO; t.ca[3] = GX_CA_RASA;
		t.cclamp = t.aclamp = 1; t.ras = 0; t.texMap = 0; t.texCoord = 0; t.texEn = false;
		t.kcsel = GX_TEV_KCSEL_1; t.kasel = GX_TEV_KASEL_1;
	}
	gNumTev = 1;
	gNumChans = -1;
	memset(gTevReg, 0, sizeof(gTevReg)); memset(gKonst, 0, sizeof(gKonst));
	memset(gTG, 0, sizeof(gTG));
	memset(&gPipe, 0, sizeof(gPipe));
	gPipe.zCompare = GX_TRUE; gPipe.zFunc = GX_LEQUAL; gPipe.zUpdate = GX_TRUE;
	gPipe.blendType = GX_BM_NONE; gPipe.blendSrc = GX_BL_ONE; gPipe.blendDst = GX_BL_ZERO; gPipe.blendOp = GX_LO_COPY;
	gPipe.cull = GX_CULL_BACK;
	gAlphaC0 = gAlphaC1 = GX_ALWAYS; gAlphaOp = GX_AOP_AND;
	memset(gTexSel, 0, sizeof(gTexSel));
	gDirty = true;
}

void pc_gfx_init(void)
{
	if (gInited) return;
	gInited = true;
	init_defaults();
	#ifdef __3DS__
	gCullFlip = cfg_int("cullflip", 0);
	if (cfg_int("renderer", 1) != 0) {
		gGpuOn = ctr_gpu_init();
		if (!gGpuOn) { printf("[gfx] GPU renderer unavailable, using the CPU renderer\n"); fflush(stdout); }
	}
	if (gGpuOn) {
		gFullWidth = cfg_int("fullwidth", 1);
		printf("[gfx] GPU renderer ready (cullflip=%d, fullwidth=%d)\n", gCullFlip, gFullWidth);
		fflush(stdout);
		fprintf(stderr, "[gfx] GPU renderer ready\n");
		if (cfg_int("selftest", 0) != 0) ctr_gpu_selftest();
		if (cfg_int("renderthread", 1) == 1) rt_start(cfg_int("rtkick", 32));   /* M67: 32 (was 96): hand the GPU work earlier so it draws while the worker still builds */   // (on by default since M45; renderthread=0 = off; kicks every 96 draws since M48)
		return;
	}
	#endif
	if (!raster_init()) fprintf(stderr, "[gfx] could not allocate the frame buffers\n");
	#ifdef __3DS__
	// clear both top-screen buffers so the 40px side borders stay black
	for (int i = 0; i < 2; ++i) {
		u8* fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
		if (fb) memset(fb, 0, SCR_W * SCR_H * 3);
		gfxFlushBuffers();
		gfxSwapBuffers();
	}
#endif
	fprintf(stderr, "[gfx] software renderer ready (%dx%d)\n", (int)RT_W, (int)RT_H);
}

void pc_gfx_begin_frame(void) {}
void pc_gfx_present(void) {}
void pc_gfx_perf_scope_begin(const char*) {}
void pc_gfx_perf_scope_end(void) {}

// ---- window / aspect: this port is always 4:3 -------------------------------
void pc_gfx_set_render_scale(float) {}
float pc_gfx_get_render_scale(void) { return 1.0f; }
void pc_gfx_set_render_resolution(int, int) {}
void pc_gfx_set_aspect_ratio_mode(int) {}
int pc_gfx_get_aspect_ratio_mode(void) { return 1; }
float pc_gfx_get_current_aspect_ratio(void) { return gFullWidth ? 400.0f / 240.0f : 4.0f / 3.0f; }
float pc_gfx_get_window_aspect_ratio(void) { return pc_gfx_get_current_aspect_ratio(); }
void pc_gfx_set_view_aspect_override(float) {}
void pc_gfx_set_proj_offset(float, float) {}
void pc_gfx_get_proj_offset(float* x, float* y) { if (x) *x = 0; if (y) *y = 0; }
void pc_gfx_set_per_pixel_lighting(int) {}
void pc_gfx_shadow_exclude(int) {}
void pc_gfx_set_view_subrect(float, float, float, float) {}
void pc_gfx_clear_view_subrect(void) {}
void pc_gfx_set_hud_virtual_size(int, int) {}
int pc_gfx_get_hud_virtual_height(void) { return 480; }
int pc_gfx_get_hud_virtual_width(void) { return 640; }
void pc_gfx_set_ui_43(int) {}
void pc_gfx_set_ui_43_no_bars(int) {}
int pc_gfx_get_ui_43(void) { return 0; }
void pc_gfx_dim_full_target(unsigned char) {}
void pc_gfx_blur_gx_rect(int, int, int, int, int) {}
void pc_gfx_set_hud_wide(int) {}
int pc_gfx_get_hud_wide(void) { return 0; }
int pc_gfx_menu_wide(void) { return 0; }
void pc_gfx_begin_menu_2d(void) {}
int pc_gfx_menu_virt_width(void) { return 640; }
int pc_gfx_menu_shift_center(void) { return 0; }
int pc_gfx_menu_shift_right(void) { return 0; }
int pc_gfx_menu_shift_slot(int) { return 0; }
void pc_gfx_set_menu_clip_43(int) {}
void pc_gfx_apply_menu_clip_43(void) {}
void pc_gfx_set_out_tint(float, float, float) {}
void pc_gfx_clear_out_tint(void) {}
void pc_gfx_set_mat_color_tint(GXColor) {}
void pc_gfx_clear_mat_color_tint(void) {}
void pc_gfx_set_amb_boost(GXColor) {}
void pc_gfx_clear_amb_boost(void) {}

// ---- matrices / viewport ----------------------------------------------------
void pc_gfx_set_projection(const Mtx44 mtx, GXProjectionType)
{
	if (gRt) { if (mtx) rt_rec_data(RC_PROJ, 0, 0, mtx, 16 * sizeof(f32)); return; }
	impl_set_projection(mtx);
}

void pc_gfx_set_viewport(f32 x, f32 y, f32 w, f32 h, f32, f32)
{
	if (gRt) { rtw(RC_VIEWPORT, { fbits(x), fbits(y), fbits(w), fbits(h) }); return; }
	impl_set_viewport(x, y, w, h);
}

void pc_gfx_set_scissor(u32 x, u32 y, u32 w, u32 h)
{
	if (gRt) { rtw(RC_SCISSOR, { x, y, w, h }); return; }
	impl_set_scissor(x, y, w, h);
}

void pc_gfx_load_pos_mtx(const Mtx mtx, u32 id)
{
	if (gRt) { if (mtx && id < 64) rt_rec_data(RC_POSMTX, 1, &id, mtx, 12 * sizeof(f32)); return; }
	impl_load_pos_mtx(mtx, id);
}

void pc_gfx_set_current_mtx(u32 id)
{
	if (gRt) { if (id < 64) gFeCurMtx = id; rtw(RC_CURMTX, { id }); return; }
	impl_set_current_mtx(id);
}

void pc_gfx_load_nrm_mtx(const Mtx mtx, u32 id)
{
	if (gRt) { if (mtx && id < 64) rt_rec_data(RC_NRMMTX, 1, &id, mtx, 12 * sizeof(f32)); return; }
	impl_load_nrm_mtx(mtx, id);
}

void pc_gfx_load_tex_mtx(const Mtx mtx, u32 id)
{
	if (gRt) { if (mtx && id < 64) rt_rec_data(RC_TEXMTX, 1, &id, mtx, 12 * sizeof(f32)); return; }
	impl_load_tex_mtx(mtx, id);
}

void pc_gfx_set_tex_coord_gen(GXTexCoordID coord, GXTexGenType type, GXTexGenSrc src, u32 mtx)
{
	if (gRt) { rtw(RC_TEXGEN, { (uint32_t)coord, (uint32_t)type, (uint32_t)src, mtx }); return; }
	impl_set_tex_coord_gen(coord, type, src, mtx);
}

// ---- pipeline state ---------------------------------------------------------
void pc_gfx_set_z_mode(GXBool en, GXCompare f, GXBool upd)
{
	if (gRt) { gFePipe.zCompare = en; gFePipe.zFunc = f; gFePipe.zUpdate = upd; rtw(RC_ZMODE, { (uint32_t)en, (uint32_t)f, (uint32_t)upd }); return; }
	impl_set_z_mode(en, f, upd);
}
void pc_gfx_set_blend_mode(GXBlendMode t, GXBlendFactor s, GXBlendFactor d, GXLogicOp op)
{
	if (gRt) { gFePipe.blendType = t; gFePipe.blendSrc = s; gFePipe.blendDst = d; gFePipe.blendOp = op; rtw(RC_BLEND, { (uint32_t)t, (uint32_t)s, (uint32_t)d, (uint32_t)op }); return; }
	impl_set_blend_mode(t, s, d, op);
}
void pc_gfx_set_cull_mode(GXCullMode m)
{
	if (gRt) { gFePipe.cull = m; rtw(RC_CULL, { (uint32_t)m }); return; }
	impl_set_cull_mode(m);
}
PcGfxPipelineState pc_gfx_get_pipeline_state(void) { return gRt ? gFePipe : gPipe; }
void pc_gfx_set_pipeline_state(const PcGfxPipelineState& s)
{
	if (gRt) { gFePipe = s; rt_rec_data(RC_PIPE, 0, 0, &s, sizeof(s)); return; }
	impl_set_pipeline_state(s);
}
void pc_gfx_set_color_update(GXBool u)
{
	if (gRt) { rtw(RC_COLUPD, { (uint32_t)u }); return; }
	impl_set_color_update(u);
}
void pc_gfx_set_alpha_update(GXBool u)
{
	if (gRt) { rtw(RC_ALPHAUPD, { (uint32_t)u }); return; }
	impl_set_alpha_update(u);
}
void pc_gfx_set_alpha_compare(GXCompare c0, u8 r0, GXAlphaOp op, GXCompare c1, u8 r1)
{
	if (gRt) {
		gFeAlphaC0 = c0; gFeAlphaR0 = r0; gFeAlphaOp = op; gFeAlphaC1 = c1; gFeAlphaR1 = r1;
		rtw(RC_ALPHACMP, { (uint32_t)c0, (uint32_t)r0, (uint32_t)op, (uint32_t)c1, (uint32_t)r1 });
		return;
	}
	impl_set_alpha_compare(c0, r0, op, c1, r1);
}
void pc_gfx_get_alpha_compare(GXCompare* c0, u8* r0, GXAlphaOp* op, GXCompare* c1, u8* r1)
{
	if (gRt) {
		if (c0) *c0 = (GXCompare)gFeAlphaC0; if (r0) *r0 = (u8)gFeAlphaR0; if (op) *op = (GXAlphaOp)gFeAlphaOp;
		if (c1) *c1 = (GXCompare)gFeAlphaC1; if (r1) *r1 = (u8)gFeAlphaR1;
		return;
	}
	if (c0) *c0 = (GXCompare)gAlphaC0; if (r0) *r0 = (u8)gAlphaR0; if (op) *op = (GXAlphaOp)gAlphaOp;
	if (c1) *c1 = (GXCompare)gAlphaC1; if (r1) *r1 = (u8)gAlphaR1;
}
void pc_gfx_set_fog(int enabled, float startZ, float endZ, float nearZ, float farZ, unsigned char r, unsigned char g, unsigned char b)
{
	if (gRt) { rtw(RC_FOG, { (uint32_t)enabled, fbits(startZ), fbits(endZ), fbits(nearZ), fbits(farZ), (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) }); return; }
	impl_set_fog(enabled, startZ, endZ, nearZ, farZ, r, g, b);
}
void pc_gfx_set_fog_allowed(int allowed)
{
	if (gRt) { rtw(RC_FOGALLOW, { (uint32_t)allowed }); return; }
	impl_set_fog_allowed(allowed);
}
// A GPU texture of the bottom screen's own, decoded once from a game texture (a GXTexObj the game set up) at full
// size (up to 512 a side), outside the texture cache so it is never thrown out and decoded again. Free it with
// ctr_gfx_own_free.
void* ctr_gfx_texobj_own(const void* texObj)
{
	if (!gGpuOn || !texObj) return 0;
	TexObjData d;
	memcpy(&d, texObj, sizeof(d));
	if (!d.img || !d.w || !d.h || d.w > 1024 || d.h > 1024) return 0;
	uint32_t* tmp = (uint32_t*)malloc((size_t)d.w * d.h * 4);
	if (!tmp) return 0;
	decode_tex(d, tmp);
	int uw = d.w, uh = d.h;
	while (uw > 512 || uh > 512) {
		const int nw = uw > 1 ? uw / 2 : 1, nh = uh > 1 ? uh / 2 : 1;
		for (int y = 0; y < nh; ++y)
			for (int x = 0; x < nw; ++x) {
				const int x0 = x * uw / nw, y0 = y * uh / nh;
				const int x1 = (x0 + 1 < uw) ? x0 + 1 : x0, y1 = (y0 + 1 < uh) ? y0 + 1 : y0;
				const uint32_t a = tmp[y0 * uw + x0], b = tmp[y0 * uw + x1], c = tmp[y1 * uw + x0], e = tmp[y1 * uw + x1];
				uint32_t o = 0;
				for (int sh = 0; sh < 32; sh += 8)
					o |= ((((a >> sh) & 255) + ((b >> sh) & 255) + ((c >> sh) & 255) + ((e >> sh) & 255) + 2) >> 2) << sh;
				tmp[y * nw + x] = o;
			}
		uw = nw; uh = nh;
	}
	GpuTexture* g = ctr_gpu_tex_create(tmp, uw, uh);
	free(tmp);
	return g;
}
void ctr_gfx_own_free(void* t)
{
	if (t) ctr_gpu_tex_free((GpuTexture*)t);
}

// The GPU copy of a game texture (a GXTexObj the game set up), made now if needed; for the bottom screen's radar.
void* ctr_gfx_texobj_gpu(const void* texObj)
{
	if (!gGpuOn || !texObj) return 0;
	const TexImg* t = tex_for_obj((const GXTexObj*)texObj);
	return t ? (void*)t->gpu : 0;
}
void ctr_gfx_bottom_pass(int on)
{
	if (gInPrim) pc_gfx_end();
	if (gRt) { rtw(RC_BOTPASS, { (uint32_t)on }); return; }
	impl_bottom_pass(on);
}
void pc_gfx_set_anisotropy(int) {}

// ---- channels & lights -------------------------------------------------------
void pc_gfx_set_chan_ctrl(GXChannelID chan, GXBool en, GXColorSrc amb, GXColorSrc mat, u32 mask, GXDiffuseFn diff, GXAttnFn attn)
{
	if (gRt) { rtw(RC_CHANCTRL, { (uint32_t)chan, (uint32_t)en, (uint32_t)amb, (uint32_t)mat, mask, (uint32_t)diff, (uint32_t)attn }); return; }
	impl_set_chan_ctrl(chan, en, amb, mat, mask, diff, attn);
}
// M81: the next n draws' state goes into the log (in order with the draws, through the render thread)
extern "C" void ctr_gfx_diag(int n)
{
	if (gRt) { rtw(RC_DIAG, { (uint32_t)n }); return; }
	gCtrDiagNext = n;
}
void pc_gfx_set_chan_mat_color(GXChannelID chan, GXColor c)
{
	if (gRt) { rtw(RC_CHANMAT, { (uint32_t)chan, colbits(c) }); return; }
	impl_set_chan_mat_color(chan, c);
}
void pc_gfx_set_chan_amb_color(GXChannelID chan, GXColor c)
{
	if (gRt) { rtw(RC_CHANAMB, { (uint32_t)chan, colbits(c) }); return; }
	impl_set_chan_amb_color(chan, c);
}

void pc_gfx_init_light_pos(void* o, f32 x, f32 y, f32 z) { if (!o) return; f32* p = (f32*)((u8*)o + 0x28); p[0] = x; p[1] = y; p[2] = z; }
void pc_gfx_init_light_dir(void* o, f32 x, f32 y, f32 z) { if (!o) return; f32* p = (f32*)((u8*)o + 0x34); p[0] = x; p[1] = y; p[2] = z; }
void pc_gfx_init_light_color(void* o, GXColor c) { if (!o) return; u8* r = (u8*)o; r[0x0C] = c.r; r[0x0D] = c.g; r[0x0E] = c.b; r[0x0F] = c.a; }
void pc_gfx_init_light_attn(void* o, f32 a0, f32 a1, f32 a2, f32 k0, f32 k1, f32 k2)
{
	if (!o) return;
	f32* a = (f32*)((u8*)o + 0x10); a[0] = a0; a[1] = a1; a[2] = a2;
	f32* k = (f32*)((u8*)o + 0x1C); k[0] = k0; k[1] = k1; k[2] = k2;
}
void pc_gfx_init_light_attn_a(void* o, f32 a0, f32 a1, f32 a2) { if (!o) return; f32* a = (f32*)((u8*)o + 0x10); a[0] = a0; a[1] = a1; a[2] = a2; }
void pc_gfx_init_light_attn_k(void* o, f32 k0, f32 k1, f32 k2) { if (!o) return; f32* k = (f32*)((u8*)o + 0x1C); k[0] = k0; k[1] = k1; k[2] = k2; }
void pc_gfx_init_specular_dir(void* o, f32 x, f32 y, f32 z)
{
	if (!o) return;
	f32 vx = -x, vy = -y, vz = -z + 1.0f;
	const f32 mag = sqrtf(vx * vx + vy * vy + vz * vz);
	if (mag > 1e-6f) { vx /= mag; vy /= mag; vz /= mag; } else { vx = 0; vy = 0; vz = 1; }
	f32* d = (f32*)((u8*)o + 0x34); d[0] = vx; d[1] = vy; d[2] = vz;
	const f32 big = 1024.0f * 1024.0f;
	f32* p = (f32*)((u8*)o + 0x28); p[0] = -x * big; p[1] = -y * big; p[2] = -z * big;
}
void pc_gfx_load_light(void* o, u32 mask)
{
	// (the light object's bytes are copied: the game may change it before the worker draws)
	if (gRt) { if (o) rt_rec_data(RC_LIGHT, 1, &mask, o, 0x40); return; }
	impl_load_light(o, mask);
}

// ---- TEV ---------------------------------------------------------------------
void pc_gfx_set_tev_order(GXTevStageID stage, GXTexCoordID coord, GXTexMapID map, GXChannelID chan)
{
	if (gRt) { rtw(RC_TEVORDER, { (uint32_t)stage, (uint32_t)coord, (uint32_t)map, (uint32_t)chan }); return; }
	impl_set_tev_order(stage, coord, map, chan);
}
static int gChanCount = -1;
extern "C" int ctr_cfg_int(const char* key, int def);
void pc_gfx_set_num_chans(u8 n)
{
	if (gChanCount < 0) gChanCount = ctr_cfg_int("numchans", 1) == 1 ? 1 : 0;   // gfx.txt numchans=0 = old (ignored)
	if (!gChanCount) return;
	if (gRt) { rtw(RC_NUMCHANS, { (uint32_t)n }); return; }
	impl_set_num_chans(n);
}
void pc_gfx_set_num_tev_stages(u8 n)
{
	if (gRt) { rtw(RC_NUMTEV, { (uint32_t)n }); return; }
	impl_set_num_tev_stages(n);
}
void pc_gfx_set_tev_color_in(GXTevStageID s, GXTevColorArg a, GXTevColorArg b, GXTevColorArg c, GXTevColorArg d)
{
	if (gRt) { rtw(RC_TEVCIN, { (uint32_t)s, (uint32_t)a, (uint32_t)b, (uint32_t)c, (uint32_t)d }); return; }
	impl_set_tev_color_in(s, a, b, c, d);
}
void pc_gfx_set_tev_alpha_in(GXTevStageID s, GXTevAlphaArg a, GXTevAlphaArg b, GXTevAlphaArg c, GXTevAlphaArg d)
{
	if (gRt) { rtw(RC_TEVAIN, { (uint32_t)s, (uint32_t)a, (uint32_t)b, (uint32_t)c, (uint32_t)d }); return; }
	impl_set_tev_alpha_in(s, a, b, c, d);
}
void pc_gfx_set_tev_color_op(GXTevStageID s, GXTevOp op, GXTevBias bias, GXTevScale sc, GXBool clamp, GXTevRegID out)
{
	if (gRt) { rtw(RC_TEVCOP, { (uint32_t)s, (uint32_t)op, (uint32_t)bias, (uint32_t)sc, (uint32_t)clamp, (uint32_t)out }); return; }
	impl_set_tev_color_op(s, op, bias, sc, clamp, out);
}
void pc_gfx_set_tev_alpha_op(GXTevStageID s, GXTevOp op, GXTevBias bias, GXTevScale sc, GXBool clamp, GXTevRegID out)
{
	if (gRt) { rtw(RC_TEVAOP, { (uint32_t)s, (uint32_t)op, (uint32_t)bias, (uint32_t)sc, (uint32_t)clamp, (uint32_t)out }); return; }
	impl_set_tev_alpha_op(s, op, bias, sc, clamp, out);
}
void pc_gfx_set_tev_color(GXTevRegID r, GXColor c)
{
	if (gRt) { rtw(RC_TEVCOLOR, { (uint32_t)r, colbits(c) }); return; }
	impl_set_tev_color(r, c);
}
void pc_gfx_set_tev_color_s10(GXTevRegID r, GXColorS10 c)
{
	if (gRt) { rtw(RC_TEVCOLORS10, { (uint32_t)r, (uint32_t)(int32_t)c.r, (uint32_t)(int32_t)c.g, (uint32_t)(int32_t)c.b, (uint32_t)(int32_t)c.a }); return; }
	impl_set_tev_color_s10(r, c);
}
void pc_gfx_set_tev_kcolor(GXTevKColorID id, GXColor c)
{
	if (gRt) { rtw(RC_KCOLOR, { (uint32_t)id, colbits(c) }); return; }
	impl_set_tev_kcolor(id, c);
}
void pc_gfx_set_tev_kcolor_sel(GXTevStageID s, GXTevKColorSel sel)
{
	if (gRt) { rtw(RC_KCSEL, { (uint32_t)s, (uint32_t)sel }); return; }
	impl_set_tev_kcolor_sel(s, sel);
}
void pc_gfx_set_tev_kalpha_sel(GXTevStageID s, GXTevKAlphaSel sel)
{
	if (gRt) { rtw(RC_KASEL, { (uint32_t)s, (uint32_t)sel }); return; }
	impl_set_tev_kalpha_sel(s, sel);
}
void pc_gfx_set_tev_swap_mode(GXTevStageID s, GXTevSwapSel ras, GXTevSwapSel tex)
{
	if (gRt) { rtw(RC_SWAP, { (uint32_t)s, (uint32_t)ras, (uint32_t)tex }); return; }
	impl_set_tev_swap_mode(s, ras, tex);
}
void pc_gfx_set_tev_swap_mode_table(GXTevSwapSel t, GXTevColorChan r, GXTevColorChan g, GXTevColorChan b, GXTevColorChan a)
{
	if (gRt) { rtw(RC_SWAPTBL, { (uint32_t)t, (uint32_t)r, (uint32_t)g, (uint32_t)b, (uint32_t)a }); return; }
	impl_set_tev_swap_mode_table(t, r, g, b, a);
}

// ---- textures ----------------------------------------------------------------
void pc_gfx_init_tex_obj(GXTexObj* obj, void* img, u16 w, u16 h, GXTexFmt fmt, GXTexWrapMode ws, GXTexWrapMode wt, GXBool)
{
	if (!obj) return;
	TexObjData d; memset(&d, 0, sizeof(d));
	d.img = img; d.w = w; d.h = h; d.fmt = (uint8_t)fmt; d.wrapS = (uint8_t)ws; d.wrapT = (uint8_t)wt;
	memcpy(obj, &d, sizeof(d));
}
void pc_gfx_init_tex_obj_rgba(GXTexObj* obj, void* rgba, u16 w, u16 h, GXTexWrapMode ws, GXTexWrapMode wt)
{
	if (!obj) return;
	TexObjData d; memset(&d, 0, sizeof(d));
	d.img = rgba; d.w = w; d.h = h; d.fmt = TEX_RGBA_RAW; d.wrapS = (uint8_t)ws; d.wrapT = (uint8_t)wt;
	memcpy(obj, &d, sizeof(d));
}
void pc_gfx_init_tex_obj_ci(GXTexObj* obj, void* img, u16 w, u16 h, GXCITexFmt fmt, GXTexWrapMode ws, GXTexWrapMode wt, GXBool, u32 tlutName)
{
	if (!obj) return;
	TexObjData d; memset(&d, 0, sizeof(d));
	d.img = img; d.w = w; d.h = h; d.fmt = (uint8_t)fmt; d.wrapS = (uint8_t)ws; d.wrapT = (uint8_t)wt; d.ci = 1;
	const TlutData& t = gTlut[tlutName & 31];
	d.pal = t.lut; d.npal = t.n; d.palFmt = t.fmt;
	memcpy(obj, &d, sizeof(d));
}
void pc_gfx_init_tlut_obj(GXTlutObj* obj, void* lut, GXTlutFmt fmt, u16 n)
{
	if (!obj) return;
	TlutData t; memset(&t, 0, sizeof(t));
	t.lut = lut; t.n = n; t.fmt = (uint8_t)fmt;
	memcpy(obj, &t, sizeof(t));
}
void pc_gfx_load_tlut(GXTlutObj* obj, u32 name)
{
	if (!obj) return;
	memcpy(&gTlut[name & 31], obj, sizeof(TlutData));
}
void pc_gfx_load_tex_obj(GXTexObj* obj, GXTexMapID id)
{
	if ((int)id < 0 || (int)id >= 8) return;
	const uint64_t t0 = prof_now();
	if (gRt) {
		// decoded and made here; the worker gets the result
		const TexImg* t = obj ? tex_for_obj(obj) : 0;
		gFeTexSel[id] = t;
		rt_emit_loadtex((int)id, t);
	} else {
		gTexSel[id] = obj ? tex_for_obj(obj) : 0;
		gDirty = true;
	}
	gP.tex += prof_now() - t0;
	++gP.texLoads;
}
void pc_gfx_release_texture(void*) {}
void pc_gfx_invalidate_cpu_range(const void* p, size_t n) { if (gGpuOn) gpu_invalidate_range(p, n); }
void pc_gfx_invalidate_resident_meshes(void) {}
void pc_gfx_get_texture_stats(size_t* live, size_t* liveBytes, size_t* peak, size_t* created, size_t* released)
{
	if (live) *live = gTexCreated - gTexReleased;
	if (liveBytes) *liveBytes = gTexBytes;
	if (peak) *peak = gTexPeak;
	if (created) *created = gTexCreated;
	if (released) *released = gTexReleased;
}

// ---- vertex setup ------------------------------------------------------------
void pc_gfx_clear_vtx_desc(void) { for (int i = 0; i < GX_VA_MAX_ATTR; ++i) if (gVtxDesc[i] != GX_NONE) { gVtxDesc[i] = GX_NONE; ++gVtxSerial; } }
void pc_gfx_set_vtx_desc(GXAttr attr, GXAttrType type) { if ((int)attr >= 0 && (int)attr < GX_VA_MAX_ATTR && gVtxDesc[attr] != type) { gVtxDesc[attr] = type; ++gVtxSerial; } }
void pc_gfx_set_vtx_attr_fmt(GXVtxFmt fmt, GXAttr attr, GXCompCnt cnt, GXCompType type, u8 frac)
{
	if ((int)fmt >= 0 && (int)fmt < 8 && (int)attr >= 0 && (int)attr < GX_VA_MAX_ATTR) {
		VFmt& v = gVtxFmt[fmt][attr];
		if (v.cnt != cnt || v.type != type || v.frac != frac) { v.cnt = cnt; v.type = type; v.frac = frac; ++gVtxSerial; }
	}
}
void pc_gfx_set_array(GXAttr attr, void* base, u8 stride)
{
	if ((int)attr >= 0 && (int)attr < GX_VA_MAX_ATTR) {
		if (gVtxArr[attr].base != (const uint8_t*)base || gVtxArr[attr].stride != stride) {
			gVtxArr[attr].base = (const uint8_t*)base; gVtxArr[attr].stride = stride; ++gVtxSerial;
		}
	}
}

// ---- immediate mode ------------------------------------------------------------
void pc_gfx_begin(GXPrimitive type, GXVtxFmt, u16)
{
	if (!gInited) pc_gfx_init();
	if (gInPrim) pc_gfx_end();
	if (!gRt) ensure_ctx();                  // (render thread: the material is the worker's, built when it draws)
	gInPrim = true; gPrimType = type; gHaveCur = false; gVn = 0;
	raw_defaults(gCur);
}
void pc_gfx_position(f32 x, f32 y, f32 z)
{
	if (!gInPrim) return;
	imm_flush_vertex();
	gCur.pos[0] = x; gCur.pos[1] = y; gCur.pos[2] = z;
	gHaveCur = true;
}
void pc_gfx_color(u8 r, u8 g, u8 b, u8 a) { gCur.c0[0] = r; gCur.c0[1] = g; gCur.c0[2] = b; gCur.c0[3] = a; }
void pc_gfx_texcoord(f32 u, f32 v) { gCur.tc[0][0] = u; gCur.tc[0][1] = v; }
void pc_gfx_normal(f32 x, f32 y, f32 z) { gCur.nrm[0] = x; gCur.nrm[1] = y; gCur.nrm[2] = z; }
void pc_gfx_end(void)
{
	if (!gInPrim) return;
	const uint64_t t0 = prof_now();
	imm_flush_vertex();
	gInPrim = false;
	if (gVn > 0) {
		++gDrawCalls;
		if (gGpuOn) gpu_draw_imm(gPrimType, gImmRaw, gVn);
		else draw_prim_timed(gPrimType, gVb, gVn);
	}
	gVn = 0;
	gP.imm += prof_now() - t0;
}
void pc_gfx_push_u8(u8) {}
void pc_gfx_push_u16(u16) {}
void pc_gfx_push_u32(u32) {}
void pc_gfx_push_s8(s8) {}
void pc_gfx_push_s16(s16) {}
void pc_gfx_push_s32(s32) {}
void pc_gfx_push_f32(f32) {}

void pc_gfx_call_display_list(const void* list, u32 nbytes)
{
	if (!gInited) pc_gfx_init();
	if (gInPrim) pc_gfx_end();
	const uint64_t t0 = prof_now();
	run_display_list(list, nbytes);
	gP.dl += prof_now() - t0;
	++gP.dlCount;
}
void pc_gfx_replay_display_list(const void* list, u32 nbytes) { pc_gfx_call_display_list(list, nbytes); }

// ---- frame end ---------------------------------------------------------------------
void pc_gfx_set_copy_clear(GXColor c, u32 clearZ)
{
	gClearColor = (Pix)c.r | ((Pix)c.g << 8) | ((Pix)c.b << 16) | ((Pix)c.a << 24);
	gClearZ = (float)(clearZ & 0xFFFFFF) / 16777215.0f;
}

// Render sizes the controller can pick from (index 0 = full 320x240).
static const short kLadder[][2] = { { 320, 240 }, { 288, 216 }, { 256, 192 }, { 224, 168 }, { 192, 144 },
                                    { 160, 120 }, { 128, 96 }, { 112, 84 }, { 96, 72 } };
static const int kLadderN = (int)(sizeof(kLadder) / sizeof(kLadder[0]));
static inline double ladder_area(int i) { return (double)kLadder[i][0] * kLadder[i][1] / (320.0 * 240.0); }

static int gResIdx = 0;
static int gResLock = 1; // 1 = keep full size (the automatic size control only helps when pixel fill is the bottleneck)

struct Window {
	uint64_t t, idle, prim, clr;
	unsigned n;
};

static void print_report(const Window& a, const Window& b)
{
	const unsigned n = b.n - a.n;
	if (!n) return;
	const double F = PROF_MS(b.t - a.t) / n;
	const double idle = PROF_MS(b.idle - a.idle) / n;
	const double W = F - idle;
	printf("[gfx] n=%u fps=%.1f frame=%.1fms work=%.1f idle=%.1f | dl=%.1f imm=%.1f prim=%.1f tex=%.1f(dec %.1f x%u) ctx=%.1f(x%u) pres=%.1f clr=%.1f | res %dx%d | "
	       "tri %u/%u px %uk (gen %uk pass %uk mod %uk rep %uk) dc %u dl %u v %u tex %uK\n",
	       n, 1000.0 / F, F, W, idle, PROF_MS(gP.dl) / n, PROF_MS(gP.imm) / n, PROF_MS(gP.prim) / n, PROF_MS(gP.tex) / n, PROF_MS(gP.texDec) / n,
	       gP.texDecodes, PROF_MS(gP.ctx) / n, gP.ctxBuilds, PROF_MS(gP.present) / n, PROF_MS(gP.clear) / n, gRtW, gRtH,
	       gRStats.trisDrawn / n, gRStats.tris / n, gRStats.pixels / n / 1000, gRStats.pxMode[0] / n / 1000, gRStats.pxMode[1] / n / 1000,
	       gRStats.pxMode[2] / n / 1000, gRStats.pxMode[3] / n / 1000, gDrawCalls / n, gP.dlCount / n, gVerts / n, (unsigned)(gTexBytes / 1024));
	// the six most expensive material set-ups
	bool used[40] = {};
	for (int rank = 0; rank < 6; ++rank) {
		int best = -1;
		for (int i = 0; i < gPEn; ++i) if (!used[i] && (best < 0 || gPE[i].ticks > gPE[best].ticks)) best = i;
		if (best < 0 || gPE[best].ticks == 0) break;
		used[best] = true;
		const ProfEnt& e = gPE[best];
		const double ms = PROF_MS(e.ticks) / n;
		const double nsPx = e.px ? PROF_MS(e.ticks) * 1.0e6 / e.px : 0.0;
		printf("[gfx]  #%d %.1fms/f px %uk/f tri %u/f calls %u/f %.0fns/px | stg %d fast %d samp %d blend %d(%d,%d) z %02x atest %d cull %d |",
		       rank + 1, ms, e.px / n / 1000, e.tris / n, e.calls / n, nsPx, e.nstg, e.fast, e.nsamp, e.blend, e.bsrc, e.bdst, e.z, e.aTest, e.cull);
		for (int k = 0; k < 4 && k < e.nstg; ++k)
			printf(" [c%x%x%x%x a%x%x%x%x op%d/%d b%02x s%02x r%d t%d o%02x]", e.cc[k][0], e.cc[k][1], e.cc[k][2], e.cc[k][3],
			       e.ca[k][0], e.ca[k][1], e.ca[k][2], e.ca[k][3], e.cop[k], e.aop[k], e.bias[k], e.scale[k], (int)e.ras[k] - 1, e.samp[k], e.out[k]);
		printf("\n");
	}
	fflush(stdout);
}

static void apply_res(int idx, const char* why)
{
	if (idx < 0) idx = 0;
	if (idx >= kLadderN) idx = kLadderN - 1;
	if (idx == gResIdx) return;
	printf("[gfx] render size %dx%d -> %dx%d (%s)\n", gRtW, gRtH, kLadder[idx][0], kLadder[idx][1], why);
	fflush(stdout);
	gResIdx = idx;
	raster_set_size(kLadder[idx][0], kLadder[idx][1]);
	gDirty = true;
}

void pc_gfx_copy_disp(void*, GXBool clear)
{
	static Window rep = {}, ctl = {};
	static unsigned frames = 0;
	static int settle = 0, calm = 0;
	if (!gInited) pc_gfx_init();
	if (gInPrim) pc_gfx_end();
	// the clear the next frame starts with (the GPU path; applied when that frame begins)
	const uint32_t nextClearRgba = ((uint32_t)(gClearColor & 255) << 24) | ((uint32_t)((gClearColor >> 8) & 255) << 16) |
	                               ((uint32_t)((gClearColor >> 16) & 255) << 8) | 255u;
	{
		const uint64_t t0 = prof_now();
		if (gRt) rt_submit_frame(clear != 0, nextClearRgba);   // hands the frame to the worker, starts the next one
		else if (gGpuOn) ctr_gpu_frame_end(); else raster_present();
		gP.present += prof_now() - t0;
	}
	// frame bookkeeping
	++frames;
	++gFrameSerial;
	if (frames <= 3) { printf("[gfx] copy_disp #%u (gpu=%d, clear=%d)\n", frames, (int)gGpuOn, (int)clear); fflush(stdout); }
	const uint64_t now = prof_now();
	if (!rep.t) { rep.t = ctl.t = now; rep.n = ctl.n = frames - 1; rep.idle = ctl.idle = gCtrIdleTicks; }

	// automatic render size: aim for <= ~31 ms of real work per frame
	bool sizeChanged = false;
	{
		const double elapsed = PROF_MS(now - ctl.t);
		const unsigned n = frames - ctl.n;
		if (!gGpuOn && !gResLock && (n >= 4 || (n >= 1 && elapsed > 1000.0))) {
			const double W = elapsed / n - PROF_MS(gCtrIdleTicks - ctl.idle) / n;
			const double Rs = PROF_MS((gP.prim - ctl.prim) + (gP.clear - ctl.clr)) / n;
			const double aCur = ladder_area(gResIdx);
			if (settle > 0) {
				--settle;
			} else if (W > 32.0 && Rs > 0.25 * W && gResIdx < kLadderN - 1) {
				double ratio = (Rs - (W - 30.0)) / Rs;
				if (ratio < 0.3) ratio = 0.3;
				const double aNew = aCur * ratio;
				int ni = gResIdx;
				while (ni < kLadderN - 1 && ladder_area(ni) > aNew) ++ni;
				if (ni == gResIdx) ++ni;
				apply_res(ni, "frame too slow");
				sizeChanged = true; settle = 2; calm = 0;
			} else if (W < 21.0 && gResIdx > 0) {
				if (++calm >= 3) {
					const double predicted = W - Rs + Rs * ladder_area(gResIdx - 1) / aCur;
					if (predicted < 28.0) { apply_res(gResIdx - 1, "room to spare"); sizeChanged = true; settle = 2; }
					calm = 0;
				}
			} else {
				calm = 0;
			}
			ctl.t = now; ctl.n = frames; ctl.idle = gCtrIdleTicks; ctl.prim = gP.prim; ctl.clr = gP.clear;
		}
	}

	if (gRt) {
		// (the clear went to the worker with the next frame: rt_submit_frame)
	} else if (gGpuOn) {
		ctr_gpu_set_clear(clear != 0, nextClearRgba);
	} else if (clear || sizeChanged) {
		const uint64_t t0 = prof_now();
		raster_clear(gClearColor, gClearZ);
		gP.clear += prof_now() - t0;
	}

	// report
	if (PROF_MS(now - rep.t) >= 2000.0) {
		Window cur = { now, gCtrIdleTicks, 0, 0, frames };
		print_report(rep, cur);
		phase_report(frames - rep.n);
		rep.t = now; rep.n = frames; rep.idle = gCtrIdleTicks;
		memset(&gP, 0, sizeof(gP));
		memset(&gRStats, 0, sizeof(gRStats));
		for (int i = 0; i < gPEn; ++i) { gPE[i].ticks = 0; gPE[i].px = 0; gPE[i].tris = 0; gPE[i].calls = 0; }
		gDrawCalls = 0; gVerts = 0; gDLs = 0;
		if (gRt) rt_report();                    // the GPU side is printed by the worker (its counters)
		else if (gGpuOn) gpu_report();
		// the control window reads gP, which was just cleared
		ctl.t = now; ctl.n = frames; ctl.idle = gCtrIdleTicks; ctl.prim = 0; ctl.clr = 0;
	}
}

// ---- debug / capture / misc ----------------------------------------------------------
void pc_gfx_begin_capture(uint64_t) {}
void pc_gfx_end_capture() {}
void pc_gfx_enable_capture(bool) {}
bool pc_gfx_is_capture_enabled() { return false; }
bool pc_gfx_replay_captured_frame(void) { return false; }
void pc_gfx_set_shader_specialisation(bool) {}
bool pc_gfx_get_shader_specialisation(void) { return false; }
size_t pc_gfx_get_specialised_program_count(void) { return 0; }
void pc_gfx_flush_batch(void) {}
void pc_gfx_reset_ui_state(void) {}
void pc_gfx_flush_submit_stats(void) {}
void pc_gfx_note_menu_tap_space(int, int) {}
bool pc_gfx_menu_pointer_to_graph(float, float, float*, float*) { return false; }
bool pc_gfx_menu_graph_point(bool, float*, float*) { return false; }
void pc_gfx_set_dof_focus(float) {}
void pc_gfx_filesel_debug_probe(const char*) {}
void pc_gfx_filesel_debug_set_fx(int) {}
void pc_gfx_filesel_debug_note_aspect(float, int, int) {}
void pc_gfx_filesel_debug_note_ptcl(unsigned, unsigned, unsigned, float) {}
void pc_gfx_title_debug_probe(const char*) {}

} // extern "C"

unsigned pc_gfx_overlay_texture_create(int, int, const unsigned char*) { return 0; }
void pc_gfx_overlay_begin(void) {}
void pc_gfx_overlay_sprite(unsigned, float, float, float, float, float, float, float, float, float) {}
void pc_gfx_overlay_end(void) {}
void pc_gfx_get_drawable_size(int* w, int* h) { if (w) *w = SCR_W; if (h) *h = SCR_H; }
bool pc_gfx_project_current(float, float, float, float*, float*) { return false; }
bool pc_gfx_project_with_mtx(const float (*)[4], float, float, float, float*, float*) { return false; }

// ---------------------------------------------------------------------------
// 3DS present: called by pc_window_swap_buffers once per game frame
// ---------------------------------------------------------------------------
extern "C" void ctr_present_frame(void)
{
	static unsigned frames = 0;
	++frames;
	gCtrFrame = frames;
#ifdef __3DS__
	if (!gGpuOn && gFrameReady) {
	gfxFlushBuffers();
		gfxSwapBuffers();
		gFrameReady = false;
	}
	{
		// Pace to the display only when the frame is on time. A frame that already took longer than two refreshes
		// (a 30 FPS frame) is shown at the next refresh by the GPU anyway; waiting here as well turned every frame
		// that ran a little over 33 ms into a 50 ms one (20 FPS) instead of ~35 ms.
		static uint64_t sLastPresent = 0;
		const uint64_t now = prof_now();
		const uint64_t late = (uint64_t)SYSCLOCK_ARM11 * 31 / 1000;   // 31 ms
		if (!gGpuOn || sLastPresent == 0 || now - sLastPresent < late) {
			gspWaitForVBlank();
			gCtrIdleTicks += prof_now() - now;
		}
		sLastPresent = prof_now();
	}
#endif
}
