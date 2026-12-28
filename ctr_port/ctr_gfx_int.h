// Internal types shared by the software renderer (ctr_gfx.cpp = GX state,
// display lists, vertex shading; ctr_raster.cpp = triangle rasterizer + present).
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef uint32_t Pix; // 0xAABBGGRR (R in the low byte)

enum {
	RT_W = 320,   // internal render target (4:3, centred on the 400x240 top screen)
	RT_H = 240,
	SCR_W = 400,
	SCR_H = 240,
	NATTR = 20,   // col0[4] col1[4] tc0..3 (s,t,q)
	MAXSTG = 16,
	MAXSAMP = 8,
	MAXPL = 40
};

struct Vtx {
	float c[4];        // clip space x,y,z,w
	float a[NATTR];    // attributes (see above)
	float sx, sy, sz, iw; // screen space (filled by the rasterizer)
};

struct TexImg {
	uint32_t* px;  // ABGR8888, row-major
	int w, h;
	uint8_t wrapS, wrapT; // 0 clamp, 1 repeat, 2 mirror
	bool pow2w, pow2h;
	struct GpuTexture* gpu; // GPU copy (3DS GPU renderer); px is null then
};

struct TevStageC {
	uint8_t cc[4], ca[4];
	uint8_t cop, cbias, cscale, cclamp, cout;
	uint8_t aop, abias, ascale, aclamp, aout;
	int8_t ras;    // -1 none, 0, 1
	int8_t samp;   // sampler index or -1
	uint8_t rasSwap, texSwap;
	int16_t kc[3];
	int16_t ka;
};

struct Sampler {
	const TexImg* tex; // may be null (treated as white)
	int plane;         // first plane (s', t', [q'])
	bool proj;
};

enum { FM_GENERIC = 0, FM_PASS, FM_MOD, FM_REPL };

struct RasterCtx {
	int cx0, cy0, cx1, cy1;            // scissor ∩ screen, [x0,x1) [y0,y1)
	float vpCx, vpCy, vpHx, vpHy;      // viewport transform (screen px)
	bool zEn; uint8_t zFunc; bool zUpd;
	bool colUpd, alphaUpd;
	uint8_t cull;                      // GX_CULL_*
	uint8_t blendKind;                 // 0 none, 1 src/invsrc alpha, 2 additive, 3 general, 4 subtract
	uint8_t bsrc, bdst;
	bool alphaTest;
	uint8_t alphaPass[256];
	int npl;
	uint8_t plKind[MAXPL];             // 0 z, 1 iw, 2 attr, 3 attr*iw
	uint8_t plIdx[MAXPL];
	int plCol0, plCol1;                // plane base of col0 / col1 (-1 if unused)
	int fastMode;
	int fastSamp;                      // sampler index for fast modes (-1 none)
	int fastRas;                       // 0/1/-1
	int nstg; TevStageC stg[MAXSTG];
	int nsamp; Sampler samp[MAXSAMP];
	int tevReg[4][4];
	uint8_t swap[4][4];
	uint32_t sig;                      // identifies this material set-up in the profile table
	// Colour channel 1 for the GPU combiner, which only gets channel 0 from the vertex shader:
	// 0 = approximate with channel 0, 1 = the constant col1[], 2 = zero (a specular highlight we cannot light)
	uint8_t col1Kind, a1Kind;
	int16_t col1[4];
};

struct RasterStats {
	unsigned tris, trisDrawn, pixels, spans;
	unsigned pxMode[4], triMode[4];    // by fast mode (FM_GENERIC/PASS/MOD/REPL)
};

extern Pix*   gColor;   // gRtW*gRtH (compact rows)
extern float* gDepth;   // gRtW*gRtH, 0 near .. 1 far
extern int gRtW, gRtH;  // current render size (<= RT_W x RT_H); changes only between frames
extern RasterStats gRStats;

bool raster_init(void);
void raster_set_size(int w, int h); // call between frames; the caller clears afterwards
void raster_clear(Pix color, float z);
void raster_tri(const RasterCtx& C, const Vtx& a, const Vtx& b, const Vtx& c);
// Copies the colour buffer into the 3DS top-screen back buffer (3DS) or into a
// host snapshot (tests). Returns false if no target is available.
void raster_present(void);
