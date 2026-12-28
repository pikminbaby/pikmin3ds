// PICA200 back end (citro3d): render target, vertex shader, textures, state and draw calls.
//
// The caller (ctr_gfx.cpp) expands display lists into GpuGeom buffers once, keeps them in the static
// arena and replays them every frame with a GpuState + palette. The GPU does the transform, lighting,
// texture-coordinate generation, texturing, blending and depth test.
#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "ctr_gpu.h"
#include "ctr_gpu_uniforms.h"
#include "ctr_trace.h"

extern const uint32_t gGxVsShbin[];
extern const size_t gGxVsShbinSize;
extern const uint32_t gTestVsShbin[];
extern const size_t gTestVsShbinSize;
extern "C" void ctr_shot_maybe(unsigned frame);
extern const int gProbeCount;
extern const char* const gProbeName[];
extern const uint32_t* const gProbeData[];
extern const size_t gProbeSize[];

// The numeric values ctr_gpu_tev.cpp and ctr_gfx.cpp rely on.
static_assert(GPU_PRIMARY_COLOR == 0 && GPU_TEXTURE0 == 3 && GPU_CONSTANT == 0xE && GPU_PREVIOUS == 0xF, "tev sources");
static_assert(GPU_TEVOP_RGB_SRC_COLOR == 0 && GPU_TEVOP_RGB_ONE_MINUS_SRC_COLOR == 1 && GPU_TEVOP_RGB_SRC_ALPHA == 2 &&
              GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA == 3 && GPU_TEVOP_A_SRC_ALPHA == 0, "tev operands");
static_assert(GPU_REPLACE == 0 && GPU_MODULATE == 1 && GPU_ADD == 2 && GPU_ADD_SIGNED == 3 && GPU_INTERPOLATE == 4 &&
              GPU_SUBTRACT == 5 && GPU_MULTIPLY_ADD == 8, "tev functions");
static_assert(GPU_NEVER == 0 && GPU_ALWAYS == 1 && GPU_EQUAL == 2 && GPU_NOTEQUAL == 3 && GPU_LESS == 4 &&
              GPU_LEQUAL == 5 && GPU_GREATER == 6 && GPU_GEQUAL == 7, "test functions");
static_assert(GPU_TEVSCALE_1 == 0 && GPU_TEVSCALE_2 == 1 && GPU_TEVSCALE_4 == 2, "tev scale");
static_assert(sizeof(GpuVtx) == 56, "GpuVtx layout");
static_assert(GPU_WRITE_RED == 1 && GPU_WRITE_GREEN == 2 && GPU_WRITE_BLUE == 4 && GPU_WRITE_ALPHA == 8 && GPU_WRITE_DEPTH == 0x10 &&
              GPU_WRITE_COLOR == 0xF, "write mask bits (ctr_gfx_gpu.inc PW_*)");

namespace {

enum { TARGET_W = 240, TARGET_H = 400, CMDBUF_BYTES = 2 * 1024 * 1024, CMD_MARGIN_WORDS = 8192 };
enum { SCREEN_W = 400, SCREEN_H = 240 };

struct Uni {
	int proj, pal, lpos, ldir, lcol, lata, latk, ambc, matc, diffsel, tgr, tgb;
	int chanLit, matVtx, aMatVtx, ambVtx, lon[4];
};

bool sOk = false;
bool sInFrame = false;
C3D_RenderTarget* sTarget = NULL;
C3D_RenderTarget* sBottom = NULL;        // the bottom screen, made the first time something is drawn there
bool sBottomTried = false;
u32 sMainThreadId = 0;
// the target being drawn on: its PICA size (rotated: width = screen height) and its logical screen size
int sTW = TARGET_W, sTH = TARGET_H, sSW = SCREEN_W, sSH = SCREEN_H;
DVLB_s* sDvlb = NULL;
shaderProgram_s sProg;
Uni U;
C3D_AttrInfo sAttr;
C3D_BufInfo sBuf;

// arenas
uint8_t* sStatic = NULL; size_t sStaticSize = 0, sStaticUsed = 0, sStaticFlushed = 0;
uint8_t* sStream = NULL; size_t sStreamSize = 0, sStreamUsed = 0;
size_t sStreamPeak = 0;

// clear colour for the next frame (0xRRGGBBAA)
uint32_t sClearRgba = 0x000000FFu;
uint32_t sHwClear = 0x000000FFu;        // colour of the hardware clear (self test only changes it)
bool sClearPending = true;               // clear the target at the start of the next frame
bool sResetPending = false;              // static arena is dropped at the next frame start (the GPU may still be reading it)
uint32_t sStaticGen = 1;

// statistics
unsigned sDraws = 0, sVerts = 0, sTris = 0, sDropped = 0, sFrames = 0;
unsigned sCmdPeakWords = 0;
unsigned sFrameDraws = 0, sFrameTris = 0, sFrameDrops = 0;
int sLogBudget = 0;                      // frames that get logged in full (self test sets this per stage)
bool sLogThis = false;
int sTraceDraws = 24;                    // draw calls that leave trace points (hang hunting)
size_t sTexBytes = 0; int sTexCount = 0;

// deferred texture frees
struct Pending { C3D_Tex tex; };
Pending* sPend = NULL; int sPendN = 0, sPendCap = 0;

// shadows of what the hardware already has
float sUniShadow[96][4];
bool sUniKnown[96];
uint8_t sBoolKnown = 0, sBoolVal = 0;     // one bit per bool uniform we use (8 of them)
GpuState sLast; bool sLastValid = false;
const void* sLastVtxBase = NULL;
GpuTexture* sBound[GPU_NUNIT];          // what citro3d currently holds per unit (NULL = nothing)
static bool sRawOn = true, sRawNeedC3d = true, sReorder = true;
static unsigned sRawTexEpoch = 0, sRawDraws = 0;
static GpuTexture* sRawBound[GPU_NUNIT] = {};
GpuTexture* sDummy = NULL;                // 8x8 texture parked on units 1 and 2 when they are not needed
uint8_t sBoundWrapS[GPU_NUNIT], sBoundWrapT[GPU_NUNIT];
PicaStage sLastStage[GPU_NSTAGE]; bool sStageValid = false;

uint8_t kMorton[8][8];

} // namespace

static void batch_flush(void);
extern "C" void ctr_bottom_hook(void);
static unsigned sTexEpoch = 0;   // bumped when a texture changes size (texgen scale lives in the uniforms)
namespace {
enum { BATCH_V = 1024, BATCH_I = 1536, BATCH_SMALL_V = 96, BATCH_VBUF = 768 * 1024, BATCH_IBUF = 128 * 1024 };
struct Batch { bool open; GpuState s; GpuPalette pal; GpuVtx* v; uint16_t* idx; int nv, ni, cnt, capV, capI; };
Batch sB = { false };
uint8_t* sBV = NULL; uint8_t* sBI = NULL;       // per-frame bump buffers (an open batch owns their tail)
size_t sBVUsed = 0, sBIUsed = 0;

// ---- render thread ("fast mode", see ctr_gpu.h) ----
// The stream arena becomes slots: the front end fills one while the worker and the GPU use the others. Since M56 there
// are three (1024 + 512 + 512 KB, the same memory as the two 1024 KB halves before), so the front end no longer waits for
// the GPU to finish the frame before last: frames n - 1 and n - 2 may still be in use, the third slot is free. A frame
// that outgrows its slot moves on to another free one, waiting for the GPU only then (fe_pick_slot). gfx.txt rtdeep=0 =
// the old two halves.
extern "C" int ctr_cfg_int(const char* key, int def);
bool sRt = false;
// M58: slot 3 is the whole second half (= slots 1 + 2), for frames that need a full 1 MB (loading screens). sOcc says
// which parts of memory a slot covers; frame masks are in those bits. A frame may never cover all of memory (bits 7):
// the next frame would have nowhere to go (M56/M57: it then reused memory still being drawn = black flashes).
uint8_t* sHalf[4] = { NULL, NULL, NULL, NULL };
size_t sSlotSize[4] = { 0, 0, 0, 0 };
static const unsigned sOcc[4] = { 1u, 2u, 4u, 6u };
unsigned sSlotAllow = 0x9;               // slots that may be picked (rtdeep=0: 0 and 3 only = the old two halves)
unsigned sFeTouched = 0;                 // front end: slots (by index) this frame wrote into
int sHeavy = 0;                          // front end: frames left in "big frames" mode (whole 1 MB slots, old timing)
unsigned sHeavyFrames = 0;
bool sDeep = false;
size_t sFeUsed[4] = { 0, 0, 0, 0 };         // front end: bytes written into each slot (this frame's slots only)
int sFeHalf = 0;                         // front end: the slot being filled
unsigned sFeMask = 0;                    // front end: the slots this frame has used
unsigned sSlotMask[4] = { 0, 0, 0, 0 };  // front end: slots used by frame n (index n & 3)
unsigned sFeSafe = 0;                    // front end: frames before this one are known to be finished on the GPU
unsigned sSpills = 0, sOpenWaits = 0;    // front end: frames that moved to another slot / waited for the GPU at the start
void (*sRtWaitBegun)(unsigned) = NULL;   // waits until the worker has begun frame n - 1 (the GPU has finished n - 2)
unsigned sFeFrame = 0;                   // front end: number of the frame being recorded
size_t sStaticMark = 0;                  // front end: static-arena use when this frame started
unsigned sResetReqFrame = 0;             // front end: frame in which the pending static reset was asked for
bool sFeBottom = false;                  // front end: between ctr_gpu_bottom_begin and _end
volatile bool sBottomFailed = false;     // worker: the bottom target could not be made (the front end stops asking)
u32 sWorkerTid = 0;
int sWHalf = 0;                          // worker: half of the frame being drawn
size_t sWUsed = 0, sWFlushed = 0;        // worker: bytes used in it (front end's part first), and flushed so far
size_t sBVFlushed = 0, sBIFlushed = 0;   // worker: batch buffers flushed so far this frame
gxCmdQueue_s* sQueue = NULL;             // citro3d's GX queue, to start the GPU before the frame is finished (kicks)
int sKickEvery = 0, sKickMax = 0;        // draws between kicks (0 = off), kicks a frame at most
// M57: also kick as soon as the GPU has run out of work, once this many draws are waiting (gfx.txt rtkickidle, 0 = off).
// The worker used to wait 5-7 ms at each frame start for the GPU to finish the last part of the frame before (M56 log:
// the GPU sat idle while the worker recorded, then had a big last part to draw). A kick costs a GSP call and a flush,
// so it happens only when the GPU is idle, and at most sKickMax times a frame (16 with this on).
int sKickIdleMin = 0;
unsigned sStatIdleKicks = 0;
int sDrawsSinceKick = 0, sKicksThisFrame = 0;
unsigned sStatKicks = 0, sStatFrames = 0;
u64 sStatWaitTk = 0, sStatWorkTk = 0, sStatBeginTk = 0;
}

// The citro3d context's first member is its GX command queue (citro3d source/internal.h, unchanged since 2017). Only
// used after a sanity check of what it points at (ctr_gpu_rt_enable).
extern "C" char __C3D_Context[];

struct GpuTexture {
	C3D_Tex tex;
	int w, h, pw, ph;
	size_t bytes;
	GPU_TEXCOLOR fmt;
	bool alive;
};

// ------------------------------------------------------------------------------------------
// arenas

static inline size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

void* ctr_gpu_alloc_static(size_t bytes)
{
	const size_t at = align_up(sStaticUsed, 16);
	if (!sStatic || sResetPending || at + bytes > sStaticSize) return NULL;
	sStaticUsed = at + bytes;
	return sStatic + at;
}

// A free stream slot for frame n with room for `bytes`, the smallest that fits; if there is none, waits until the GPU has
// finished frame n - 2 and looks again. -1 = none even then.
static int fe_pick_slot(unsigned n, size_t bytes)
{
	for (int pass = 0; pass < 2; ++pass) {
		unsigned busy = sFeMask;
		if (n >= 1 && n - 1 >= sFeSafe) busy |= sSlotMask[(n - 1) & 3];
		if (n >= 2 && n - 2 >= sFeSafe) busy |= sSlotMask[(n - 2) & 3];
		int best = -1;
		for (int i = 0; i < 4; ++i) {
			if (!(sSlotAllow & (1u << i)) || !sHalf[i] || (busy & sOcc[i]) || sSlotSize[i] < bytes) continue;
			if (sFeMask && (sFeMask | sOcc[i]) == 7u) continue;   // a frame never takes all of memory
			if (best < 0 || sSlotSize[i] < sSlotSize[best]) best = i;   // the smallest that fits (M60: the largest
			// took the whole second half when it was free, so the next frame never found a free slot and waited for
			// the GPU every frame since M58)
		}
		if (best >= 0 || pass == 1 || !sRtWaitBegun || n < 2 || sFeSafe >= n - 1) return best;
		if (!sFeMask) ++sOpenWaits;          // (at the start of a frame, after one that moved slots)
		sRtWaitBegun(n);                     // the worker has begun frame n - 1: the GPU has finished frame n - 2
		sFeSafe = n - 1;
	}
	return -1;
}

void* ctr_gpu_alloc_stream(size_t bytes)
{
	if (sRt) {                               // the front end's slot
		if (!sHalf[sFeHalf]) return NULL;
		size_t at = align_up(sFeUsed[sFeHalf], 16);
		if (at + bytes > sSlotSize[sFeHalf]) {
			const int s = fe_pick_slot(sFeFrame, bytes);
			if (s < 0) return NULL;
			sFeHalf = s; sFeMask |= sOcc[s]; sFeTouched |= 1u << s; sFeUsed[s] = 0; at = 0;
			++sSpills;
		}
		size_t& used = sFeUsed[sFeHalf];
		used = at + bytes;
		if (used > sStreamPeak) sStreamPeak = used;
		return sHalf[sFeHalf] + at;
	}
	const size_t at = align_up(sStreamUsed, 16);
	if (!sStream || at + bytes > sStreamSize) return NULL;
	sStreamUsed = at + bytes;
	if (sStreamUsed > sStreamPeak) sStreamPeak = sStreamUsed;
	return sStream + at;
}

// stream memory for the back end's own draws (the clear rectangle): with the render thread, behind the front end's data
// in the half of the frame the worker is drawing
static void* worker_alloc_stream(size_t bytes)
{
	if (!sRt) return ctr_gpu_alloc_stream(bytes);
	const size_t at = align_up(sWUsed, 16);
	if (!sHalf[sWHalf] || at + bytes > sSlotSize[sWHalf]) return NULL;
	sWUsed = at + bytes;
	return sHalf[sWHalf] + at;
}

// Data is flushed in bulk before the GPU runs (see ctr_gpu_frame_end), so there is nothing to do per object.
void ctr_gpu_flush_range(const void*, size_t) {}

// Deferred: draws recorded earlier in this frame may still point into the arena. The reset happens when the next frame
// begins (the GPU is idle then) and bumps the generation number so the caller can tell its cached geometry is gone.
// With the render thread the front end applies the reset itself, two frames later (ctr_gpu_rt_fe_open).
void ctr_gpu_static_reset(void)
{
	if (sRt && !sResetPending) sResetReqFrame = sFeFrame;
	sResetPending = true;
}

uint32_t ctr_gpu_static_generation(void) { return sStaticGen; }

size_t ctr_gpu_static_free(void) { return sResetPending ? 0 : sStaticSize - sStaticUsed; }
size_t ctr_gpu_static_size(void) { return sStaticSize; }
bool ctr_gpu_static_pending(void) { return sResetPending; }

// ------------------------------------------------------------------------------------------
// textures

static void build_morton(void)
{
	for (int y = 0; y < 8; ++y)
		for (int x = 0; x < 8; ++x)
			kMorton[y][x] = (uint8_t)((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3));
}

static int pot_at_least(int v, int lo)
{
	int p = lo;
	while (p < v) p <<= 1;
	return p;
}

// Swizzles rgba (0xAABBGGRR, w*h, top row first) into tex memory, upside down (the PICA samples t=0 at the last
// memory row). The padding rows end up at the start of memory, which is the t > h/ph area. Edge pixels are replicated.
static void swizzle_into(void* dst, GPU_TEXCOLOR fmt, const uint32_t* rgba, int w, int h, int pw, int ph)
{
	const int tilesX = pw >> 3, tilesY = ph >> 3;
	if (fmt == GPU_L8 || fmt == GPU_LA8) {
		// greys: luminance (the red channel; all three are equal), plus alpha for LA8 stored as bytes A, L
		const bool la = fmt == GPU_LA8;
		uint8_t* out = (uint8_t*)dst;
		const int bpp = la ? 2 : 1;
		for (int ty = 0; ty < tilesY; ++ty)
			for (int tx = 0; tx < tilesX; ++tx) {
				uint8_t* tile = out + (size_t)(ty * tilesX + tx) * 64 * bpp;
				for (int y = 0; y < 8; ++y) {
					int sy = ph - 1 - (ty * 8 + y); if (sy >= h) sy = h - 1;   // the PICA stores the bottom row first
					const uint32_t* row = rgba + (size_t)sy * w;
					for (int x = 0; x < 8; ++x) {
						int sx = tx * 8 + x; if (sx >= w) sx = w - 1;
						const uint32_t p = row[sx];
						uint8_t* d = tile + kMorton[y][x] * bpp;
						if (la) { d[0] = (uint8_t)(p >> 24); d[1] = (uint8_t)(p & 255); }
						else d[0] = (uint8_t)(p & 255);
					}
				}
			}
		return;
	}
	if (fmt == GPU_RGBA8) {
		uint32_t* out = (uint32_t*)dst;
		for (int ty = 0; ty < tilesY; ++ty)
			for (int tx = 0; tx < tilesX; ++tx) {
				uint32_t* tile = out + (size_t)(ty * tilesX + tx) * 64;
				for (int y = 0; y < 8; ++y) {
					int sy = ph - 1 - (ty * 8 + y); if (sy >= h) sy = h - 1;   // the PICA stores the bottom row first
					const uint32_t* row = rgba + (size_t)sy * w;
					for (int x = 0; x < 8; ++x) {
						int sx = tx * 8 + x; if (sx >= w) sx = w - 1;
						tile[kMorton[y][x]] = __builtin_bswap32(row[sx]);
					}
				}
			}
	} else { // GPU_RGB565 / GPU_RGBA5551 / GPU_RGBA4
		const bool a1 = fmt == GPU_RGBA5551, a4 = fmt == GPU_RGBA4;
		uint16_t* out = (uint16_t*)dst;
		for (int ty = 0; ty < tilesY; ++ty)
			for (int tx = 0; tx < tilesX; ++tx) {
				uint16_t* tile = out + (size_t)(ty * tilesX + tx) * 64;
				for (int y = 0; y < 8; ++y) {
					int sy = ph - 1 - (ty * 8 + y); if (sy >= h) sy = h - 1;   // the PICA stores the bottom row first
					const uint32_t* row = rgba + (size_t)sy * w;
					for (int x = 0; x < 8; ++x) {
						int sx = tx * 8 + x; if (sx >= w) sx = w - 1;
						const uint32_t p = row[sx];
						const uint32_t r = p & 255, g = (p >> 8) & 255, b = (p >> 16) & 255;
						tile[kMorton[y][x]] = a4 ? (uint16_t)(((r >> 4) << 12) | ((g >> 4) << 8) | ((b >> 4) << 4) | (p >> 28))
						                    : a1 ? (uint16_t)(((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | (p >> 31))
						                         : (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
					}
				}
			}
	}
}

// RGB565 for opaque colour textures (half the memory and bandwidth), RGBA5551 for cut-outs, RGBA8 for real alpha.
// Pure greys (the GameCube's I4/I8/IA4/IA8 textures: shadows, glows, fonts, masks) go to L8 / LA8: exact, with no
// green tint from a 5-6-5 split, and a quarter / half the memory of RGBA8.
static GPU_TEXCOLOR pick_format(const uint32_t* rgba, int n)
{
	bool opaque = true, grey = true, binary = true;
	for (int i = 0; i < n; ++i) {
		const uint32_t p = rgba[i], a = p >> 24;
		if (a != 255) { opaque = false; if (a != 0) binary = false; }
		if (grey && (((p >> 8) ^ p) & 255 || ((p >> 16) ^ p) & 255)) grey = false;
		if (!binary && !grey) break;      // RGBA8 whatever the rest holds
	}
	// (L8 / LA8 for greys were tried in M22 and are off again until they are checked on the console)
	if (opaque && !grey) return GPU_RGB565;
	if (binary) return GPU_RGBA5551;   // cut-out alpha (most GameCube CMPR textures): half the memory of RGBA8
	return GPU_RGBA8;
}

// The level below a texture: each texel is the alpha-weighted mean of a 2x2 block (so transparent texels add
// no dark fringe), with alpha lifted a little so thin strokes keep their weight at half size.
static uint32_t* half_level(const uint32_t* rgba, int w, int h, int pw, int ph)
{
	const int hw = pw / 2, hh = ph / 2;
	uint32_t* out = (uint32_t*)malloc((size_t)hw * hh * 4);
	if (!out) return NULL;
	static uint8_t lift[256];
	static bool liftInit = false;
	if (!liftInit) {
		for (int i = 0; i < 256; ++i) { const float f = powf(i / 255.f, 0.8f) * 255.f + 0.5f; lift[i] = (uint8_t)(f > 255.f ? 255.f : f); }
		liftInit = true;
	}
	for (int y = 0; y < hh; ++y)
		for (int x = 0; x < hw; ++x) {
			uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
			for (int dy = 0; dy < 2; ++dy)
				for (int dx = 0; dx < 2; ++dx) {
					int sx = x * 2 + dx, sy = y * 2 + dy;
					if (sx >= w) sx = w - 1;
					if (sy >= h) sy = h - 1;
					const uint32_t p = rgba[(size_t)sy * w + sx], a = p >> 24;
					sa += a; sr += (p & 255) * a; sg += ((p >> 8) & 255) * a; sb += ((p >> 16) & 255) * a;
				}
			uint32_t r = 0, g = 0, b = 0;
			if (sa) { r = sr / sa; g = sg / sa; b = sb / sa; }
			out[(size_t)y * hw + x] = r | (g << 8) | (b << 16) | ((uint32_t)lift[sa / 4] << 24);
		}
	return out;
}

static bool tex_fill(GpuTexture* t, const uint32_t* rgba, int w, int h, int forceFmt = -1, bool mip = false)
{
	const int pw = pot_at_least(w, 8), ph = pot_at_least(h, 8);
	if (pw > 1024 || ph > 1024) return false;
	const GPU_TEXCOLOR fmt = forceFmt >= 0 ? (GPU_TEXCOLOR)forceFmt : pick_format(rgba, w * h);
	size_t bytes = (size_t)pw * ph * (fmt == GPU_RGBA8 ? 4 : (fmt == GPU_L8 ? 1 : 2));
	if (mip) bytes += bytes / 4;
	if (linearSpaceFree() < bytes + 256 * 1024) return false;
	uint32_t* half = mip ? half_level(rgba, w, h, pw, ph) : NULL;
	if (mip && !half) { mip = false; bytes -= bytes / 5; }
	if (!C3D_TexInitWithParams(&t->tex, NULL, (C3D_TexInitParams){ (u16)pw, (u16)ph, (u8)(mip ? 1 : 0), fmt, GPU_TEX_2D, false })) {
		free(half);
		return false;
	}
	swizzle_into(t->tex.data, fmt, rgba, w, h, pw, ph);
	if (half) {
		swizzle_into(C3D_TexGetImagePtr(&t->tex, t->tex.data, 1, NULL), fmt, half, pw / 2, ph / 2, pw / 2, ph / 2);
		free(half);
	}
	C3D_TexFlush(&t->tex);
	C3D_TexSetFilter(&t->tex, GPU_LINEAR, GPU_LINEAR);
	if (mip) C3D_TexSetFilterMipmap(&t->tex, GPU_LINEAR);
	C3D_TexSetWrap(&t->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	t->w = w; t->h = h; t->pw = pw; t->ph = ph; t->fmt = fmt; t->bytes = bytes;
	return true;
}

static void defer_free(C3D_Tex& tex)
{
	if (sPendN == sPendCap) {
		const int nc = sPendCap ? sPendCap * 2 : 64;
		Pending* np = (Pending*)realloc(sPend, sizeof(Pending) * nc);
		if (!np) { C3D_TexDelete(&tex); return; } // cannot defer: free now (rare)
		sPend = np; sPendCap = nc;
	}
	sPend[sPendN++].tex = tex;
}

static size_t sVramTexBytesFreed = 0;
static unsigned sVramTexFreed = 0;
static void run_deferred_frees(void)
{
	for (int i = 0; i < sPendN; ++i) {
		C3D_Tex& t = sPend[i].tex;
		const u32 a = (u32)t.data;
		if (a >= OS_VRAM_VADDR && a < OS_VRAM_VADDR + OS_VRAM_SIZE) {   // (M74: a texture that had moved into VRAM)
			const size_t b = C3D_TexCalcTotalSize(t.size, t.maxLevel);
			sVramTexBytesFreed += b; ++sVramTexFreed;
		}
		C3D_TexDelete(&t);
	}
	sPendN = 0;
}

// ---- M74: textures move into VRAM ----
// Textures were all in linear (FCRAM) memory, where the heap also spills in Forest of Hope (linear free ~1.6 MB, so
// textures did not fit: drawn white), while ~4.5 MB of the 6 MB VRAM sat unused. A new texture is still made in linear
// memory by the front end; at the start of a later frame the worker copies it into VRAM with the GPU's copy engine
// (queued in front of the frame's draws, so they see the finished copy) and frees the linear copy once the GPU is done
// with that frame. The GPU also reads textures faster from VRAM. One texture a frame. gfx.txt vramtex=0 = off.
static int sVramTexOn = 0;
static LightLock sPromLock = 1;
enum { PROM_CAP = 1024, VRAM_KEEP = 192 * 1024, PROM_MIN_BYTES = 8 * 1024 };
static GpuTexture* sProm[PROM_CAP];
static unsigned sPromHead = 0, sPromTail = 0;     // ring: [head, tail)
static unsigned sVramTexN = 0, sVramPromoted = 0, sVramNoRoom = 0;
static size_t sVramTexBytes = 0;
static inline bool is_vram(const void* p) { const u32 a = (u32)p; return a >= OS_VRAM_VADDR && a < OS_VRAM_VADDR + OS_VRAM_SIZE; }
static inline u32 tex_total_size(const C3D_Tex& t) { return C3D_TexCalcTotalSize(t.size, t.maxLevel); }

// front end: a new texture may move to VRAM later
static void prom_push(GpuTexture* t)
{
	if (sVramTexOn != 1 || !t || t->bytes < PROM_MIN_BYTES) return;
	LightLock_Lock(&sPromLock);
	if (sPromTail - sPromHead < PROM_CAP) sProm[sPromTail++ % PROM_CAP] = t;
	LightLock_Unlock(&sPromLock);
}

// worker (or main thread without the render thread): the texture is being freed
static void prom_forget(GpuTexture* t)
{
	if (sVramTexOn != 1) return;
	LightLock_Lock(&sPromLock);
	for (unsigned i = sPromHead; i != sPromTail; ++i) if (sProm[i % PROM_CAP] == t) sProm[i % PROM_CAP] = NULL;
	LightLock_Unlock(&sPromLock);
}

static void tex_swap_storage(GpuTexture* t, const GpuTexture& n);
// worker, right after C3D_FrameBegin (nothing of this frame queued yet): at most one texture into VRAM
static void prom_run(void)
{
	if (sVramTexOn != 1 || !sBottomTried) return;   // (the bottom screen's target is made in VRAM first)
	GpuTexture* t = NULL;
	LightLock_Lock(&sPromLock);
	while (!t && sPromHead != sPromTail) t = sProm[sPromHead++ % PROM_CAP];
	LightLock_Unlock(&sPromLock);
	if (!t || !t->alive || !t->tex.data || is_vram(t->tex.data)) return;
	const u32 sz = tex_total_size(t->tex);
	if (!sz || vramSpaceFree() < sz + VRAM_KEEP) { ++sVramNoRoom; return; }
	void* v = vramAlloc(sz);
	if (!v) { ++sVramNoRoom; return; }
	// queued: the copy engine runs after everything queued so far and before this frame's draws
	C3D_SyncTextureCopy((u32*)t->tex.data, 0, (u32*)v, 0, sz, 8);
	GpuTexture n = *t;
	n.tex.data = v;
	tex_swap_storage(t, n);                  // the linear copy is freed at the next frame's start (GPU done by then)
	++sTexEpoch;
	sRawNeedC3d = true;
	sKicksThisFrame += 2;                    // the copy and its split take places in the GX queue
	++sVramPromoted;
	sVramTexBytes += sz; ++sVramTexN;
}

// texture statistics: textures are made on the front end and freed on the worker when the render thread runs
static inline void tex_stat(long bytes, int count)
{
	__atomic_add_fetch(&sTexBytes, (size_t)bytes, __ATOMIC_RELAXED);
	__atomic_add_fetch(&sTexCount, count, __ATOMIC_RELAXED);
}

GpuTexture* ctr_gpu_tex_create(const uint32_t* rgba, int w, int h)
{
	if (!sOk || w <= 0 || h <= 0) return NULL;
	GpuTexture* t = (GpuTexture*)calloc(1, sizeof(GpuTexture));
	if (!t) return NULL;
	if (!tex_fill(t, rgba, w, h)) { free(t); return NULL; }
	t->alive = true;
	tex_stat((long)t->bytes, 1);
	prom_push(t);
	return t;
}

// A texture whose pixels have only 4 bits per channel (decoded from a GameCube IA4/I4 image): stored as RGBA4,
// exact, at half the memory of RGBA8. Used for the game's font sheet at full size.
GpuTexture* ctr_gpu_tex_create_4bit(const uint32_t* rgba, int w, int h)
{
	if (!sOk || w <= 0 || h <= 0) return NULL;
	GpuTexture* t = (GpuTexture*)calloc(1, sizeof(GpuTexture));
	if (!t) return NULL;
	if (!tex_fill(t, rgba, w, h, GPU_RGBA4, true) && !tex_fill(t, rgba, w, h, GPU_RGBA4)) { free(t); return NULL; }
	t->alive = true;
	tex_stat((long)t->bytes, 1);
	prom_push(t);
	return t;
}

// swaps new storage into t (the old pixels are freed once the GPU is done with them)
static void tex_swap_storage(GpuTexture* t, const GpuTexture& n)
{
	defer_free(t->tex);
	tex_stat((long)n.bytes - (long)t->bytes, 0);
	t->tex = n.tex; t->w = n.w; t->h = n.h; t->pw = n.pw; t->ph = n.ph; t->fmt = n.fmt; t->bytes = n.bytes;
	for (int u = 0; u < GPU_NUNIT; ++u) if (sBound[u] == t) { sBound[u] = NULL; sBoundWrapS[u] = 255; } // force a re-bind
}

static_assert(sizeof(GpuTexture) <= sizeof(GpuTexUpdate), "GpuTexUpdate holds a GpuTexture");

void ctr_gpu_tex_update(GpuTexture* t, const uint32_t* rgba, int w, int h)
{
	if (sRt && !ctr_gpu_rt_on_worker()) {
		// render thread: the new pixels are made here, the swap happens on the worker at this point of the frame
		if (!t) return;
		GpuTexUpdate u; memset(&u, 0, sizeof(u));
		GpuTexture* n = (GpuTexture*)u.opaque;
		if (!tex_fill(n, rgba, w, h)) { ctr_rt_emit_tex_update(t, u); return; }   // n->alive false: only the side effects
		n->alive = true;
		ctr_rt_emit_tex_update(t, u);
		return;
	}
	batch_flush();
	++sTexEpoch;
	if (!t) return;
	// New storage every time: draws recorded earlier in this frame still point at the old pixels.
	GpuTexture n; memset(&n, 0, sizeof(n));
	if (!tex_fill(&n, rgba, w, h)) return;
	tex_swap_storage(t, n);
}

// worker: the render thread's half of ctr_gpu_tex_update
void ctr_gpu_tex_apply_update(GpuTexture* t, const GpuTexUpdate& u)
{
	batch_flush();
	++sTexEpoch;
	const GpuTexture* n = (const GpuTexture*)u.opaque;
	if (!t || !n->alive) return;
	tex_swap_storage(t, *n);
}

void ctr_gpu_tex_free(GpuTexture* t)
{
	if (!t) return;
	if (sRt && !ctr_gpu_rt_on_worker()) { ctr_rt_emit_tex_free(t); return; }   // freed when the worker gets there
	prom_forget(t);
	batch_flush();
	if (t->alive) { defer_free(t->tex); tex_stat(-(long)t->bytes, -1); }
	for (int u = 0; u < GPU_NUNIT; ++u) if (sBound[u] == t) { sBound[u] = u > 0 ? sDummy : NULL; C3D_TexBind(u, sBound[u] ? &sBound[u]->tex : NULL); }
	free(t);
}

void ctr_gpu_tex_size(const GpuTexture* t, int* potW, int* potH, int* w, int* h)
{
	if (potW) *potW = t ? t->pw : 8;
	if (potH) *potH = t ? t->ph : 8;
	if (w) *w = t ? t->w : 8;
	if (h) *h = t ? t->h : 8;
}

size_t ctr_gpu_tex_bytes(const GpuTexture* t) { return t ? t->bytes : 0; }

// ------------------------------------------------------------------------------------------
// life cycle

int gCtrMaxLights = 1;
static bool lookup_uniforms(void)
{
	{ const int n = ctr_cfg_int("lights", 1);   /* M69: 1 again (M68 log: 4 lights cost Forest ~3 fps and the bulborbs stayed white, so they were not the cause) */ gCtrMaxLights = n < 1 ? 1 : n > 4 ? 4 : n; printf("[gpu] lights per draw: at most %d\n", gCtrMaxLights); }
	shaderInstance_s* si = sProg.vertexShader;
	struct { const char* name; int* dst; } tab[] = {
		{ "proj", &U.proj }, { "pal", &U.pal }, { "lpos", &U.lpos }, { "ldir", &U.ldir }, { "lcol", &U.lcol },
		{ "lata", &U.lata }, { "latk", &U.latk }, { "ambc", &U.ambc }, { "matc", &U.matc }, { "diffsel", &U.diffsel },
		{ "tgr", &U.tgr }, { "tgb", &U.tgb }, { "chanLit", &U.chanLit }, { "matVtx", &U.matVtx },
		{ "aMatVtx", &U.aMatVtx }, { "ambVtx", &U.ambVtx }, { "lon0", &U.lon[0] }, { "lon1", &U.lon[1] },
		{ "lon2", &U.lon[2] }, { "lon3", &U.lon[3] },
	};
	for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); ++i) {
		const int loc = shaderInstanceGetUniformLocation(si, tab[i].name);
		if (loc < 0) { printf("[gpu] shader uniform '%s' not found\n", tab[i].name); return false; }
		*tab[i].dst = loc;
	}
	return true;
}

// HOME menu / sleep: the render thread (when on) must be between frames while citro3d's own hook waits for the GPU, and
// must not start again before citro3d has restored its state. citro3d hooks itself in C3D_Init; hooks run newest first,
// so one hook made before C3D_Init runs after citro3d's (resume) and one made later runs before it (suspend).
static void (*sRtAptFn)(int) = NULL;
static aptHookCookie sAptAfterC3d, sAptBeforeC3d;
static bool sAptBeforeHooked = false;
static void apt_after_c3d(APT_HookType t, void*)
{
	if (sRtAptFn && (t == APTHOOK_ONRESTORE || t == APTHOOK_ONWAKEUP)) sRtAptFn((int)t);
}
static void apt_before_c3d(APT_HookType t, void*)
{
	// suspend / sleep: pause the worker between frames. Exit: mark it dead, so the game's last frames do not wait for it
	// (closing from the HOME menu comes right after a suspend, with the GPU already given up).
	if (sRtAptFn && (t == APTHOOK_ONSUSPEND || t == APTHOOK_ONSLEEP || t == APTHOOK_ONEXIT)) sRtAptFn((int)t);
}
void ctr_gpu_set_apt_callback(void (*fn)(int type))
{
	if (!sAptBeforeHooked) { aptHook(&sAptBeforeC3d, apt_before_c3d, NULL); sAptBeforeHooked = true; }
	sRtAptFn = fn;
}

static bool probe_run_raw(void);
static bool probe_early_deny(void);
static void probe_gamepath(void);
static void probe_teardown(void);

bool ctr_gpu_init(void)
{
	if (sOk) return true;
	if (probe_early_deny()) return false;     // a GPU check froze before: do not even start citro3d
	build_morton();

	svcGetThreadId(&sMainThreadId, CUR_THREAD_HANDLE);
	{
		static bool hooked = false;              // (does nothing unless the render thread is switched on)
		if (!hooked) { aptHook(&sAptAfterC3d, apt_after_c3d, NULL); hooked = true; }
	}
	if (!C3D_Init(CMDBUF_BYTES)) { printf("[gpu] C3D_Init failed\n"); return false; }
	sVramTexOn = ctr_cfg_int("vramtex", 1) == 1 ? 1 : 0;
	sTarget = C3D_RenderTargetCreate(TARGET_W, TARGET_H, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
	if (!sTarget) { printf("[gpu] render target failed\n"); C3D_Fini(); return false; }
	const u32 xfer = GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
	                 GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) |
	                 GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
	C3D_RenderTargetSetOutput(sTarget, GFX_TOP, GFX_LEFT, xfer);

	sDvlb = DVLB_ParseFile((u32*)gGxVsShbin, (u32)gGxVsShbinSize);
	if (!sDvlb) { printf("[gpu] shader parse failed\n"); return false; }
	shaderProgramInit(&sProg);
	shaderProgramSetVsh(&sProg, &sDvlb->DVLE[0]);
	C3D_BindProgram(&sProg);
	if (!lookup_uniforms()) return false;

	AttrInfo_Init(&sAttr);
	AttrInfo_AddLoader(&sAttr, 0, GPU_FLOAT, 3);          // position
	AttrInfo_AddLoader(&sAttr, 1, GPU_FLOAT, 3);          // normal
	AttrInfo_AddLoader(&sAttr, 2, GPU_UNSIGNED_BYTE, 4);  // colour 0
	AttrInfo_AddLoader(&sAttr, 3, GPU_FLOAT, 1);          // palette row
	AttrInfo_AddLoader(&sAttr, 4, GPU_FLOAT, 2);          // texcoord 0
	AttrInfo_AddLoader(&sAttr, 5, GPU_FLOAT, 2);          // texcoord 1
	AttrInfo_AddLoader(&sAttr, 6, GPU_FLOAT, 2);          // texcoord 2
	C3D_SetAttrInfo(&sAttr);

	C3D_DepthMap(true, -1.0f, 0.0f);
	C3D_FragOpMode(GPU_FRAGOPMODE_GL);
	C3D_EarlyDepthTest(false, GPU_EARLYDEPTH_GREATER, 0);

	// Is this GPU / shader combination safe?  (see the probe at the end of this file)
	if (!probe_run_raw()) { probe_teardown(); return false; }

	// Arenas: a share of whatever linear memory is left, textures get the rest.
	const size_t freeNow = linearSpaceFree();
	sStreamSize = 1u << 20;     // per-frame vertex data (peaks seen: ~240 KB)
	sStaticSize = freeNow * 45 / 100;
	// display-list cache; the rest goes to textures. M62: up to 8 MB (was 4): Forest of Hope did not fit in 4 MB, so
	// hundreds of its lists were recorded again every frame (5-8 fps, 60 ms a frame of recording)
	{ const size_t cap = (size_t)(ctr_cfg_int("staticmb", 8) > 2 ? ctr_cfg_int("staticmb", 8) : 8) << 20; if (sStaticSize > cap) sStaticSize = cap; }
	if (sStaticSize < (3u << 20)) sStaticSize = 3u << 20;
	sStatic = (uint8_t*)linearAlloc(sStaticSize);
	sStream = (uint8_t*)linearAlloc(sStreamSize);
	if (!sStatic || !sStream) { printf("[gpu] arena alloc failed (free %lu KB)\n", (unsigned long)(freeNow / 1024)); return false; }
	printf("[gpu] ready: linear free %lu KB -> static arena %lu KB, stream %lu KB, texture room %lu KB\n",
	       (unsigned long)(freeNow / 1024), (unsigned long)(sStaticSize / 1024), (unsigned long)(sStreamSize / 1024),
	       (unsigned long)(linearSpaceFree() / 1024));

	sBV = (uint8_t*)linearAlloc(BATCH_VBUF);
	sBI = (uint8_t*)linearAlloc(BATCH_IBUF);
	if (!sBV || !sBI) { printf("[gpu] no memory for draw batching (off)\n"); if (sBV) linearFree(sBV); if (sBI) linearFree(sBI); sBV = sBI = NULL; }

	memset(sBound, 0, sizeof(sBound));
	sOk = true;
	{
		static uint32_t white[64];
		for (int i = 0; i < 64; ++i) white[i] = 0xFFFFFFFFu;
		sDummy = ctr_gpu_tex_create(white, 8, 8);
		if (!sDummy) { printf("[gpu] dummy texture failed\n"); sOk = false; return false; }
	}
	probe_gamepath();
	return true;
}

bool ctr_gpu_active(void) { return sOk; }

void ctr_gpu_set_clear(bool doClear, uint32_t rgba)
{
	sClearPending = doClear;
	if (doClear) sClearRgba = rgba;
}

// ------------------------------------------------------------------------------------------
// uniforms (only changed registers are sent)

static void set_fv(int id, float x, float y, float z, float w)
{
	float* sh = sUniShadow[id];
	if (sUniKnown[id] && sh[0] == x && sh[1] == y && sh[2] == z && sh[3] == w) return;
	sh[0] = x; sh[1] = y; sh[2] = z; sh[3] = w; sUniKnown[id] = true;
	C3D_FVUnifSet(GPU_VERTEX_SHADER, id, x, y, z, w);
}

static void set_bool(int idx, int loc, bool v)
{
	const uint8_t bit = (uint8_t)(1u << idx);
	if ((sBoolKnown & bit) && (((sBoolVal & bit) != 0) == v)) return;
	C3D_BoolUnifSet(GPU_VERTEX_SHADER, loc, v);
	sBoolKnown |= bit;
	if (v) sBoolVal |= bit; else sBoolVal &= (uint8_t)~bit;
}

static void forget_uniforms(void)
{
	memset(sUniKnown, 0, sizeof(sUniKnown));
	sBoolKnown = 0;
}

// ------------------------------------------------------------------------------------------
// state mapping

static int map_depth_func(int gx)
{
	// GX: 0 never 1 less 2 equal 3 lequal 4 greater 5 nequal 6 gequal 7 always.
	// The depth map is inverted (near = large), so the order flips.
	switch (gx) {
	case 0: return GPU_NEVER;
	case 1: return GPU_GREATER;
	case 2: return GPU_EQUAL;
	case 3: return GPU_GEQUAL;
	case 4: return GPU_LESS;
	case 5: return GPU_NOTEQUAL;
	case 6: return GPU_LEQUAL;
	default: return GPU_ALWAYS;
	}
}

static int map_factor(int gx, bool isSrc, bool alphaEq)
{
	int f;
	switch (gx) {
	case 0: f = GPU_ZERO; break;
	case 1: f = GPU_ONE; break;
	case 2: f = isSrc ? GPU_DST_COLOR : GPU_SRC_COLOR; break;
	case 3: f = isSrc ? GPU_ONE_MINUS_DST_COLOR : GPU_ONE_MINUS_SRC_COLOR; break;
	case 4: f = GPU_SRC_ALPHA; break;
	case 5: f = GPU_ONE_MINUS_SRC_ALPHA; break;
	case 6: f = GPU_DST_ALPHA; break;
	default: f = GPU_ONE_MINUS_DST_ALPHA; break;
	}
	if (alphaEq) {
		if (f == GPU_SRC_COLOR) f = GPU_SRC_ALPHA;
		else if (f == GPU_ONE_MINUS_SRC_COLOR) f = GPU_ONE_MINUS_SRC_ALPHA;
		else if (f == GPU_DST_COLOR) f = GPU_DST_ALPHA;
		else if (f == GPU_ONE_MINUS_DST_COLOR) f = GPU_ONE_MINUS_DST_ALPHA;
	}
	return f;
}

static GPU_TEXTURE_WRAP_PARAM map_wrap(int gx, bool potDim)
{
	if (!potDim) return GPU_CLAMP_TO_EDGE;       // padding would show up when repeating
	return gx == 1 ? GPU_REPEAT : (gx == 2 ? GPU_MIRRORED_REPEAT : GPU_CLAMP_TO_EDGE);
}

// ---- depth and fog ----
// Depth is W-buffered: the stored value is linear in distance (the GX projection's clip z is -n at the near plane and
// 0 at the far plane, scaled to 1..0). That keeps the "near = large" order the depth functions expect, and it is what
// makes the fog table usable: the PICA looks fog up by stored depth in 128 steps, and with ordinary z/w depth nearly
// the whole view would land in the first step. Orthographic draws have w = 1, so for them nothing changes.
static bool proj_is_persp(const float* p) { return p[14] == -1.f && p[15] == 0.f; }
static bool proj_near_far(const float* p, float& n, float& f)
{
	const float A = p[10], B = p[11];
	if (!proj_is_persp(p) || A == 0.f || A == 1.f) return false;
	n = B / (A - 1.f); f = B / A;
	return n > 1e-5f && f > n;
}

static const bool kFogEnabled = false;
static C3D_FogLut sFogLut;
static float sFogKey[4];
static bool sFogKeyValid = false;

static void apply_depth_fog(const GpuState& s)
{
	float n = 0.f, f = 0.f;
	const bool persp = proj_near_far(s.proj, n, f);
	// M22 tried W-buffered depth here so the fog table would be usable; on the console that made the fog cover the
	// whole ground (blue-grey) and textures shimmer, so depth is the plain Z buffer again and fog stays off.
	C3D_DepthMap(true, -1.f, 0.f);
	if (!kFogEnabled || !s.fogOn || !persp || s.fogEnd == s.fogStart) {
		C3D_FogGasMode(GPU_NO_FOG, GPU_PLAIN_DENSITY, false);
		return;
	}
	const float key[4] = { s.fogStart, s.fogEnd, n, f };
	if (!sFogKeyValid || memcmp(key, sFogKey, sizeof(key)) != 0) {
		// entry i covers stored depth i/128, i.e. distance f - (i/128)(f - n); the value is how much of the surface
		// colour survives (1 - fog amount), with the step to the next entry for interpolation
		float vis[129];
		for (int i = 0; i <= 128; ++i) {
			const float dist = f - (i / 128.f) * (f - n);
			float x = (dist - s.fogStart) / (s.fogEnd - s.fogStart);
			x = x < 0.f ? 0.f : (x > 1.f ? 1.f : x);
			vis[i] = 1.f - x;
		}
		float data[256];
		for (int i = 0; i < 128; ++i) { data[i] = vis[i]; data[128 + i] = vis[i + 1] - vis[i]; }
		FogLut_FromArray(&sFogLut, data);
		memcpy(sFogKey, key, sizeof(key));
		sFogKeyValid = true;
	}
	C3D_FogLutBind(&sFogLut);
	C3D_FogColor(s.fogColor);
	C3D_FogGasMode(GPU_FOG, GPU_PLAIN_DENSITY, false);
}

static void apply_fixed_state(const GpuState& s, bool first)
{
	const GpuState& o = sLast;
	if (first || memcmp(&s.proj[8], &o.proj[8], 8 * sizeof(float)) != 0 || s.fogOn != o.fogOn || s.fogStart != o.fogStart ||
	    s.fogEnd != o.fogEnd || s.fogColor != o.fogColor)
		apply_depth_fog(s);
	// viewport (logical 400x240 screen pixels -> target pixels: x' = 240 - y, y' = 400 - x)
	const bool vpChanged = first || s.vpX != o.vpX || s.vpY != o.vpY || s.vpW != o.vpW || s.vpH != o.vpH;
	const bool scChanged = vpChanged || s.scEn != o.scEn || s.scL != o.scL || s.scT != o.scT || s.scR != o.scR || s.scB != o.scB;
	if (vpChanged) {
		int w = s.vpW > 0 ? s.vpW : 1, h = s.vpH > 0 ? s.vpH : 1;
		C3D_SetViewport((u32)(sTW - (s.vpY + h)), (u32)(sTH - (s.vpX + w)), (u32)h, (u32)w);
	}
	if (scChanged) {
		if (s.scEn) {
			int L = s.scL < 0 ? 0 : s.scL, T = s.scT < 0 ? 0 : s.scT;
			int R = s.scR > sSW ? sSW : s.scR, B = s.scB > sSH ? sSH : s.scB;
			if (R <= L || B <= T) { L = 0; T = 0; R = 1; B = 1; }
			C3D_SetScissor(GPU_SCISSOR_NORMAL, (u32)(sTW - B), (u32)(sTH - R), (u32)(sTW - T), (u32)(sTH - L));
		} else {
			C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
		}
	}

	if (first || s.cull != o.cull) {
		// GX: 1 = cull front (clockwise on screen), 2 = cull back (counter-clockwise on screen)
		C3D_CullFace(s.cull == 1 ? GPU_CULL_BACK_CCW : (s.cull == 2 ? GPU_CULL_FRONT_CCW : GPU_CULL_NONE));
	}
	if (first || s.zEn != o.zEn || s.zFunc != o.zFunc || s.zWrite != o.zWrite || s.colMask != o.colMask) {
		const int func = s.zEn ? map_depth_func(s.zFunc) : GPU_ALWAYS;
		const int mask = (s.colMask & GPU_WRITE_COLOR) | ((s.zEn && s.zWrite) ? GPU_WRITE_DEPTH : 0);
		C3D_DepthTest(true, (GPU_TESTFUNC)func, (GPU_WRITEMASK)mask);
	}
	if (first || s.blendKind != o.blendKind || s.bsrc != o.bsrc || s.bdst != o.bdst) {
		if (s.blendKind == 0) {
			C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
		} else {
			const GPU_BLENDEQUATION eq = s.blendKind == 2 ? GPU_BLEND_REVERSE_SUBTRACT : GPU_BLEND_ADD;
			C3D_AlphaBlend(eq, eq,
			               (GPU_BLENDFACTOR)map_factor(s.bsrc, true, false), (GPU_BLENDFACTOR)map_factor(s.bdst, false, false),
			               (GPU_BLENDFACTOR)map_factor(s.bsrc, true, true), (GPU_BLENDFACTOR)map_factor(s.bdst, false, true));
		}
	}
	if (first || s.atEn != o.atEn || s.atFunc != o.atFunc || s.atRef != o.atRef) {
		C3D_AlphaTest(s.atEn != 0, (GPU_TESTFUNC)s.atFunc, s.atRef);
	}
}

static void apply_tev(const GpuTev& t)
{
	for (int i = 0; i < GPU_NSTAGE; ++i) {
		PicaStage ps;
		if (i < t.nstage) ps = t.st[i];
		else {
			memset(&ps, 0, sizeof(ps));
			ps.srcRgb = ps.srcAlpha = (uint16_t)GPU_TEVSOURCES(GPU_PREVIOUS, 0, 0);
			ps.funcRgb = ps.funcAlpha = GPU_REPLACE;
			ps.color = 0xFFFFFFFFu;
		}
		if (sStageValid && memcmp(&ps, &sLastStage[i], sizeof(ps)) == 0) continue;
		sLastStage[i] = ps;
		C3D_TexEnv* env = C3D_GetTexEnv(i);
		env->srcRgb = ps.srcRgb; env->srcAlpha = ps.srcAlpha;
		env->opRgb = ps.opRgb; env->opAlpha = ps.opAlpha;
		env->funcRgb = ps.funcRgb; env->funcAlpha = ps.funcAlpha;
		env->scaleRgb = ps.scaleRgb; env->scaleAlpha = ps.scaleAlpha;
		env->color = ps.color;
		C3D_DirtyTexEnv(env);
	}
	// M82: stages whose output the combiner buffer keeps (GX TEV registers, see ctr_gpu_tev.cpp)
	static uint8_t sLastBuf = 0xFF;
	if (!sStageValid || t.bufMask != sLastBuf) {
		C3D_TexEnvBufUpdate(C3D_RGB, t.bufMask);
		C3D_TexEnvBufUpdate(C3D_Alpha, 0);
		sLastBuf = t.bufMask;
	}
	sStageValid = true;
}

// citro3d cannot unbind units 1 and 2 (C3D_TexBind dereferences the pointer), so a tiny dummy texture is parked there.
static void bind_unit(int u, GpuTexture* t)
{
	if (!t && u > 0 && sBound[u]) t = sDummy;
	if (!t && u > 0) { sBound[u] = NULL; return; }   // never used so far: still disabled
	sBound[u] = t;
	C3D_TexBind(u, t ? &t->tex : NULL);
}

static void apply_textures(const GpuState& s)
{
	for (int u = 0; u < GPU_NUNIT; ++u) {
		GpuTexture* t = s.tex[u];
		const bool potW = t && t->w == t->pw, potH = t && t->h == t->ph;
		const uint8_t ws = (uint8_t)map_wrap(s.wrapS[u], potW), wt = (uint8_t)map_wrap(s.wrapT[u], potH);
		GpuTexture* want = t;
		// a texture that is missing (did not fit) samples plain white instead of black: no black holes in the ground
		if (!want && sDummy && (s.tev.unitMap[u] >= 0 || (u > 0 && sBound[u]))) want = sDummy;
		if (want == sBound[u] && (!t || (ws == sBoundWrapS[u] && wt == sBoundWrapT[u]))) continue;
		if (t) {
			sBoundWrapS[u] = ws; sBoundWrapT[u] = wt;
			C3D_TexSetWrap(&t->tex, (GPU_TEXTURE_WRAP_PARAM)ws, (GPU_TEXTURE_WRAP_PARAM)wt);
		}
		bind_unit(u, want);
	}
}

static void apply_uniforms(const GpuState& s, const GpuPalette& pal)
{
	static GpuUniforms u;
	// fast path: only the matrices changed since the last draw (the common case inside a model)
	static GpuState lastU;
	static bool lastUValid = false;
	static unsigned lastEpoch = 0;
	if (lastUValid && lastEpoch == sTexEpoch && sUniKnown[U.proj] && memcmp(s.proj, lastU.proj, sizeof(s.proj)) == 0 && memcmp(&s.chan, &lastU.chan, sizeof(s.chan)) == 0 &&
	    memcmp(s.tg, lastU.tg, sizeof(s.tg)) == 0 && memcmp(s.tex, lastU.tex, sizeof(s.tex)) == 0) {
		for (int m = 0; m < pal.n; ++m) {
			const float* r = pal.m[m];
			set_fv(U.pal + m * 3 + 0, r[0], r[1], r[2], r[3]);
			set_fv(U.pal + m * 3 + 1, r[4], r[5], r[6], r[7]);
			set_fv(U.pal + m * 3 + 2, r[8], r[9], r[10], r[11]);
		}
		return;
	}
	memcpy(lastU.proj, s.proj, sizeof(s.proj)); lastU.chan = s.chan;
	memcpy(lastU.tg, s.tg, sizeof(s.tg)); memcpy(lastU.tex, s.tex, sizeof(s.tex));
	lastUValid = true; lastEpoch = sTexEpoch;
	gpu_pack_uniforms(s, pal, u);
	for (int i = 0; i < 4; ++i) set_fv(U.proj + i, u.proj[i][0], u.proj[i][1], u.proj[i][2], u.proj[i][3]);
	for (int i = 0; i < u.npal * 3; ++i) set_fv(U.pal + i, u.pal[i][0], u.pal[i][1], u.pal[i][2], u.pal[i][3]);
	set_bool(0, U.chanLit, u.lit);
	set_bool(1, U.matVtx, u.matVtx);
	set_bool(2, U.aMatVtx, u.aMatVtx);
	set_bool(3, U.ambVtx, u.ambVtx);
	set_fv(U.matc, u.matc[0], u.matc[1], u.matc[2], u.matc[3]);
	set_fv(U.ambc, u.ambc[0], u.ambc[1], u.ambc[2], u.ambc[3]);
	set_fv(U.diffsel, u.diffsel[0], u.diffsel[1], u.diffsel[2], u.diffsel[3]);
	for (int k = 0; k < GPU_NLIGHT; ++k) {
		set_bool(4 + k, U.lon[k], u.lon[k]);
		if (!u.lon[k]) continue;
		set_fv(U.lpos + k, u.lpos[k][0], u.lpos[k][1], u.lpos[k][2], u.lpos[k][3]);
		set_fv(U.ldir + k, u.ldir[k][0], u.ldir[k][1], u.ldir[k][2], u.ldir[k][3]);
		set_fv(U.lcol + k, u.lcol[k][0], u.lcol[k][1], u.lcol[k][2], u.lcol[k][3]);
		set_fv(U.lata + k, u.lata[k][0], u.lata[k][1], u.lata[k][2], u.lata[k][3]);
		set_fv(U.latk + k, u.latk[k][0], u.latk[k][1], u.latk[k][2], u.latk[k][3]);
	}
	for (int t = 0; t < GPU_NUNIT * 3; ++t) set_fv(U.tgr + t, u.tgr[t][0], u.tgr[t][1], u.tgr[t][2], u.tgr[t][3]);
	for (int t = 0; t < GPU_NUNIT; ++t) set_fv(U.tgb + t, u.tgb[t][0], u.tgb[t][1], u.tgb[t][2], u.tgb[t][3]);
}

// ------------------------------------------------------------------------------------------
// frames

static void draw_rect(int x0, int y0, int x1, int y1, uint32_t rgba);

static u64 sWaitTk = 0;
static unsigned sWaitFrames = 0;
static u64 sEndTk = 0, sBeginTk = 0, sPreTk = 0, sDrawTk = 0;   // frame phases: before the first draw / drawing

static void begin_frame(void)
{
	if (sInFrame) return;
	const bool logIt = sFrames < 4 || (sFrames % 300) == 0 || sLogBudget > 0;
	if (sLogBudget > 0) --sLogBudget;
	sLogThis = logIt;
	const u64 t0 = osGetTime();
	if (logIt) { CTR_TRACE("gpu: FrameBegin #%u", sFrames); printf("[gpu] frame %u: begin\n", sFrames); fflush(stdout); }
	const u64 wt0 = svcGetSystemTick();
	C3D_FrameBegin(0);                       // waits until the GPU has finished the previous frame
	sBeginTk = svcGetSystemTick();
	sWaitTk += sBeginTk - wt0; ++sWaitFrames;
	if (sEndTk) sPreTk += wt0 - sEndTk;
	{
		const u64 waited = osGetTime() - t0;
		if (waited > 100 || logIt) { printf("[gpu] frame %u: waited %u ms for the GPU\n", sFrames, (unsigned)waited); fflush(stdout); }
	}
	ctr_shot_maybe(sFrames);                 // the GPU is idle here: safe to read the screen
	sFrameDraws = sFrameTris = sFrameDrops = 0;
	run_deferred_frees();
	prom_run();
	sBVUsed = sBIUsed = 0;
	if (!sRt) {                              // (render thread: the front end looks after both arenas)
		sStreamUsed = 0;
		if (sResetPending) { sStaticUsed = 0; sStaticFlushed = 0; ++sStaticGen; sResetPending = false; sLastVtxBase = NULL; }
	}
	sInFrame = true;

	const bool clearNow = sClearPending;
	if (clearNow) C3D_RenderTargetClear(sTarget, C3D_CLEAR_ALL, sHwClear, 0);
	C3D_FrameDrawOn(sTarget);

	sLastValid = false; sStageValid = false; sLastVtxBase = NULL;
	forget_uniforms();
	if (clearNow && (sClearRgba >> 8) != 0) draw_rect(0, 0, 400, 240, sClearRgba);   // the target was cleared to black
	sClearPending = false;
}

void ctr_gpu_frame_begin(void) { if (sOk && !sRt) begin_frame(); }

// Flat-coloured rectangle in logical screen pixels (used for the clear colour and the black side bars).
static void draw_rect(int x0, int y0, int x1, int y1, uint32_t rgba)
{
	GpuVtx* v = (GpuVtx*)worker_alloc_stream(sizeof(GpuVtx) * 4);
	uint16_t* ix = (uint16_t*)worker_alloc_stream(sizeof(uint16_t) * 6);
	if (!v || !ix) return;
	memset(v, 0, sizeof(GpuVtx) * 4);
	const float X0 = (float)x0 / SCREEN_W * 2.0f - 1.0f, X1 = (float)x1 / SCREEN_W * 2.0f - 1.0f;
	const float Y0 = 1.0f - (float)y0 / SCREEN_H * 2.0f, Y1 = 1.0f - (float)y1 / SCREEN_H * 2.0f;
	const float xs[4] = { X0, X1, X1, X0 }, ys[4] = { Y0, Y0, Y1, Y1 };
	for (int i = 0; i < 4; ++i) { v[i].pos[0] = xs[i]; v[i].pos[1] = ys[i]; v[i].pos[2] = -0.5f; }
	static const uint16_t kIdx[6] = { 0, 1, 2, 0, 2, 3 };
	memcpy(ix, kIdx, sizeof(kIdx));

	GpuState s; memset(&s, 0, sizeof(s));
	s.proj[0] = 1; s.proj[5] = 1; s.proj[10] = 1; s.proj[15] = 1;
	s.vpX = 0; s.vpY = 0; s.vpW = SCREEN_W; s.vpH = SCREEN_H;
	s.scEn = 0;
	s.cull = 0; s.zEn = 0; s.zFunc = 7; s.zWrite = 0; s.colMask = GPU_WRITE_COLOR;
	s.blendKind = 0; s.atEn = 0; s.atFunc = GPU_ALWAYS;
	s.chan.lit = 0; s.chan.matVtx = 0; s.chan.aMatVtx = 0; s.chan.ambVtx = 0;
	s.chan.mat[0] = (float)(rgba >> 24) / 255.0f; s.chan.mat[1] = (float)((rgba >> 16) & 255) / 255.0f;
	s.chan.mat[2] = (float)((rgba >> 8) & 255) / 255.0f; s.chan.mat[3] = 1.0f;
	s.tev.nstage = 1;
	memset(&s.tev.st[0], 0, sizeof(PicaStage));
	s.tev.st[0].srcRgb = s.tev.st[0].srcAlpha = (uint16_t)GPU_TEVSOURCES(GPU_PRIMARY_COLOR, 0, 0);
	s.tev.st[0].funcRgb = s.tev.st[0].funcAlpha = GPU_REPLACE;
	s.tev.st[0].color = 0xFFFFFFFFu;
	for (int u = 0; u < GPU_NUNIT; ++u) { s.tev.unitMap[u] = -1; s.tex[u] = NULL; }
	GpuPalette pal; pal.n = 1;
	memset(pal.m, 0, sizeof(pal.m));
	pal.m[0][0] = 1; pal.m[0][5] = 1; pal.m[0][10] = 1;     // identity 3x4
	GpuGeom g; g.v = v; g.idx = ix; g.nv = 4; g.ni = 6;
	ctr_gpu_draw(s, pal, g);
}

void ctr_gpu_frame_end(void)
{
	if (!sOk || sRt) return;                 // (render thread: ctr_gpu_rt_frame_end on the worker)
	if (!sInFrame) begin_frame();            // always present something
	batch_flush();
	ctr_bottom_hook();                       // the bottom screen (ctr_radar.cpp), drawn into the same frame
	batch_flush();

	// everything the GPU will read: geometry arenas (the textures were flushed when they were built)
	if (sStaticUsed > sStaticFlushed) {
		GSPGPU_FlushDataCache(sStatic + sStaticFlushed, sStaticUsed - sStaticFlushed);
		sStaticFlushed = sStaticUsed;
	}
	if (sStreamUsed) GSPGPU_FlushDataCache(sStream, sStreamUsed);
	if (sBVUsed) GSPGPU_FlushDataCache(sBV, sBVUsed);
	if (sBIUsed) GSPGPU_FlushDataCache(sBI, sBIUsed);

	u32 cmdSize = 0, cmdOff = 0;
	GPUCMD_GetBuffer(NULL, &cmdSize, &cmdOff);
	if (cmdOff > sCmdPeakWords) sCmdPeakWords = cmdOff;

	const bool logIt = sLogThis;
	if (logIt) {
		CTR_TRACE("gpu: FrameEnd #%u", sFrames);
		printf("[gpu] frame %u: end, draws %u tris %u dropped %u cmd words %u/%u static %lu KB stream %lu KB\n", sFrames, sFrameDraws, sFrameTris,
		       sFrameDrops, (unsigned)cmdOff, (unsigned)cmdSize, (unsigned long)(sStaticUsed / 1024), (unsigned long)(sStreamUsed / 1024));
		fflush(stdout);
	}
	sEndTk = svcGetSystemTick();
	sDrawTk += sEndTk - sBeginTk;
	C3D_FrameEnd(GX_CMDLIST_FLUSH);
	sInFrame = false;
	++sFrames;
}

// ------------------------------------------------------------------------------------------
// render thread (see ctr_gpu.h)

bool ctr_gpu_rt_enable(int kickEvery)
{
	if (!sOk) return false;
	if (sRt) return true;
	if (sInFrame) return false;              // only between frames
	// a frame from before (the GPU check, the self test) may still be on the GPU and reading the stream arena, which the
	// front end is about to fill: wait for it (an empty frame: nothing is drawn or copied)
	if (C3D_FrameBegin(0)) C3D_FrameEnd(GX_CMDLIST_FLUSH);
	sHalf[0] = sStream;
	sHalf[1] = (uint8_t*)linearAlloc(sStreamSize);
	sHalf[2] = sHalf[3] = NULL;
	if (!sHalf[0] || !sHalf[1]) {
		printf("[rt] no linear memory for the second stream half (%lu KB free)\n", (unsigned long)(linearSpaceFree() / 1024));
		if (sHalf[1]) linearFree(sHalf[1]);
		sHalf[1] = NULL;
		return false;
	}
	sDeep = ctr_cfg_int("rtdeep", 1) == 1;
	sSlotSize[0] = sStreamSize;
	{                                        // the second half split in two (gameplay frames use under 320 KB), or whole
		const size_t h = (sStreamSize / 2) & ~(size_t)15;
		sHalf[2] = sHalf[1] + h;
		sHalf[3] = sHalf[1];
		sSlotSize[1] = h; sSlotSize[2] = sStreamSize - h; sSlotSize[3] = sStreamSize;
		sSlotAllow = sDeep ? 0xFu : 0x9u;
	}
	// Kicks hand the GPU what is recorded so far, so it draws while the worker is still working on the frame. They need
	// citro3d's GX queue, which is the first member of its context: check that it looks like one before using it.
	gxCmdQueue_s* q = (gxCmdQueue_s*)(void*)__C3D_Context;
	sQueue = NULL; sKickEvery = 0; sKickMax = 0;
	sRawOn = ctr_cfg_int("rawdraw", 1) == 1;
	sReorder = ctr_cfg_int("reorder", 1) == 1;
	if (kickEvery > 0 && q->entries && q->maxEntries >= 24 && q->maxEntries <= 4096 && q->numEntries <= q->maxEntries) {
		sQueue = q;
		sKickEvery = kickEvery;
		// a frame also queues its clears, its last part and the screen copies: keep well inside the queue
		sKickMax = (int)q->maxEntries - 12;
		sKickIdleMin = ctr_cfg_int("rtkickidle", 32);
		if (sKickIdleMin < 0) sKickIdleMin = 0;
		const int cap = sKickIdleMin > 0 ? 20 : 8;   // M67: 20 (was 16)   // (16 until M47: each kick costs cache flushes and a GSP call)
		if (sKickMax > cap) sKickMax = cap;
	}
	sFeUsed[0] = sFeUsed[1] = sFeUsed[2] = sFeUsed[3] = 0;
	sFeTouched = 1; sHeavy = 0;
	sSlotMask[0] = sSlotMask[1] = sSlotMask[2] = sSlotMask[3] = 0;
	sFeHalf = 0; sFeFrame = 0; sFeMask = 1; sFeSafe = 0;
	sStaticMark = sStaticUsed;
	sResetReqFrame = 0;                      // a reset still pending from before: applied two frames in
	sStreamUsed = 0;
	sFeBottom = false;
	sRt = true;
	printf("[rt] back end ready: stream %s (%lu KB), kicks %s (every %d draws or %d when the GPU is idle, at most %d a frame), linear free %lu KB\n",
	       sDeep ? "3 slots, GPU wait only when needed" : "2 halves", (unsigned long)(sStreamSize / 1024), sQueue ? "on" : "off", sKickEvery, sKickIdleMin, sKickMax, (unsigned long)(linearSpaceFree() / 1024));
	fflush(stdout);
	return true;
}

void ctr_gpu_rt_shutdown(void)
{
	if (!sOk || !sRt) return;
	sRt = false;
	if (sInFrame) return;                    // (the worker stopped inside a frame: leave citro3d alone)
	for (int i = 0; i < 50; ++i) {           // at most ~0.5 s
		if (C3D_FrameBegin(C3D_FRAME_NONBLOCK)) { C3D_FrameEnd(GX_CMDLIST_FLUSH); return; }
		svcSleepThread(10000000LL);
	}
}

void ctr_gpu_get_clear(int* doClear, uint32_t* rgba)
{
	if (doClear) *doClear = sClearPending ? 1 : 0;
	if (rgba) *rgba = sClearRgba;
}

void ctr_gpu_rt_fe_close(GpuRtFrame& f)
{
	f.staticLo = (uint32_t)sStaticMark;
	f.staticHi = (uint32_t)(sStaticUsed > sStaticMark ? sStaticUsed : sStaticMark);
	f.half = sFeHalf;
	f.streamUsed = (uint32_t)sFeUsed[sFeHalf];
	size_t total = 0;
	for (int i = 0; i < 4; ++i) {
		f.used[i] = (sFeTouched & (1u << i)) ? (uint32_t)sFeUsed[i] : 0;
		total += f.used[i];
	}
	sSlotMask[sFeFrame & 3] = sFeMask;
	// a big frame (loading screens stream every model, up to 1 MB): the next frames get a whole 1 MB slot each
	if (total > sSlotSize[1] / 4 * 3 || (sFeTouched & (sFeTouched - 1))) { if (sHeavy == 0) ++sHeavyFrames; sHeavy = 60; }
	else if (sHeavy > 0) --sHeavy;
}

void ctr_gpu_rt_set_waiter(void (*waitBegun)(unsigned)) { sRtWaitBegun = waitBegun; }

void ctr_gpu_rt_fe_open(unsigned frame)
{
	sFeFrame = frame;
	// the front end has waited for the worker to finish frame - 2, so it has begun it: the GPU has finished frame - 3
	if (frame >= 2 && sFeSafe < frame - 2) sFeSafe = frame - 2;
	// the old timing (two halves), and a pending static reset (applied as soon as before: frame R + 2)
	if (sRtWaitBegun && frame >= 1 && sFeSafe < frame - 1 &&
	    (!sDeep || sHeavy > 0 || (sResetPending && frame >= sResetReqFrame + 2))) {
		sRtWaitBegun(frame);
		sFeSafe = frame - 1;
		if (sDeep) ++sOpenWaits;
	}
	sSlotMask[frame & 3] = 0;
	sFeMask = 0;
	int s = sHeavy > 0 ? fe_pick_slot(frame, sStreamSize) : -1;   // big frames: a whole 1 MB slot if one is free
	if (s < 0) s = fe_pick_slot(frame, 0);
	if (s < 0) { s = 0; ++sOpenWaits; }       // (cannot happen: a frame never covers all of memory)
	sFeHalf = s; sFeMask = sOcc[s]; sFeTouched = 1u << s;
	sFeUsed[s] = 0;
	// a reset asked for in frame R: frame R + 1 put nothing new in the arena (allocations fail while it is pending), so
	// once the GPU has finished frame R nothing reads the old contents any more
	if (sResetPending && sFeSafe > sResetReqFrame) {
		sStaticUsed = 0; sStaticFlushed = 0; ++sStaticGen; sResetPending = false;
	}
	sStaticMark = sStaticUsed;
}

void ctr_gpu_rt_worker_attach(void) { svcGetThreadId(&sWorkerTid, CUR_THREAD_HANDLE); }

bool ctr_gpu_rt_on_worker(void)
{
	if (!sWorkerTid) return false;
	u32 tid = 0;
	svcGetThreadId(&tid, CUR_THREAD_HANDLE);
	return tid == sWorkerTid;
}

// everything the back end itself wrote for the GPU since the last flush (the front end's data is flushed at frame begin)
static void rt_flush_worker_data(void)
{
	if (sWUsed > sWFlushed) { GSPGPU_FlushDataCache(sHalf[sWHalf] + sWFlushed, sWUsed - sWFlushed); sWFlushed = sWUsed; }
	if (sBVUsed > sBVFlushed) { GSPGPU_FlushDataCache(sBV + sBVFlushed, sBVUsed - sBVFlushed); sBVFlushed = sBVUsed; }
	if (sBIUsed > sBIFlushed) { GSPGPU_FlushDataCache(sBI + sBIFlushed, sBIUsed - sBIFlushed); sBIFlushed = sBIUsed; }
}

// hands the GPU the commands recorded so far in this frame (it starts on them right away)
extern "C" void ctr_audio_worker_check(void);   // ctr_sdl.cpp (M51 mixer idle mode)
static void rt_kick(void)
{
	ctr_audio_worker_check();
	sDrawsSinceKick = 0;
	if (!sQueue || sKicksThisFrame >= sKickMax) return;
	rt_flush_worker_data();
	C3D_FrameSplit(GX_CMDLIST_FLUSH);
	sRawNeedC3d = true;                      // (the split cleared citro3d's "drew since the last flush" flag)
	gxCmdQueueRun(sQueue);
	++sKicksThisFrame; ++sStatKicks;
}

void ctr_gpu_rt_frame_begin(const GpuRtFrame& f)
{
	ctr_audio_worker_check();
	if (!sOk) return;
	const u64 t0 = svcGetSystemTick();
	// what the front end wrote for this frame
	if (f.staticHi > f.staticLo && sStatic) GSPGPU_FlushDataCache(sStatic + f.staticLo, f.staticHi - f.staticLo);
	for (int i = 0; i < 4; ++i) if (f.used[i] && sHalf[i]) GSPGPU_FlushDataCache(sHalf[i], f.used[i]);
	sWHalf = (f.half >= 0 && f.half < 4) ? f.half : 0;
	sWUsed = sWFlushed = f.streamUsed;
	sBVFlushed = sBIFlushed = 0;
	sDrawsSinceKick = 0; sKicksThisFrame = 0;
	ctr_gpu_set_clear(f.clearDo != 0, f.clearRgba);
	begin_frame();                           // waits until the GPU has finished the previous frame
	sStatBeginTk = svcGetSystemTick();
	sStatWaitTk += sBeginTk - t0;
}

void ctr_gpu_rt_frame_end(void)
{
	if (!sOk) return;
	if (!sInFrame) begin_frame();
	batch_flush();
	rt_flush_worker_data();
	u32 cmdSize = 0, cmdOff = 0;
	GPUCMD_GetBuffer(NULL, &cmdSize, &cmdOff);
	if (cmdOff > sCmdPeakWords) sCmdPeakWords = cmdOff;
	if (sLogThis) {
		CTR_TRACE("gpu: FrameEnd #%u", sFrames);
		printf("[gpu] frame %u: end (render thread), draws %u tris %u dropped %u kicks %d cmd words %u/%u stream %lu KB\n", sFrames, sFrameDraws,
		       sFrameTris, sFrameDrops, sKicksThisFrame, (unsigned)cmdOff, (unsigned)cmdSize, (unsigned long)(sWUsed / 1024));
		fflush(stdout);
	}
	sEndTk = svcGetSystemTick();
	sDrawTk += sEndTk - sBeginTk;
	sStatWorkTk += sEndTk - sStatBeginTk;
	++sStatFrames;
	C3D_FrameEnd(GX_CMDLIST_FLUSH);
	sInFrame = false;
	++sFrames;
}

void ctr_gpu_rt_stats(unsigned* kicks, unsigned* frames, double* waitGpuMs, double* workMs)
{
	const double tkms = 1000.0 / (double)SYSCLOCK_ARM11;
	if (kicks) *kicks = sStatKicks;
	if (frames) *frames = sStatFrames;
	if (waitGpuMs) *waitGpuMs = sStatWaitTk * tkms;
	if (workMs) *workMs = sStatWorkTk * tkms;
	sStatKicks = 0; sStatFrames = 0; sStatWaitTk = 0; sStatWorkTk = 0;
}

// ------------------------------------------------------------------------------------------
// drawing

static u64 sTkState = 0, sTkUnif = 0, sTkDraw = 0, sTkRaw = 0;
static unsigned sBatchMerged = 0, sBatchFlushed = 0;

// ---- M59: raw draws ----
// When a draw has exactly the state of the draw before it (only the object matrices differ: the common case inside a
// model and between objects of one kind, e.g. a row of Pikmin), citro3d is skipped: the palette uniforms that changed
// and the draw commands are written straight into the command buffer, the same words C3D_DrawElements would write.
// citro3d's own copy of the uniforms is kept up to date (without marking them dirty), so it never sends stale values.
// Anything else (a state change, a new vertex buffer, a texture change, a frame or target switch, a kick) goes through
// citro3d as before. gfx.txt rawdraw=0 = off. (F-Zero X's 3DS port measured ~11 us per citro3d draw against ~0.7 us raw.)
static void raw_draw(const GpuPalette& pal, const GpuGeom& g, u32 pa)
{
	// palette rows that changed: shadow them, then send one contiguous run
	int lo = 96, hi = -1;
	const int n = pal.n > 0 ? pal.n : 1;
	for (int m = 0; m < n; ++m) {
		const float* r = pal.m[m];
		for (int k = 0; k < 3; ++k) {
			const int id = U.pal + m * 3 + k;
			float* sh = sUniShadow[id];
			const float x = r[k * 4 + 0], y = r[k * 4 + 1], z = r[k * 4 + 2], w = r[k * 4 + 3];
			if (sUniKnown[id] && sh[0] == x && sh[1] == y && sh[2] == z && sh[3] == w) continue;
			sh[0] = x; sh[1] = y; sh[2] = z; sh[3] = w; sUniKnown[id] = true;
			C3D_FVec* c = &C3D_FVUnif[GPU_VERTEX_SHADER][id];
			c->x = x; c->y = y; c->z = z; c->w = w;
			if (id < lo) lo = id;
			if (id > hi) hi = id;
		}
	}
	if (hi >= lo) {
		GPUCMD_AddWrite(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | (u32)lo);
		GPUCMD_AddWrites(GPUREG_VSH_FLOATUNIFORM_DATA, (u32*)&C3D_FVUnif[GPU_VERTEX_SHADER][lo], (u32)(hi - lo + 1) * 4);
	}
	// another vertex buffer: what C3Di_BufInfoBind sends (citro3d's copy is refreshed by the next citro3d draw that
	// changes buffers; the base address, which C3D_DrawElements uses, is the same fixed value in every C3D_BufInfo)
	if (g.v != sLastVtxBase) {
		BufInfo_Init(&sBuf);
		BufInfo_Add(&sBuf, g.v, sizeof(GpuVtx), 7, 0x6543210);
		GPUCMD_AddWrite(GPUREG_ATTRIBBUFFERS_LOC, sBuf.base_paddr >> 3);
		GPUCMD_AddIncrementalWrites(GPUREG_ATTRIBBUFFER0_OFFSET, (u32*)sBuf.buffers, sizeof(sBuf.buffers) / sizeof(u32));
		sLastVtxBase = g.v;
	}
	// C3D_DrawElements(GPU_TRIANGLES, g.ni, C3D_UNSIGNED_SHORT, g.idx) after its context update
	GPUCMD_AddMaskedWrite(GPUREG_PRIMITIVE_CONFIG, 2, GPU_GEOMETRY_PRIM);
	GPUCMD_AddWrite(GPUREG_RESTART_PRIMITIVE, 1);
	GPUCMD_AddWrite(GPUREG_INDEXBUFFER_CONFIG, (pa - sBuf.base_paddr) | ((u32)C3D_UNSIGNED_SHORT << 31));
	GPUCMD_AddWrite(GPUREG_NUMVERTICES, (u32)g.ni);
	GPUCMD_AddWrite(GPUREG_VERTEX_OFFSET, 0);
	GPUCMD_AddMaskedWrite(GPUREG_GEOSTAGE_CONFIG, 2, 0x100);
	GPUCMD_AddMaskedWrite(GPUREG_GEOSTAGE_CONFIG2, 2, 0x100);
	GPUCMD_AddMaskedWrite(GPUREG_START_DRAW_FUNC0, 1, 0);
	GPUCMD_AddWrite(GPUREG_DRAWELEMENTS, 1);
	GPUCMD_AddMaskedWrite(GPUREG_START_DRAW_FUNC0, 1, 1);
	GPUCMD_AddMaskedWrite(GPUREG_GEOSTAGE_CONFIG, 2, 0);
	GPUCMD_AddMaskedWrite(GPUREG_GEOSTAGE_CONFIG2, 2, 0);
	GPUCMD_AddWrite(GPUREG_VTX_FUNC, 1);
	GPUCMD_AddMaskedWrite(GPUREG_PRIMITIVE_CONFIG, 0x8, 0);
	GPUCMD_AddMaskedWrite(GPUREG_PRIMITIVE_CONFIG, 0x8, 0);
}

static bool raw_possible(const GpuState& s, const GpuGeom& g, u32& pa)
{
	if (!sRawOn || sRawNeedC3d || !sLastValid || sTexEpoch != sRawTexEpoch) return false;
	for (int u = 0; u < GPU_NUNIT; ++u) if (sBound[u] != sRawBound[u]) return false;
	// citro3d must have nothing of its own still to send (it would go out with the next citro3d draw, too late)
	const u32* d = (const u32*)(const void*)C3D_FVUnifDirty[GPU_VERTEX_SHADER];
	for (int i = 0; i < 96 / 4; ++i) if (d[i]) return false;
	if (C3D_BoolUnifsDirty[GPU_VERTEX_SHADER]) return false;
	if (memcmp(&s, &sLast, sizeof(GpuState)) != 0) return false;
	pa = osConvertVirtToPhys(g.idx);
	if (pa < sBuf.base_paddr) return false;
	return g.v == sLastVtxBase || osConvertVirtToPhys(g.v) >= sBuf.base_paddr;
}

static void draw_now(const GpuState& s, const GpuPalette& pal, const GpuGeom& g)
{

	u32 cmdSize = 0, cmdOff = 0;
	GPUCMD_GetBuffer(NULL, &cmdSize, &cmdOff);
	if (cmdSize < cmdOff + CMD_MARGIN_WORDS) { ++sDropped; ++sFrameDrops; return; }

	const bool tr = sTraceDraws > 0;
	if (tr) { --sTraceDraws; CTR_TRACE("draw: start nv=%d ni=%d", g.nv, g.ni); }
	u32 rawPa = 0;
	if (!tr && raw_possible(s, g, rawPa)) {
		const u64 rk0 = svcGetSystemTick();
		raw_draw(pal, g, rawPa);
		sTkRaw += svcGetSystemTick() - rk0;
		++sRawDraws;
		goto drawn;
	}
	{
	const u64 tk0 = svcGetSystemTick();
	apply_fixed_state(s, !sLastValid);
	apply_tev(s.tev);
	apply_textures(s);
	const u64 tk1 = svcGetSystemTick();
	if (tr) CTR_TRACE("draw: state set");
	apply_uniforms(s, pal);
	const u64 tk2 = svcGetSystemTick();
	if (tr) CTR_TRACE("draw: uniforms set");

	if (g.v != sLastVtxBase) {
		BufInfo_Init(&sBuf);
		BufInfo_Add(&sBuf, g.v, sizeof(GpuVtx), 7, 0x6543210);
		C3D_SetBufInfo(&sBuf);
		sLastVtxBase = g.v;
	}
	C3D_DrawElements(GPU_TRIANGLES, g.ni, C3D_UNSIGNED_SHORT, g.idx);
	const u64 tk3 = svcGetSystemTick();
	sTkState += tk1 - tk0; sTkUnif += tk2 - tk1; sTkDraw += tk3 - tk2;
	if (tr) CTR_TRACE("draw: queued");
	sRawNeedC3d = false; sRawTexEpoch = sTexEpoch;
	for (int u = 0; u < GPU_NUNIT; ++u) sRawBound[u] = sBound[u];
	}
drawn:

	sLast = s; sLastValid = true;
	++sDraws; sVerts += (unsigned)g.nv; sTris += (unsigned)(g.ni / 3);
	++sFrameDraws; sFrameTris += (unsigned)(g.ni / 3);
	if (sRt && sKickEvery) {
		++sDrawsSinceKick;
		if (sDrawsSinceKick >= sKickEvery) rt_kick();
		else if (sKickIdleMin && sDrawsSinceKick >= sKickIdleMin && sQueue && sKicksThisFrame < sKickMax &&
		         *(volatile u16*)&sQueue->lastEntry >= *(volatile u16*)&sQueue->numEntries) {   // the GPU has nothing left
			++sStatIdleKicks;
			rt_kick();
		}
	}
}

// ---- batching: consecutive small draws with identical state and matrices become one draw call ----
// (menus and HUD send hundreds of 4-vertex quads per frame; every draw call costs ~12 us of CPU in citro3d)
namespace {

bool same_draw(const GpuState& s, const GpuPalette& pal)
{
	if (pal.n != sB.pal.n) return false;
	if (memcmp(&s, &sB.s, sizeof(GpuState)) != 0) return false;
	return memcmp(pal.m, sB.pal.m, sizeof(pal.m[0]) * (size_t)(pal.n > 0 ? pal.n : 1)) == 0;
}
} // namespace

static void batch_flush_only(void)
{
	if (!sB.open) return;
	sB.open = false;
	sBVUsed += ((size_t)sB.nv * sizeof(GpuVtx) + 15) & ~(size_t)15;
	sBIUsed += ((size_t)sB.ni * sizeof(uint16_t) + 15) & ~(size_t)15;
	GpuGeom g; g.v = sB.v; g.idx = sB.idx; g.nv = sB.nv; g.ni = sB.ni;
	draw_now(sB.s, sB.pal, g);
	++sBatchFlushed;
}

static void draw_batched(const GpuState& s, const GpuPalette& pal, const GpuGeom& g)
{
	if (sB.open && sB.nv + g.nv <= sB.capV && sB.ni + g.ni <= sB.capI && same_draw(s, pal)) {
		memcpy(sB.v + sB.nv, g.v, sizeof(GpuVtx) * (size_t)g.nv);
		uint16_t* d = sB.idx + sB.ni;
		const uint16_t base = (uint16_t)sB.nv;
		for (int i = 0; i < g.ni; ++i) d[i] = (uint16_t)(g.idx[i] + base);
		sB.nv += g.nv; sB.ni += g.ni; ++sB.cnt;
		++sBatchMerged;
		return;
	}
	batch_flush_only();
	if (g.nv <= BATCH_SMALL_V && g.ni <= BATCH_I) {
		int capV = sBV ? (int)((BATCH_VBUF - sBVUsed) / sizeof(GpuVtx)) : 0;
		int capI = sBI ? (int)((BATCH_IBUF - sBIUsed) / sizeof(uint16_t)) : 0;
		if (capV > BATCH_V) capV = BATCH_V;
		if (capI > BATCH_I) capI = BATCH_I;
		GpuVtx* bv = (GpuVtx*)(sBV + sBVUsed);
		uint16_t* bi = (uint16_t*)(sBI + sBIUsed);
		if (capV >= g.nv * 2 && capI >= g.ni * 2) {
			sB.open = true; sB.s = s; sB.pal.n = pal.n;
			memcpy(sB.pal.m, pal.m, sizeof(pal.m[0]) * (size_t)(pal.n > 0 ? pal.n : 1));
			sB.v = bv; sB.idx = bi; sB.nv = g.nv; sB.ni = g.ni; sB.cnt = 1; sB.capV = capV; sB.capI = capI;
			memcpy(bv, g.v, sizeof(GpuVtx) * (size_t)g.nv);
			memcpy(bi, g.idx, sizeof(uint16_t) * (size_t)g.ni);
			return;
		}
	}
	draw_now(s, pal, g);
}

// ---- M59: opaque draws grouped by state ----
// Draws that write depth and test it with "less" / "less or equal", with no blending, give the same picture in any
// order. They are held back (up to 256 draws, 24 different states) and sent grouped by state, so e.g. all Pikmin
// bodies go out in a row, then all leaves: each group is one citro3d draw followed by raw draws (see raw_draw) instead
// of a full state change for every piece. Anything else (blended or depth-off draws, texture changes, the end of the
// frame or of the bottom screen) sends the held draws first, in their groups. gfx.txt reorder=0 = off.
namespace {
enum { WIN_E = 256, WIN_S = 24 };
struct WinEntry { GpuGeom g; int st; int paln; float pal[GPU_PAL_MAX][12]; };
WinEntry* sWin = NULL;
GpuState* sWinSt = NULL;
int sWinN = 0, sWinNS = 0, sWinLastSt = -1;
bool sWinFlushing = false;
unsigned sWinHeld = 0, sWinGroups = 0;
}

static bool order_free(const GpuState& s)
{
	return s.blendKind == 0 && s.zEn && s.zWrite && (s.zFunc == 1 || s.zFunc == 3) && (s.colMask & 7) == 7;
}

static void window_flush(void)
{
	if (sWinN == 0 || sWinFlushing) return;
	sWinFlushing = true;
	static GpuPalette P;
	for (int st = 0; st < sWinNS; ++st) {
		++sWinGroups;
		for (int i = 0; i < sWinN; ++i) {
			const WinEntry& e = sWin[i];
			if (e.st != st) continue;
			P.n = e.paln;
			memcpy(P.m, e.pal, sizeof(P.m[0]) * (size_t)(e.paln > 0 ? e.paln : 1));
			draw_batched(sWinSt[st], P, e.g);
		}
	}
	sWinN = 0; sWinNS = 0; sWinLastSt = -1;
	sWinFlushing = false;
}

static void batch_flush(void)
{
	window_flush();
	batch_flush_only();
}

void ctr_gpu_draw(const GpuState& s, const GpuPalette& pal, const GpuGeom& g)
{
	if (!sOk || g.ni < 3 || !g.v || !g.idx) return;
	if (!sInFrame) begin_frame();
	if (sReorder && !sWinFlushing && order_free(s)) {
		if (!sWin) {
			sWin = (WinEntry*)malloc(sizeof(WinEntry) * WIN_E);
			sWinSt = (GpuState*)malloc(sizeof(GpuState) * WIN_S);
			if (!sWin || !sWinSt) { free(sWin); free(sWinSt); sWin = NULL; sWinSt = NULL; sReorder = false; }
		}
		if (sWin) {
			int st = -1;
			if (sWinLastSt >= 0 && memcmp(&sWinSt[sWinLastSt], &s, sizeof(GpuState)) == 0) st = sWinLastSt;
			for (int i = 0; st < 0 && i < sWinNS; ++i) if (memcmp(&sWinSt[i], &s, sizeof(GpuState)) == 0) st = i;
			if (st < 0 && (sWinNS == WIN_S || sWinN == WIN_E)) window_flush();
			if (sWinN == WIN_E) window_flush();
			if (st < 0) { st = sWinNS++; memcpy(&sWinSt[st], &s, sizeof(GpuState)); }
			WinEntry& e = sWin[sWinN++];
			e.g = g; e.st = st; e.paln = pal.n;
			memcpy(e.pal, pal.m, sizeof(pal.m[0]) * (size_t)(pal.n > 0 ? pal.n : 1));
			sWinLastSt = st;
			++sWinHeld;
			return;
		}
	}
	window_flush();
	draw_batched(s, pal, g);
}

void ctr_gpu_stats(unsigned* draws, unsigned* verts, unsigned* tris)
{
	if (draws) *draws = sDraws;
	if (verts) *verts = sVerts;
	if (tris) *tris = sTris;
	sDraws = sVerts = sTris = 0;
}

void ctr_gpu_report(void)
{
	printf("[gpu] frames %u  dropped draws %u  cmd peak %u/%u words  static %lu/%lu KB  stream peak %lu KB (slot moves %u, GPU waits %u, big-frame spells %u, idle kicks %u)  textures %d (%lu KB)  linear free %lu KB\n",
	       sFrames, sDropped, sCmdPeakWords, (unsigned)(CMDBUF_BYTES / 4), (unsigned long)(sStaticUsed / 1024),
	       (unsigned long)(sStaticSize / 1024), (unsigned long)(sStreamPeak / 1024), sSpills, sOpenWaits, sHeavyFrames, sStatIdleKicks, sTexCount, (unsigned long)(sTexBytes / 1024),
	       (unsigned long)(linearSpaceFree() / 1024));
	sCmdPeakWords = 0; sStreamPeak = 0; sSpills = 0; sOpenWaits = 0; sStatIdleKicks = 0; sHeavyFrames = 0;
	if (sVramTexOn == 1)
		printf("[gpu] textures in VRAM: %u (%lu KB), moved in since the last report %u, no room %u, VRAM free %lu KB\n",
		       sVramTexN - sVramTexFreed, (unsigned long)((sVramTexBytes - sVramTexBytesFreed) / 1024), sVramPromoted, sVramNoRoom,
		       (unsigned long)(vramSpaceFree() / 1024));
	sVramPromoted = 0; sVramNoRoom = 0;
	const double tkms = 1000.0 / (double)SYSCLOCK_ARM11;
	printf("[gpu] cpu ms (since last report): state %.1f uniforms %.1f citro3d-draw %.1f | raw draws %u (%.1f ms), grouped %u draws into %u runs | batched %u draws into %u\n", sTkState * tkms,
	       sTkUnif * tkms, sTkDraw * tkms, sRawDraws, sTkRaw * tkms, sWinHeld, sWinGroups, sBatchMerged, sBatchFlushed);
	sTkState = sTkUnif = sTkDraw = sTkRaw = 0; sBatchMerged = sBatchFlushed = 0; sRawDraws = 0; sWinHeld = sWinGroups = 0;
	// where a frame's time goes on the GPU side: how long the GPU itself needed for the last frame, and how long the
	// CPU sat waiting for it at the start of frames (per frame, averaged since the last report)
	printf("[gpu] gpu ms: last frame drawing %.1f processing %.1f | cpu waited for gpu %.1f ms/frame over %u frames\n",
	       C3D_GetDrawingTime(), C3D_GetProcessingTime(), sWaitFrames ? sWaitTk * tkms / sWaitFrames : 0.0, sWaitFrames);
	if (sWaitFrames)
		printf("[gpu] frame phases ms/frame: before first draw (game update, sleeps, vsync) %.1f | first draw to submit %.1f\n",
		       sPreTk * tkms / sWaitFrames, sDrawTk * tkms / sWaitFrames);
	sWaitTk = 0; sWaitFrames = 0; sPreTk = 0; sDrawTk = 0;
}


// ------------------------------------------------------------------------------------------
// Self test: known pictures through the same path the game uses. One stage per picture; the person looking at the
// screen tells which of them look right. A = next stage, START = skip the rest.

static void st_state(GpuState& s)
{
	memset(&s, 0, sizeof(s));
	s.proj[0] = 1; s.proj[5] = 1; s.proj[10] = 1; s.proj[15] = 1;
	s.vpX = 40; s.vpY = 0; s.vpW = 320; s.vpH = 240;
	s.scEn = 1; s.scL = 40; s.scT = 0; s.scR = 360; s.scB = 240;
	s.zFunc = 7; s.colMask = GPU_WRITE_COLOR;
	s.atFunc = GPU_ALWAYS;
	s.chan.matVtx = 1; s.chan.aMatVtx = 1;
	for (int k = 0; k < 4; ++k) s.chan.mat[k] = 1.0f;
	s.tev.nstage = 1;
	s.tev.st[0].srcRgb = s.tev.st[0].srcAlpha = (uint16_t)GPU_TEVSOURCES(GPU_PRIMARY_COLOR, 0, 0);
	s.tev.st[0].funcRgb = s.tev.st[0].funcAlpha = GPU_REPLACE;
	s.tev.st[0].color = 0xFFFFFFFFu;
	for (int u = 0; u < GPU_NUNIT; ++u) {
		s.tev.unitMap[u] = -1; s.tev.unitCoord[u] = -1; s.tex[u] = NULL;
		s.tg[u].row0[0] = 1.0f; s.tg[u].row1[1] = 1.0f;
	}
	s.tg[0].selTc[0] = 1.0f;
}

static void st_vtx(GpuVtx& v, float x, float y, float z, uint32_t abgr, float u, float t)
{
	memset(&v, 0, sizeof(v));
	v.pos[0] = x; v.pos[1] = y; v.pos[2] = z;
	v.nrm[2] = 1.0f;
	v.col[0] = (uint8_t)(abgr & 255); v.col[1] = (uint8_t)((abgr >> 8) & 255);
	v.col[2] = (uint8_t)((abgr >> 16) & 255); v.col[3] = (uint8_t)(abgr >> 24);
	v.tc[0][0] = u; v.tc[0][1] = t;
}

static void st_draw(const GpuState& s, const GpuVtx* v, int nv, const uint16_t* idx, int ni, const float* mtx3x4 = NULL)
{
	GpuVtx* dv = (GpuVtx*)ctr_gpu_alloc_stream(sizeof(GpuVtx) * (size_t)nv);
	uint16_t* di = (uint16_t*)ctr_gpu_alloc_stream(sizeof(uint16_t) * (size_t)ni);
	if (!dv || !di) return;
	memcpy(dv, v, sizeof(GpuVtx) * (size_t)nv);
	memcpy(di, idx, sizeof(uint16_t) * (size_t)ni);
	GpuPalette pal; pal.n = 1;
	memset(pal.m, 0, sizeof(pal.m));
	if (mtx3x4) memcpy(pal.m[0], mtx3x4, sizeof(float) * 12);
	else { pal.m[0][0] = 1; pal.m[0][5] = 1; pal.m[0][10] = 1; }
	GpuGeom g; g.v = dv; g.idx = di; g.nv = nv; g.ni = ni;
	ctr_gpu_draw(s, pal, g);
}

static const uint16_t kQuadIdx[6] = { 0, 1, 2, 0, 2, 3 };

// quad in NDC of the picture area, corners TL, TR, BR, BL
static void st_quad(const GpuState& s, float x0, float y0, float x1, float y1, float z, const uint32_t* c4, bool tcs)
{
	GpuVtx v[4];
	st_vtx(v[0], x0, y1, z, c4[0], 0, 0);
	st_vtx(v[1], x1, y1, z, c4[1], tcs ? 1.f : 0.f, 0);
	st_vtx(v[2], x1, y0, z, c4[2], tcs ? 1.f : 0.f, tcs ? 1.f : 0.f);
	st_vtx(v[3], x0, y0, z, c4[3], 0, tcs ? 1.f : 0.f);
	st_draw(s, v, 4, kQuadIdx, 6);
}

static void st_tri(const GpuState& s, float ax, float ay, uint32_t ca, float bx, float by, uint32_t cb, float cx, float cy, uint32_t cc)
{
	GpuVtx v[3];
	st_vtx(v[0], ax, ay, -0.5f, ca, 0, 0);
	st_vtx(v[1], bx, by, -0.5f, cb, 0, 0);
	st_vtx(v[2], cx, cy, -0.5f, cc, 0, 0);
	static const uint16_t idx[3] = { 0, 1, 2 };
	st_draw(s, v, 3, idx, 3);
}

enum { C_RED = 0xFF0000FFu, C_GREEN = 0xFF00FF00u, C_BLUE = 0xFFFF0000u, C_WHITE = 0xFFFFFFFFu, C_YELLOW = 0xFF00FFFFu,
       C_MAGENTA = 0xFFFF00FFu, C_CYAN = 0xFFFFFF00u, C_GREY = 0xFF808080u };

static void st_stage_s0(GpuTexture*, GpuTexture*) {}   // nothing is drawn: only the hardware clear colour and the screen output are tested

static void st_stage_s1(GpuTexture*, GpuTexture*)        // plain rectangles (also tests the orientation of the screen)
{
	draw_rect(40, 0, 200, 120, 0xFF0000FFu);        // red, top left   (0xRRGGBBAA)
	draw_rect(200, 0, 360, 120, 0x00FF00FFu);       // green, top right
	draw_rect(40, 120, 200, 240, 0x0000FFFFu);      // blue, bottom left
	draw_rect(200, 120, 360, 240, 0xFFFFFFFFu);     // white, bottom right
}

static void st_stage_s2(GpuTexture*, GpuTexture*)        // vertex colours
{
	GpuState s; st_state(s);
	st_tri(s, -0.8f, 0.8f, C_RED, 0.8f, 0.8f, C_GREEN, 0.0f, -0.8f, C_BLUE);
}

static void st_stage_s3(GpuTexture*, GpuTexture*)        // face culling
{
	GpuState s; st_state(s);
	const float h = 0.2f;
	struct { float cx, cy; bool cw; int cull; uint32_t col; } t[4] = {
		{ -0.5f, 0.5f, true, 2, C_YELLOW },     // clockwise, cull back  -> visible
		{ 0.5f, 0.5f, false, 2, C_MAGENTA },    // counter-clockwise, cull back -> hidden
		{ -0.5f, -0.5f, true, 1, C_CYAN },      // clockwise, cull front -> hidden
		{ 0.5f, -0.5f, false, 1, C_WHITE },     // counter-clockwise, cull front -> visible
	};
	for (int i = 0; i < 4; ++i) {
		s.cull = t[i].cull;
		const float x = t[i].cx, y = t[i].cy;
		if (t[i].cw) st_tri(s, x - h, y - h, t[i].col, x, y + h, t[i].col, x + h, y - h, t[i].col);
		else st_tri(s, x - h, y - h, t[i].col, x + h, y - h, t[i].col, x, y + h, t[i].col);
	}
}

static void st_stage_s4(GpuTexture* tex565, GpuTexture*)  // texture (RGB565, not a power of two)
{
	GpuState s; st_state(s);
	s.tev.st[0].srcRgb = s.tev.st[0].srcAlpha = (uint16_t)GPU_TEVSOURCES(GPU_TEXTURE0, 0, 0);
	s.tev.unitMap[0] = 0; s.tev.unitCoord[0] = 0;
	s.tex[0] = tex565;
	const uint32_t w4[4] = { C_WHITE, C_WHITE, C_WHITE, C_WHITE };
	st_quad(s, -0.8f, -0.8f, 0.8f, 0.8f, -0.5f, w4, true);
}

static void st_stage_s5(GpuTexture*, GpuTexture* texA)    // RGBA8 texture with alpha, blended over grey
{
	GpuState s; st_state(s);
	const uint32_t g4[4] = { C_GREY, C_GREY, C_GREY, C_GREY };
	st_quad(s, -1.0f, -1.0f, 1.0f, 1.0f, -0.6f, g4, false);
	s.tev.st[0].srcRgb = s.tev.st[0].srcAlpha = (uint16_t)GPU_TEVSOURCES(GPU_TEXTURE0, 0, 0);
	s.tev.unitMap[0] = 0; s.tev.unitCoord[0] = 0;
	s.tex[0] = texA;
	s.blendKind = 1; s.bsrc = 4; s.bdst = 5;      // src alpha, 1 - src alpha
	const uint32_t w4[4] = { C_WHITE, C_WHITE, C_WHITE, C_WHITE };
	st_quad(s, -0.7f, -0.7f, 0.7f, 0.7f, -0.5f, w4, true);
}

static void st_stage_s6(GpuTexture*, GpuTexture*)         // perspective + depth test, in both draw orders
{
	const float n = 1.0f, f = 100.0f, fx = 1.0f, fy = 1.5f;
	for (int half = 0; half < 2; ++half) {
		GpuState s; st_state(s);
		memset(s.proj, 0, sizeof(s.proj));
		s.proj[0] = fx; s.proj[5] = fy; s.proj[10] = -n / (f - n); s.proj[11] = -f * n / (f - n); s.proj[14] = -1.0f;
		const int x0 = 40 + half * 160;
		s.vpX = x0; s.vpW = 160; s.scL = x0; s.scR = x0 + 160;
		s.zEn = 1; s.zFunc = 3; s.zWrite = 1;       // GX_LEQUAL
		auto blue = [&]() {
			GpuVtx v[4];
			st_vtx(v[0], -6, 6, -10, C_BLUE, 0, 0); st_vtx(v[1], 6, 6, -10, C_BLUE, 0, 0);
			st_vtx(v[2], 6, -6, -10, C_BLUE, 0, 0); st_vtx(v[3], -6, -6, -10, C_BLUE, 0, 0);
			st_draw(s, v, 4, kQuadIdx, 6);
		};
		auto red = [&]() {
			GpuVtx v[4];
			st_vtx(v[0], -2, 2, -5, C_RED, 0, 0); st_vtx(v[1], 2, 2, -5, C_RED, 0, 0);
			st_vtx(v[2], 2, -2, -5, C_RED, 0, 0); st_vtx(v[3], -2, -2, -5, C_RED, 0, 0);
			st_draw(s, v, 4, kQuadIdx, 6);
		};
		if (half == 0) { blue(); red(); } else { red(); blue(); }
	}
}


// ---- raw citro3d stages: nothing of the game's state handling is involved, to find out what the GPU accepts ----
static shaderProgram_s sProg2;
static DVLB_s* sDvlb2 = NULL;

static void st_raw_quad(bool realShader)
{
	ctr_gpu_frame_begin();                         // clears the target, selects it
	CTR_TRACE("raw: bind %s", realShader ? "game shader" : "test shader");
	C3D_BindProgram(realShader ? &sProg : &sProg2);
	for (int i = 0; i < GPU_NSTAGE; ++i) C3D_TexEnvInit(C3D_GetTexEnv(i));
	C3D_TexEnvSrc(C3D_GetTexEnv(0), C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
	C3D_TexEnvFunc(C3D_GetTexEnv(0), C3D_Both, GPU_REPLACE);
	C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
	C3D_CullFace(GPU_CULL_NONE);
	C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	C3D_AlphaTest(false, GPU_ALWAYS, 0);
	if (realShader) {
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.proj + 0, 0.f, 1.f, 0.f, 0.f);       // screen tilt, no projection
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.proj + 1, -1.f, 0.f, 0.f, 0.f);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.proj + 2, 0.f, 0.f, 1.f, 0.f);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.proj + 3, 0.f, 0.f, 0.f, 1.f);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.pal + 0, 1.f, 0.f, 0.f, 0.f);        // identity palette matrix
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.pal + 1, 0.f, 1.f, 0.f, 0.f);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.pal + 2, 0.f, 0.f, 1.f, 0.f);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.tgr + 0, 1.f, 0.f, 0.f, 0.f);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.tgr + 1, 0.f, 1.f, 0.f, 0.f);
		C3D_FVUnifSet(GPU_VERTEX_SHADER, U.tgr + 2, 1.f, 0.f, 0.f, 0.f);
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, U.chanLit, false);
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, U.matVtx, true);
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, U.aMatVtx, true);
		C3D_BoolUnifSet(GPU_VERTEX_SHADER, U.ambVtx, false);
		for (int k = 0; k < 4; ++k) C3D_BoolUnifSet(GPU_VERTEX_SHADER, U.lon[k], false);
	}
	GpuVtx* v = (GpuVtx*)ctr_gpu_alloc_stream(sizeof(GpuVtx) * 4);
	uint16_t* ix = (uint16_t*)ctr_gpu_alloc_stream(sizeof(uint16_t) * 6);
	if (!v || !ix) return;
	st_vtx(v[0], -0.6f, 0.6f, -0.5f, C_RED, 0, 0);
	st_vtx(v[1], 0.6f, 0.6f, -0.5f, C_GREEN, 0, 0);
	st_vtx(v[2], 0.6f, -0.6f, -0.5f, C_BLUE, 0, 0);
	st_vtx(v[3], -0.6f, -0.6f, -0.5f, C_WHITE, 0, 0);
	memcpy(ix, kQuadIdx, sizeof(kQuadIdx));
	BufInfo_Init(&sBuf);
	const int addRc = BufInfo_Add(&sBuf, v, sizeof(GpuVtx), 7, 0x6543210);
	C3D_SetBufInfo(&sBuf);
	if (sLogThis) {
		printf("[raw] vtx virt %p phys %08lX (add rc %d), idx virt %p phys %08lX\n", (void*)v, (unsigned long)osConvertVirtToPhys(v), addRc,
		       (void*)ix, (unsigned long)osConvertVirtToPhys(ix));
		fflush(stdout);
	}
	CTR_TRACE("raw: draw v=%08lX rc=%d", (unsigned long)osConvertVirtToPhys(v), addRc);
	C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, ix);
	CTR_TRACE("raw: queued");
	sLastVtxBase = NULL;
}

static void st_stage_raw_test(GpuTexture*, GpuTexture*) { st_raw_quad(false); }
static void st_stage_raw_game(GpuTexture*, GpuTexture*) { st_raw_quad(true); }

typedef void (*StageFn)(GpuTexture*, GpuTexture*);

static bool sSkipAll = false;

static void st_run(const char* name, const char* expect, StageFn fn, GpuTexture* a, GpuTexture* b, uint32_t clearRgba, uint32_t hwClear = 0x000000FFu)
{
	if (sSkipAll) return;
	fprintf(stderr, "\n== %s ==\n%s\n(A = next picture)\n", name, expect);
	printf("[selftest] %s: %s\n", name, expect);
	fflush(stdout);
	bool prevA = true, prevStart = true;
	sHwClear = hwClear;
	sLogBudget = 3; sTraceDraws = 24;
	CTR_TRACE("stage: %s", name);
	for (int f = 0; f < 60 * 120; ++f) {
		++gCtrFrame;                       // keeps the stall watchdog quiet
		ctr_gpu_set_clear(true, clearRgba);
		fn(a, b);
		ctr_gpu_frame_end();
		gspWaitForVBlank();
		hidScanInput();
		const u32 held = hidKeysHeld();
		const bool nowA = (held & KEY_A) != 0, nowStart = (held & KEY_START) != 0;
		if (f > 20 && nowA && !prevA) break;
		if (f > 20 && nowStart && !prevStart) { sSkipAll = true; break; }
		prevA = nowA; prevStart = nowStart;
	}
	sHwClear = 0x000000FFu;
}

void ctr_gpu_selftest(void)
{
	if (!sOk) return;
	sSkipAll = false;
	// textures for stages 4 and 5
	static uint32_t img565[24 * 20], imgA[16 * 16];
	for (int y = 0; y < 20; ++y)
		for (int x = 0; x < 24; ++x) {
			const bool right = x >= 12, bottom = y >= 10;
			img565[y * 24 + x] = !bottom ? (right ? 0xFF00FF00u : 0xFF0000FFu) : (right ? 0xFF00FFFFu : 0xFFFF0000u);
		}
	for (int y = 0; y < 16; ++y)
		for (int x = 0; x < 16; ++x) imgA[y * 16 + x] = (x < 8 ? 0xFF0080FFu : 0x800080FFu);   // orange, alpha 255 left / 128 right
	GpuTexture* t565 = ctr_gpu_tex_create(img565, 24, 20);
	GpuTexture* tA = ctr_gpu_tex_create(imgA, 16, 16);
	printf("[selftest] start (textures %s %s)\n", t565 ? "ok" : "FAILED", tA ? "ok" : "FAILED");
	fflush(stdout);
	fprintf(stderr, "\n*** GPU SELF TEST ***\nLook at the TOP screen.\nA = next picture, START = skip test.\n");

	st_run("1 of 9: blue screen", "The whole TOP screen BLUE, edge to edge\n(nothing else).",
	       st_stage_s0, NULL, NULL, 0x000000FFu, 0x0000FFFFu);
	sDvlb2 = DVLB_ParseFile((u32*)gTestVsShbin, (u32)gTestVsShbinSize);
	if (sDvlb2) {
		shaderProgramInit(&sProg2);
		shaderProgramSetVsh(&sProg2, &sDvlb2->DVLE[0]);
	}
	printf("[selftest] test shader %s\n", sDvlb2 ? "loaded" : "FAILED");
	fflush(stdout);
	if (sDvlb2)
		st_run("2 of 9: simplest shader", "Four-colour square, drawn with a tiny\nshader and no game code: RED top-left,\nGREEN top-right, BLUE bottom-right,\nWHITE bottom-left.",
		       st_stage_raw_test, NULL, NULL, 0x000000FFu);
	st_run("3 of 9: game shader", "The same four-colour square, but drawn\nwith the game's real shader.",
	       st_stage_raw_game, NULL, NULL, 0x000000FFu);
	st_run("4 of 9: colour blocks", "Four blocks: RED top-left, GREEN\ntop-right, BLUE bottom-left, WHITE\nbottom-right. Black bars at the sides.",
	       st_stage_s1, NULL, NULL, 0x303030FFu);
	st_run("5 of 9: triangle", "One big triangle, colours blending:\nRED top-left corner, GREEN top-right,\nBLUE at the bottom point.",
	       st_stage_s2, NULL, NULL, 0x000000FFu);
	st_run("6 of 9: hidden triangles", "Exactly TWO small triangles: YELLOW\ntop-left and WHITE bottom-right\n(nothing at the other two corners).",
	       st_stage_s3, NULL, NULL, 0x000000FFu);
	st_run("7 of 9: texture", "A square in 4 blended quarters: RED\ntop-left, GREEN top-right, BLUE\nbottom-left, YELLOW bottom-right.",
	       st_stage_s4, t565, NULL, 0x000000FFu);
	st_run("8 of 9: transparency", "Grey screen with an ORANGE square;\nits right half should look paler\n(see-through) than its left half.",
	       st_stage_s5, NULL, tA, 0x000000FFu);
	st_run("9 of 9: depth", "A RED square in front of a BLUE\nsquare on BOTH the left half and the\nright half (identical on both).",
	       st_stage_s6, NULL, NULL, 0x000000FFu);

	if (t565) ctr_gpu_tex_free(t565);
	if (tA) ctr_gpu_tex_free(tA);
	ctr_gpu_set_clear(true, 0x000000FFu);
	printf("[selftest] done\n");
	fflush(stdout);
	fprintf(stderr, "\nSelf test finished. Starting the game...\n");
}


// ------------------------------------------------------------------------------------------
// GPU probe
//
// The PICA200 locks up (sometimes the whole console) on shader constructs it does not like. Each probe shader adds ONE
// feature of the real vertex shader (see tools/gen_probe_shaders.py) and is drawn for a few frames. Progress is written to
// sdmc:/pikmin/gpuprobe.txt *before* the GPU runs, so after a freeze and a restart the stage that froze is known, is
// skipped, and the game falls back to the CPU renderer instead of freezing again.
namespace {

enum { PROBE_VERSION = 4, PROBE_FRAMES = 8 };

#define PB(n) (1u << (n))
// variant NULL = the real shader. needOk: stages that must have passed; needBad: stages that must have frozen (fallback tests).
struct ProbeStageDef { const char* name; const char* variant; bool full; bool lit; unsigned needOk, needBad; };
const ProbeStageDef kPS[] = {
	{ "base",     "base",    false, false, 0, 0 },                                                   // 0  mova + matrix palette + projection
	{ "uniforms", "base",    true,  false, 0, 0 },                                                   // 1  every uniform register written
	{ "nrm",      "nrm",     true,  false, 0, 0 },                                                   // 2  + normal transform and rsq
	{ "tc0zw",    "tc0zw",   true,  false, 0, 0 },                                                   // 3  + texcoord0 output, all 4 components written
	{ "tc0mov",   "tc0mov",  true,  false, 0, PB(3) },                                               // 4  (only if 3 froze) texcoord0 without dph
	{ "tc0xy",    "tc0xy",   true,  false, 0, PB(3) | PB(4) },                                       // 5  (only if 3 and 4 froze) explicit .xy mask
	{ "tc012zw",  "tc012zw", true,  false, PB(3), 0 },                                               // 6  three texcoord outputs
	{ "ifu",      "ifu",     true,  false, 0, 0 },                                                   // 7  ifu / else blocks (bool uniforms)
	{ "light",    "light",   true,  true,  0, 0 },                                                   // 8  one light inside nested ifu
	{ "real",     NULL,      true,  false, PB(0) | PB(1) | PB(2) | PB(3) | PB(6) | PB(7) | PB(8), 0 }, // 9  the real shader, lights off
	{ "real_lit", NULL,      true,  true,  PB(9), 0 },                                               // 10 the real shader, light 0 on
};
enum { PS_RAW = (int)(sizeof(kPS) / sizeof(kPS[0])), PS_GAME = PS_RAW, PS_COUNT = PS_RAW + 1, PS_REAL = 9, PS_REAL_LIT = 10 };
char sPSState[PS_COUNT];                  // ' ' unknown, 'b' begun (no 'o' = froze), 'o' ok, 'H' hung, 'S' skipped
const char* ps_name(int i) { return i < PS_RAW ? kPS[i].name : "gamepath"; }

void probe_write(void)
{
	FILE* f = fopen("gpuprobe.txt", "w");
	if (!f) return;
	fprintf(f, "gpuprobe %d\n", (int)PROBE_VERSION);
	for (int i = 0; i < PS_COUNT; ++i) fprintf(f, "%s %c\n", ps_name(i), sPSState[i]);
	fflush(f);
	fclose(f);
}

void probe_mark(int i, char c) { sPSState[i] = c; probe_write(); }

void probe_load(void)
{
	memset(sPSState, ' ', sizeof(sPSState));
	FILE* f = fopen("gpuprobe.txt", "r");
	if (!f) return;
	char line[96];
	int ver = 0;
	if (fgets(line, sizeof(line), f) && sscanf(line, "gpuprobe %d", &ver) == 1 && ver == PROBE_VERSION) {
		while (fgets(line, sizeof(line), f)) {
			char name[40]; char c = ' ';
			if (sscanf(line, "%39s %c", name, &c) != 2) continue;
			for (int i = 0; i < PS_COUNT; ++i) if (strcmp(name, ps_name(i)) == 0) sPSState[i] = c;
		}
	}
	fclose(f);
	for (int i = 0; i < PS_COUNT; ++i) if (sPSState[i] == 'S') sPSState[i] = ' ';   // skips are re-decided every run
	bool froze = false;
	for (int i = 0; i < PS_COUNT; ++i)
		if (sPSState[i] == 'b') { sPSState[i] = 'H'; froze = true; fprintf(stderr, "\nThe last run froze in GPU check '%s'.\n", ps_name(i)); }
	if (froze) probe_write();
}

struct ProbeProg { DVLB_s* dvlb; shaderProgram_s prog; bool ok; };
ProbeProg sPP[16];
uint8_t* sProbeBuf = NULL;

void probe_uniforms(shaderProgram_s* p, bool full, bool lit)
{
	shaderInstance_s* si = p->vertexShader;
	#define PLOC(n) shaderInstanceGetUniformLocation(si, n)
	#define PFV(loc, i, x, y, z, w) do { if ((loc) >= 0) C3D_FVUnifSet(GPU_VERTEX_SHADER, (loc) + (i), x, y, z, w); } while (0)
	#define PBOOL(n, v) do { const int l_ = PLOC(n); if (l_ >= 0) C3D_BoolUnifSet(GPU_VERTEX_SHADER, l_, v); } while (0)
	const int lproj = PLOC("proj"), lpal = PLOC("pal");
	PFV(lproj, 0, 0.f, 1.f, 0.f, 0.f);          // screen tilt, no projection
	PFV(lproj, 1, -1.f, 0.f, 0.f, 0.f);
	PFV(lproj, 2, 0.f, 0.f, 1.f, 0.f);
	PFV(lproj, 3, 0.f, 0.f, 0.f, 1.f);
	const int nmat = full ? 12 : 1;
	for (int m = 0; m < nmat; ++m) {            // identity palette matrices
		PFV(lpal, m * 3 + 0, 1.f, 0.f, 0.f, 0.f);
		PFV(lpal, m * 3 + 1, 0.f, 1.f, 0.f, 0.f);
		PFV(lpal, m * 3 + 2, 0.f, 0.f, 1.f, 0.f);
	}
	if (!full) return;
	const int ltgr = PLOC("tgr"), ltgb = PLOC("tgb");
	for (int u = 0; u < 3; ++u) {
		PFV(ltgr, u * 3 + 0, 1.f, 0.f, 0.f, 0.f);
		PFV(ltgr, u * 3 + 1, 0.f, 1.f, 0.f, 0.f);
		PFV(ltgr, u * 3 + 2, u == 0 ? 1.f : 0.f, u == 1 ? 1.f : 0.f, u == 2 ? 1.f : 0.f, 0.f);
		PFV(ltgb, u, 0.f, 0.f, 0.f, 0.f);
	}
	const int llp = PLOC("lpos"), lld = PLOC("ldir"), llc = PLOC("lcol"), lla = PLOC("lata"), llk = PLOC("latk");
	for (int k = 0; k < 4; ++k) {
		PFV(llp, k, 0.f, 0.f, 1.f, 1.f);
		PFV(lld, k, 0.f, 0.f, -1.f, 0.f);
		PFV(llc, k, 1.f, 1.f, 1.f, 1.f);
		PFV(lla, k, 1.f, 0.f, 0.f, 0.f);
		PFV(llk, k, 1.f, 0.f, 0.f, 0.f);
	}
	PFV(PLOC("ambc"), 0, 0.3f, 0.3f, 0.3f, 1.f);
	PFV(PLOC("matc"), 0, 1.f, 1.f, 1.f, 1.f);
	PFV(PLOC("diffsel"), 0, 1.f, 0.f, 0.f, 0.f);
	PBOOL("chanLit", lit); PBOOL("matVtx", true); PBOOL("aMatVtx", true); PBOOL("ambVtx", false);
	PBOOL("lon0", lit); PBOOL("lon1", false); PBOOL("lon2", false); PBOOL("lon3", false);
	#undef PLOC
	#undef PFV
	#undef PBOOL
}

void probe_frame(shaderProgram_s* prog, bool full, bool lit, int frameNo)
{
	if (frameNo < 2) CTR_TRACE("probe: frame %d begin", frameNo);
	C3D_FrameBegin(0);                      // waits for the GPU to finish the previous frame
	C3D_RenderTargetClear(sTarget, C3D_CLEAR_ALL, 0x000000FFu, 0);
	C3D_FrameDrawOn(sTarget);
	C3D_BindProgram(prog);
	for (int i = 0; i < GPU_NSTAGE; ++i) C3D_TexEnvInit(C3D_GetTexEnv(i));
	C3D_TexEnvSrc(C3D_GetTexEnv(0), C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
	C3D_TexEnvFunc(C3D_GetTexEnv(0), C3D_Both, GPU_REPLACE);
	C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
	C3D_CullFace(GPU_CULL_NONE);
	C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	C3D_AlphaTest(false, GPU_ALWAYS, 0);
	probe_uniforms(prog, full, lit);
	BufInfo_Init(&sBuf);
	const int rc = BufInfo_Add(&sBuf, sProbeBuf, sizeof(GpuVtx), 7, 0x6543210);
	C3D_SetBufInfo(&sBuf);
	if (frameNo < 2) CTR_TRACE("probe: draw (buf phys %08lX rc %d)", (unsigned long)osConvertVirtToPhys(sProbeBuf), rc);
	C3D_DrawElements(GPU_TRIANGLES, 6, C3D_UNSIGNED_SHORT, sProbeBuf + 512);
	C3D_FrameEnd(GX_CMDLIST_FLUSH);
	if (frameNo < 2) CTR_TRACE("probe: frame %d queued", frameNo);
}

void probe_free_progs(void)
{
	for (int i = 0; i < 16; ++i) {
		if (sPP[i].dvlb) { shaderProgramFree(&sPP[i].prog); DVLB_Free(sPP[i].dvlb); sPP[i].dvlb = NULL; }
	}
	if (sProbeBuf) { linearFree(sProbeBuf); sProbeBuf = NULL; }
}

} // namespace

static bool probe_early_deny(void)
{
	probe_load();
	bool bad = sPSState[PS_REAL] == 'H' || sPSState[PS_REAL_LIT] == 'H' || sPSState[PS_GAME] == 'H';
	for (int b = 0; b < PS_RAW; ++b) if ((kPS[PS_REAL].needOk & PB(b)) && sPSState[b] == 'H') bad = true;
	if (bad) {
		printf("[probe] an earlier GPU check froze: using the CPU renderer\n");
		fflush(stdout);
		fprintf(stderr, "\nGPU check: not safe on this setup (see gpuprobe.txt). Using the CPU renderer.\n");
	}
	return bad;
}

static bool probe_run_raw(void)
{
	probe_load();
	bool pending = false;
	for (int i = 0; i < PS_RAW; ++i) if (sPSState[i] == ' ') pending = true;
	if (!pending) {
		const bool ok = sPSState[PS_REAL] == 'o' && sPSState[PS_REAL_LIT] == 'o' && sPSState[PS_GAME] != 'H';
		printf("[probe] earlier result: %s\n", ok ? "GPU path allowed" : "GPU path NOT allowed");
		fflush(stdout);
		if (!ok) fprintf(stderr, "\nGPU check: not safe on this setup (see gpuprobe.txt). Using the CPU renderer.\n");
		return ok;
	}

	fprintf(stderr, "\nGPU safety check (a few seconds)...\n");
	sProbeBuf = (uint8_t*)linearAlloc(1024);
	if (!sProbeBuf) { printf("[probe] no memory\n"); return true; }
	memset(sProbeBuf, 0, 1024);
	GpuVtx* v = (GpuVtx*)sProbeBuf;
	st_vtx(v[0], -0.6f, 0.6f, -0.5f, C_RED, 0, 0);
	st_vtx(v[1], 0.6f, 0.6f, -0.5f, C_GREEN, 0, 0);
	st_vtx(v[2], 0.6f, -0.6f, -0.5f, C_BLUE, 0, 0);
	st_vtx(v[3], -0.6f, -0.6f, -0.5f, C_WHITE, 0, 0);
	memcpy(sProbeBuf + 512, kQuadIdx, sizeof(kQuadIdx));
	GSPGPU_FlushDataCache(sProbeBuf, 1024);

	for (int i = 0; i < gProbeCount && i < 16; ++i) {
		sPP[i].dvlb = DVLB_ParseFile((u32*)gProbeData[i], (u32)gProbeSize[i]);
		if (!sPP[i].dvlb) { printf("[probe] cannot parse probe shader %d\n", i); continue; }
		shaderProgramInit(&sPP[i].prog);
		shaderProgramSetVsh(&sPP[i].prog, &sPP[i].dvlb->DVLE[0]);
	}

	for (int i = 0; i < PS_RAW; ++i) {
		if (sPSState[i] != ' ') continue;
		// gates: an earlier stage that froze (or was skipped) means this one would freeze too / is not needed
		bool run = true;
		for (int b = 0; b < PS_RAW; ++b) {
			if ((kPS[i].needOk & PB(b)) && sPSState[b] != 'o') run = false;
			if ((kPS[i].needBad & PB(b)) && sPSState[b] != 'H') run = false;
		}
		shaderProgram_s* prog = NULL;
		if (run) {
			if (!kPS[i].variant) prog = &sProg;
			else for (int k = 0; k < gProbeCount && k < 16; ++k)
				if (strcmp(gProbeName[k], kPS[i].variant) == 0 && sPP[k].dvlb) prog = &sPP[k].prog;
		}
		if (!prog) { probe_mark(i, 'S'); printf("[probe] stage %d '%s' skipped\n", i, kPS[i].name); continue; }

		fprintf(stderr, "  check %d/%d: %s ...", i + 1, PS_COUNT, kPS[i].name);
		printf("[probe] stage %d '%s' starting\n", i, kPS[i].name);
		fflush(stdout); fflush(stderr);
		CTR_TRACE("probe: stage %s", kPS[i].name);
		probe_mark(i, 'b');
		for (int f = 0; f < PROBE_FRAMES; ++f) { ++gCtrFrame; probe_frame(prog, kPS[i].full, kPS[i].lit, f); }
		C3D_FrameBegin(0);                            // waits until the GPU has really finished the last frame
		C3D_FrameDrawOn(sTarget);
		C3D_FrameEnd(0);
		probe_mark(i, 'o');
		fprintf(stderr, " ok\n");
		printf("[probe] stage %d '%s' ok\n", i, kPS[i].name);
		fflush(stdout);
	}

	// leave citro3d in the state ctr_gpu_init expects
	C3D_BindProgram(&sProg);
	C3D_SetAttrInfo(&sAttr);
	probe_free_progs();

	const bool ok = sPSState[PS_REAL] == 'o' && sPSState[PS_REAL_LIT] == 'o';
	printf("[probe] result: %s\n", ok ? "GPU path allowed" : "GPU path NOT allowed");
	fflush(stdout);
	if (!ok) fprintf(stderr, "\nGPU check: a shader feature is not safe here (details in gpuprobe.txt). Using the CPU renderer.\n");
	return ok;
}

static void probe_gamepath(void)
{
	if (sPSState[PS_GAME] != ' ') return;
	fprintf(stderr, "  check %d/%d: gamepath ...", PS_COUNT, PS_COUNT);
	printf("[probe] stage %d 'gamepath' starting\n", PS_GAME);
	fflush(stdout); fflush(stderr);
	CTR_TRACE("probe: stage gamepath");
	probe_mark(PS_GAME, 'b');
	for (int f = 0; f < PROBE_FRAMES; ++f) {
		++gCtrFrame;
		ctr_gpu_set_clear(true, 0x303030FFu);
		st_stage_s1(NULL, NULL);
		ctr_gpu_frame_end();
	}
	ctr_gpu_set_clear(false, 0);
	ctr_gpu_frame_begin();                            // waits for the GPU
	ctr_gpu_frame_end();
	probe_mark(PS_GAME, 'o');
	fprintf(stderr, " ok\n");
	printf("[probe] stage 'gamepath' ok\n");
	fflush(stdout);
	ctr_gpu_set_clear(true, 0x000000FFu);
}

static void probe_teardown(void)
{
	probe_free_progs();
	C3D_Fini();
	if (sDvlb) { shaderProgramFree(&sProg); DVLB_Free(sDvlb); sDvlb = NULL; }
	sTarget = NULL;
	sOk = false;
}

void ctr_gpu_shutdown(void)
{
	if (!sOk) return;
	if (sInFrame) { C3D_FrameEnd(0); sInFrame = false; }
	run_deferred_frees();
	C3D_Fini();
	sOk = false;
}


// ------------------------------------------------------------------------------------------
// the bottom screen: plain coloured triangles in 320x240 screen pixels, drawn after the game's frame

extern "C" __attribute__((weak)) void ctr_bottom_hook(void) {}

bool ctr_gpu_on_main_thread(void)
{
	u32 tid = 0;
	svcGetThreadId(&tid, CUR_THREAD_HANDLE);
	return sOk && tid == sMainThreadId;
}

static bool bottom_target_begin(uint32_t clearRgba);

bool ctr_gpu_bottom_begin(uint32_t clearRgba)
{
	if (!sOk) return false;
	if (!sRt && !sInFrame) return false;
	u32 tid = 0;
	svcGetThreadId(&tid, CUR_THREAD_HANDLE);
	if (tid != sMainThreadId) return false;   // the loading-screen thread presents too; the game data is not safe then
	if (sRt) {
		// render thread: the worker makes the target (the first time) and draws there; the draws below are recorded
		if (sBottomFailed) return false;
		sFeBottom = true;
		ctr_rt_emit_bottom_begin(clearRgba);
		return true;
	}
	return bottom_target_begin(clearRgba);
}

void ctr_gpu_rt_bottom_begin(uint32_t clearRgba) { bottom_target_begin(clearRgba); }

// makes the bottom target the first time, clears it and draws on it from now on; false = no bottom target
static bool bottom_target_begin(uint32_t clearRgba)
{
	if (!sBottom && !sBottomTried) {
		sBottomTried = true;
		sBottom = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, GPU_RB_DEPTH16);
		if (sBottom) {
			// From now on the GPU owns the bottom screen: two buffers, so a picture is never shown half-copied
			// (citro3d swaps them only on frames that drew the bottom screen).
			gfxSetDoubleBuffering(GFX_BOTTOM, true);
			// the bottom framebuffer is RGB565 (set up for the text console at start-up)
			const u32 xfer = GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
			                 GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
			                 GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);
			C3D_RenderTargetSetOutput(sBottom, GFX_BOTTOM, GFX_LEFT, xfer);
			printf("[gpu] bottom screen target ready\n");
		} else { printf("[gpu] bottom screen target failed (no VRAM)\n"); sBottomFailed = true; }
	}
	if (!sBottom) return false;
	batch_flush();
	C3D_RenderTargetClear(sBottom, C3D_CLEAR_ALL, clearRgba, 0);
	C3D_FrameDrawOn(sBottom);
	sTW = 240; sTH = 320; sSW = 320; sSH = 240;
	sLastValid = false;
	return true;
}

void ctr_gpu_bottom_tris(const BotVtx* v, int n)
{
	if (!sOk || n < 3) return;
	if (sRt ? !sFeBottom : (!sBottom || sSW != 320)) return;   // (render thread: drawn by the worker, see below)
	n -= n % 3;
	if (n > 60000) n = 60000;
	GpuVtx* dv = (GpuVtx*)ctr_gpu_alloc_stream(sizeof(GpuVtx) * (size_t)n);
	uint16_t* di = (uint16_t*)ctr_gpu_alloc_stream(sizeof(uint16_t) * (size_t)n);
	if (!dv || !di) return;
	memset(dv, 0, sizeof(GpuVtx) * (size_t)n);
	for (int i = 0; i < n; ++i) {
		dv[i].pos[0] = v[i].x / 160.f - 1.f; dv[i].pos[1] = 1.f - v[i].y / 120.f; dv[i].pos[2] = -0.5f;
		dv[i].nrm[2] = 1.f;
		const uint32_t c = v[i].abgr;
		dv[i].col[0] = (uint8_t)c; dv[i].col[1] = (uint8_t)(c >> 8); dv[i].col[2] = (uint8_t)(c >> 16); dv[i].col[3] = (uint8_t)(c >> 24);
		di[i] = (uint16_t)i;
	}
	GpuState s;
	memset(&s, 0, sizeof(s));
	s.proj[0] = 1; s.proj[5] = 1; s.proj[10] = 1; s.proj[15] = 1;
	s.vpX = 0; s.vpY = 0; s.vpW = 320; s.vpH = 240;
	s.scEn = 1; s.scL = 0; s.scT = 0; s.scR = 320; s.scB = 240;
	s.zFunc = 7; s.colMask = GPU_WRITE_COLOR;
	s.blendKind = 1; s.bsrc = 4; s.bdst = 5;            // source alpha over
	s.atFunc = GPU_ALWAYS;
	s.chan.matVtx = 1; s.chan.aMatVtx = 1;
	for (int k = 0; k < 4; ++k) s.chan.mat[k] = 1.0f;
	s.tev.nstage = 1;
	s.tev.st[0].srcRgb = s.tev.st[0].srcAlpha = (uint16_t)GPU_TEVSOURCES(GPU_PRIMARY_COLOR, 0, 0);
	s.tev.st[0].funcRgb = s.tev.st[0].funcAlpha = GPU_REPLACE;
	s.tev.st[0].color = 0xFFFFFFFFu;
	for (int u = 0; u < GPU_NUNIT; ++u) {
		s.tev.unitMap[u] = -1; s.tev.unitCoord[u] = -1; s.tex[u] = NULL;
		s.tg[u].row0[0] = 1.0f; s.tg[u].row1[1] = 1.0f;
	}
	GpuPalette pal; pal.n = 1;
	memset(pal.m, 0, sizeof(pal.m));
	pal.m[0][0] = 1; pal.m[0][5] = 1; pal.m[0][10] = 1;
	GpuGeom g; g.v = dv; g.idx = di; g.nv = n; g.ni = n;
	if (sRt) ctr_rt_emit_bottom_draw(s, pal, g);
	else ctr_gpu_draw(s, pal, g);
}

void ctr_gpu_bottom_textured(GpuTexture* t, const BotTVtx* v, int n, int clipL, int clipT, int clipR, int clipB)
{
	if (!sOk || n < 3) return;
	if (sRt ? !sFeBottom : (!sBottom || sSW != 320)) return;   // (render thread: drawn by the worker, see below)
	n -= n % 3;
	if (n > 60000) n = 60000;
	GpuVtx* dv = (GpuVtx*)ctr_gpu_alloc_stream(sizeof(GpuVtx) * (size_t)n);
	uint16_t* di = (uint16_t*)ctr_gpu_alloc_stream(sizeof(uint16_t) * (size_t)n);
	if (!dv || !di) return;
	memset(dv, 0, sizeof(GpuVtx) * (size_t)n);
	for (int i = 0; i < n; ++i) {
		dv[i].pos[0] = v[i].x / 160.f - 1.f; dv[i].pos[1] = 1.f - v[i].y / 120.f; dv[i].pos[2] = -0.5f;
		dv[i].nrm[2] = 1.f;
		const uint32_t c = v[i].abgr;
		dv[i].col[0] = (uint8_t)c; dv[i].col[1] = (uint8_t)(c >> 8); dv[i].col[2] = (uint8_t)(c >> 16); dv[i].col[3] = (uint8_t)(c >> 24);
		dv[i].tc[0][0] = v[i].u; dv[i].tc[0][1] = v[i].v;
		di[i] = (uint16_t)i;
	}
	GpuState s;
	memset(&s, 0, sizeof(s));
	s.proj[0] = 1; s.proj[5] = 1; s.proj[10] = 1; s.proj[15] = 1;
	s.vpX = 0; s.vpY = 0; s.vpW = 320; s.vpH = 240;
	if (clipL < 0) clipL = 0;
	if (clipT < 0) clipT = 0;
	if (clipR > 320) clipR = 320;
	if (clipB > 240) clipB = 240;
	s.scEn = 1; s.scL = clipL; s.scT = clipT; s.scR = clipR; s.scB = clipB;
	s.zFunc = 7; s.colMask = GPU_WRITE_COLOR;
	s.blendKind = 1; s.bsrc = 4; s.bdst = 5;            // source alpha over
	s.atFunc = GPU_ALWAYS;
	s.chan.matVtx = 1; s.chan.aMatVtx = 1;
	for (int k = 0; k < 4; ++k) s.chan.mat[k] = 1.0f;
	s.tev.nstage = 1;
	for (int u = 0; u < GPU_NUNIT; ++u) {
		s.tev.unitMap[u] = -1; s.tev.unitCoord[u] = -1; s.tex[u] = NULL;
		s.tg[u].row0[0] = 1.0f; s.tg[u].row1[1] = 1.0f;
	}
	s.tg[0].selTc[0] = 1.0f;
	if (t) {
		s.tev.st[0].srcRgb = s.tev.st[0].srcAlpha = (uint16_t)GPU_TEVSOURCES(GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
		s.tev.st[0].funcRgb = s.tev.st[0].funcAlpha = GPU_MODULATE;
		s.tev.unitMap[0] = 0; s.tev.unitCoord[0] = 0;
		s.tex[0] = t;
	} else {
		s.tev.st[0].srcRgb = s.tev.st[0].srcAlpha = (uint16_t)GPU_TEVSOURCES(GPU_PRIMARY_COLOR, 0, 0);
		s.tev.st[0].funcRgb = s.tev.st[0].funcAlpha = GPU_REPLACE;
	}
	s.tev.st[0].color = 0xFFFFFFFFu;
	GpuPalette pal; pal.n = 1;
	memset(pal.m, 0, sizeof(pal.m));
	pal.m[0][0] = 1; pal.m[0][5] = 1; pal.m[0][10] = 1;
	GpuGeom g; g.v = dv; g.idx = di; g.nv = n; g.ni = n;
	if (sRt) ctr_rt_emit_bottom_draw(s, pal, g);
	else ctr_gpu_draw(s, pal, g);
}

void ctr_gpu_bottom_end(void)
{
	if (sRt && !ctr_gpu_rt_on_worker()) {
		if (!sFeBottom) return;
		sFeBottom = false;
		ctr_rt_emit_bottom_end();
		return;
	}
	if (!sOk || sSW != 320) return;
	batch_flush();
	sTW = TARGET_W; sTH = TARGET_H; sSW = SCREEN_W; sSH = SCREEN_H;
	C3D_FrameDrawOn(sTarget);
	sLastValid = false;
}

// worker: a bottom-screen draw the front end recorded (nothing if the target could not be made)
void ctr_gpu_rt_bottom_draw(const GpuState& s, const GpuPalette& pal, const GpuGeom& g)
{
	if (!sOk || !sBottom || sSW != 320) return;
	ctr_gpu_draw(s, pal, g);
}

void ctr_gpu_rt_bottom_end(void) { ctr_gpu_bottom_end(); }
