// GPU (PICA200) back end of the GX renderer.
//
//   ctr_gfx.cpp      GX state tables, display-list decoding, texture decoding; builds the
//                    plain-data structs below
//   ctr_gpu_tev.cpp  GX TEV stages -> PICA texture-combiner stages (pure logic, tested on the PC)
//   ctr_gpu.cpp      citro3d: render target, shader, textures, state, draw calls
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "ctr_gfx_int.h"

enum {
	GPU_PAL_MAX = 12,   // matrices per draw (palette entries in the vertex shader)
	GPU_NLIGHT = 4,
	GPU_NUNIT = 3,      // PICA texture units
	GPU_NSTAGE = 6      // PICA combiner stages
};

// One vertex as gx_vs.v.pica reads it (56 bytes, all attributes in one interleaved buffer).
struct GpuVtx {
	float pos[3];
	float nrm[3];
	uint8_t col[4];
	float idx;          // first palette register of this vertex's matrix (3 * palette index)
	float tc[3][2];
};

// Expanded geometry, indexed triangle list. Lives in linear memory.
struct GpuGeom {
	GpuVtx* v;
	uint16_t* idx;
	int nv, ni;
};

struct GpuTexture;      // opaque: texture memory + bookkeeping (ctr_gpu.cpp)

// One PICA texture-combiner stage. Numeric values are the libctru GPU_* enums.
struct PicaStage {
	uint16_t srcRgb, srcAlpha;   // GPU_TEVSOURCES(a, b, c)
	uint16_t opRgb, opAlpha;     // GPU_TEVOPERANDS(a, b, c)
	uint8_t funcRgb, funcAlpha;  // GPU_COMBINEFUNC
	uint8_t scaleRgb, scaleAlpha; // GPU_TEVSCALE (0 = x1, 1 = x2, 2 = x4)
	uint32_t color;              // constant colour of the stage, 0xAABBGGRR
};

struct GpuTev {
	int nstage;
	PicaStage st[GPU_NSTAGE];
	int unitMap[GPU_NUNIT];      // GX texmap that feeds PICA texture unit i (-1 = unused)
	int unitCoord[GPU_NUNIT];    // GX texture-coordinate set that unit i samples
	uint8_t bufMask;             // M82: PICA stages 0-3 whose colour output goes to the combiner buffer (GX TEV registers)
	uint8_t padBuf[3];           // (explicit, zeroed: GpuTev is compared with memcmp)
	int unsupported;             // number of things that could not be expressed (for the log)
	uint32_t note;               // bit mask describing what was unsupported (see ctr_gpu_tev.cpp)
};

// ---- ctr_gpu_tev.cpp --------------------------------------------------------------
// Builds the combiner program for the material in C (stages + samplers + TEV registers).
// samplerMap[i] / samplerCoord[i] give, for sampler i of C, the GX texmap and texcoord set.
void gpu_map_tev(const RasterCtx& C, const int* samplerMap, const int* samplerCoord, GpuTev& out);

// ---- ctr_gpu.cpp ------------------------------------------------------------------
struct GpuLight { float pos[3], ndir[3], col[3], a[3], k[3]; };

struct GpuChan {
	int lit, matVtx, aMatVtx, ambVtx;
	float amb[3], mat[4];
	float diffUseN, diffConst;
	int nlight;
	GpuLight light[GPU_NLIGHT];
};

struct GpuTexgen {                  // per PICA texture unit
	float row0[4], row1[4];         // 2x4 matrix applied to the selected input
	float selTc[3];                 // weights of vertex texcoord sets 0..2
	float selPos, selNrm;           // weights of view position / view normal
};

// Everything that is not the geometry itself. Plain data: compared with memcmp to skip redundant hardware writes.
struct GpuState {
	float proj[16];                 // GX projection (clip z in [-w, 0]), row major; the screen tilt is applied by ctr_gpu.cpp
	int vpX, vpY, vpW, vpH;         // viewport in logical screen pixels (400x240, origin top left)
	int scEn, scL, scT, scR, scB;   // scissor box in logical screen pixels, right/bottom exclusive
	int cull;                       // GX_CULL_*: 0 none, 1 front (clockwise on screen), 2 back (counter-clockwise), 3 all
	int zEn, zFunc, zWrite;         // GX compare enum values
	int colMask;                    // GPU_WRITE_* bits (colour + alpha)
	int blendKind;                  // 0 off, 1 add, 2 subtract (dst - src)
	int bsrc, bdst;                 // GX blend factors
	int atEn, atFunc, atRef;        // alpha test, GPU_TESTFUNC value
	GpuTev tev;
	GpuChan chan;
	GpuTexgen tg[GPU_NUNIT];
	GpuTexture* tex[GPU_NUNIT];
	uint8_t wrapS[GPU_NUNIT], wrapT[GPU_NUNIT]; // GX wrap enum (0 clamp, 1 repeat, 2 mirror)
	int fogOn;                      // the game's linear distance fog (perspective draws only)
	float fogStart, fogEnd;         // eye-space distances where fog starts / is complete
	uint32_t fogColor;              // 0x00BBGGRR
};

struct GpuPalette {
	int n;
	float m[GPU_PAL_MAX][12];       // 3x4 view matrices, row major
};

// life cycle
bool ctr_gpu_init(void);            // false -> caller keeps using the CPU renderer
bool ctr_gpu_active(void);
void ctr_gpu_frame_begin(void);     // starts the frame on demand
void ctr_gpu_frame_end(void);       // submits and swaps
void ctr_gpu_set_clear(bool doClear, uint32_t rgba /*0xRRGGBBAA*/); // what GXCopyDisp asked for, applied when the next frame starts

// memory for geometry (linear memory). Static arena survives frames until cleared; the stream arena is per frame.
void* ctr_gpu_alloc_static(size_t bytes);
void* ctr_gpu_alloc_stream(size_t bytes);
void ctr_gpu_flush_range(const void* p, size_t bytes);
void ctr_gpu_static_reset(void);    // drop all static geometry at the next frame start
uint32_t ctr_gpu_static_generation(void); // changes whenever the static arena was really reset
size_t ctr_gpu_static_free(void);
size_t ctr_gpu_static_size(void);
bool ctr_gpu_static_pending(void);  // a reset was asked for and happens when the next frame starts

// textures: rgba = 0xAABBGGRR pixels, w*h, row major, top row first
GpuTexture* ctr_gpu_tex_create(const uint32_t* rgba, int w, int h);
GpuTexture* ctr_gpu_tex_create_4bit(const uint32_t* rgba, int w, int h);   // 4 bits a channel (IA4/I4 images): RGBA4
void ctr_gpu_tex_update(GpuTexture* t, const uint32_t* rgba, int w, int h);
void ctr_gpu_tex_free(GpuTexture* t);   // deferred until the GPU is done with the frame
void ctr_gpu_tex_size(const GpuTexture* t, int* potW, int* potH, int* w, int* h);
size_t ctr_gpu_tex_bytes(const GpuTexture* t);

// drawing
void ctr_gpu_draw(const GpuState& s, const GpuPalette& pal, const GpuGeom& g);

// the bottom screen: begin (clears it; false = not available now), plain coloured triangles in 320x240 screen pixels
// (triangle list), end. Only from inside a frame, on the main thread (see ctr_radar.cpp).
struct BotVtx { float x, y; uint32_t abgr; };
bool ctr_gpu_on_main_thread(void);
bool ctr_gpu_bottom_begin(uint32_t clearRgba /*0xRRGGBBAA*/);
void ctr_gpu_bottom_tris(const BotVtx* v, int n);
void ctr_gpu_bottom_end(void);
// textured (or, with t == NULL, plain) triangles on the bottom screen, modulated by the vertex colour; u, v in 0..1 of
// the texture's own size. Clipped to the box (screen pixels, right/bottom exclusive).
struct BotTVtx { float x, y, u, v; uint32_t abgr; };
void ctr_gpu_bottom_textured(GpuTexture* t, const BotTVtx* v, int n, int clipL, int clipT, int clipR, int clipB);
void ctr_gpu_stats(unsigned* draws, unsigned* verts, unsigned* tris);
void ctr_gpu_report(void);          // one log line: memory use, command buffer peak, dropped draws
void ctr_gpu_shutdown(void);
void ctr_gpu_selftest(void);       // shows known test pictures, one per stage (A = next, START = skip); text goes to the bottom screen

// ---- render thread ("fast mode", gfx.txt renderthread=1, see ctr_rt.inc) -------------------------------------------
// The game's thread (the "front end") records each frame; a worker thread on another core does everything that talks to
// citro3d. Off (the default) nothing below is used and the back end behaves exactly as before.
//
// Front end owns: the static arena (allocation and reset), its half of the stream arena, texture creation.
// Worker owns: citro3d, frames, draws, the batch buffers, texture frees and replacements, the bottom-screen target.
struct GpuRtFrame {                 // one recorded frame, as handed to the worker
	uint32_t staticLo, staticHi;    // static-arena bytes the front end wrote during the frame (the worker flushes them)
	int half;                       // stream-arena slot the frame's data ends in
	uint32_t streamUsed;            // bytes of it the front end wrote
	uint32_t used[4];               // bytes the front end wrote in each slot (a frame may spill over into a second)
	int clearDo; uint32_t clearRgba; // GXCopyDisp's clear request for this frame (0xRRGGBBAA)
};
struct GpuTexUpdate { uint32_t opaque[24]; };   // new pixels for a texture, made on the front end (see ctr_gpu.cpp)

// front end
bool ctr_gpu_rt_enable(int kickEvery);          // between frames, once; false = stays single-threaded
void ctr_gpu_get_clear(int* doClear, uint32_t* rgba);
void ctr_gpu_rt_fe_close(GpuRtFrame& f);        // the frame just recorded
void ctr_gpu_rt_fe_open(unsigned frame);        // frame number `frame` starts; the worker has finished frame - 2
void ctr_gpu_rt_set_waiter(void (*waitBegun)(unsigned));   // how the front end waits for the GPU when it must
// worker
void ctr_gpu_rt_worker_attach(void);            // first thing on the worker thread
bool ctr_gpu_rt_on_worker(void);
void ctr_gpu_rt_frame_begin(const GpuRtFrame& f);  // waits for the GPU to finish the previous frame
void ctr_gpu_rt_frame_end(void);                // submits and swaps
void ctr_gpu_rt_bottom_begin(uint32_t clearRgba);
void ctr_gpu_rt_bottom_draw(const GpuState& s, const GpuPalette& pal, const GpuGeom& g);
void ctr_gpu_rt_bottom_end(void);
void ctr_gpu_tex_apply_update(GpuTexture* t, const GpuTexUpdate& u);
void ctr_gpu_rt_stats(unsigned* kicks, unsigned* frames, double* waitGpuMs, double* workMs);   // since the last call
void ctr_gpu_set_apt_callback(void (*fn)(int type));
void ctr_gpu_rt_shutdown(void);                    // the worker has ended: wait (bounded) until the GPU is idle   // HOME menu / sleep (APT_HookType values), see ctr_gpu.cpp
// implemented by ctr_gfx.cpp: the front end's GPU calls that have to wait for the worker
void ctr_rt_emit_bottom_begin(uint32_t clearRgba);
void ctr_rt_emit_bottom_draw(const GpuState& s, const GpuPalette& pal, const GpuGeom& g);
void ctr_rt_emit_bottom_end(void);
void ctr_rt_emit_tex_free(GpuTexture* t);
void ctr_rt_emit_tex_update(GpuTexture* t, const GpuTexUpdate& u);
