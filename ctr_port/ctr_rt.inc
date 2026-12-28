// Render thread ("fast mode"): gfx.txt renderthread=1. Included into ctr_gfx.cpp (its anonymous namespace) after
// ctr_gfx_gpu.inc. Off by default; with it off nothing here runs and the renderer is exactly the single-thread one.
//
// Why: in heavy scenes a frame took ~71 ms on one core: ~19 ms game update, ~9 ms the game's own draw traversal and
// ~36 ms of this port's renderer. The GPU alone needs 20-28 ms. Moving the renderer's back half to another core lets
// the game run its next frame while the last one is being drawn.
//
//   front end (the game's thread)            worker (core 2; core 1 with a raised time limit if core 2 is refused)
//   -----------------------------            -----------------------------------------------------------------------
//   everything that reads game memory:       owns the GX render state (TEV, channels, lights, matrices, pipeline);
//   display-list lookup / recording,         replays the commands: build_ctx, the TEV mapping, gpu_build_state, the
//   indexed matrix loads (copied now),       palettes and every citro3d call, frame begin and end included
//   texture decoding and creation,
//   immediate-mode chunks, the bottom
//   screen. Each state setter's arguments
//   are copied into the command stream.
//
// Synchronisation: at most one frame in flight. GXCopyDisp hands the recorded frame over once the worker has finished
// the one before. The worker begins a frame when the GPU has finished the frame before it; the front end waits for that
// only when it has no free stream slot (three slots since M56, ctr_gpu_rt_fe_open). Memory the worker may still read is freed late:
// display-list tapes go to a graveyard freed when the worker is done with the frame; texture frees and replacements are
// commands. A static-arena reset is applied by the front end two frames later (ctr_gpu_rt_fe_open).
//
// The worker also hands the GPU parts of the frame while it is still working on the rest ("kicks", gfx.txt rtkick=N
// draws, 0 = off), so the GPU draws alongside it instead of starting only when the frame is complete.

enum RtOp {
	RC_NONE = 0,
	RC_PROJ, RC_VIEWPORT, RC_SCISSOR, RC_POSMTX, RC_CURMTX, RC_NRMMTX, RC_TEXMTX, RC_TEXGEN,
	RC_ZMODE, RC_BLEND, RC_CULL, RC_PIPE, RC_COLUPD, RC_ALPHAUPD, RC_ALPHACMP, RC_FOG, RC_FOGALLOW, RC_BOTPASS,
	RC_CHANCTRL, RC_CHANMAT, RC_CHANAMB, RC_LIGHT,
	RC_TEVORDER, RC_NUMTEV, RC_TEVCIN, RC_TEVAIN, RC_TEVCOP, RC_TEVAOP, RC_TEVCOLOR, RC_TEVCOLORS10, RC_KCOLOR,
	RC_KCSEL, RC_KASEL, RC_SWAP, RC_SWAPTBL,
	RC_LOADTEX, RC_TEXFREE, RC_TEXUPD,
	RC_XFRES, RC_REPLAY, RC_DRAW,
	RC_BOTBEGIN, RC_BOTDRAW, RC_BOTEND,
	RC_REPORT,
	RC_NUMCHANS,                             // M69b
	RC_DIAG,                                 // M81: log the next draws' state (pellet colour hunt)
	RC_COUNT
};

static inline uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t colbits(GXColor c) { uint32_t u = 0; memcpy(&u, &c, sizeof(c) < 4 ? sizeof(c) : 4); return u; }
static inline GXColor bitscol(uint32_t u) { GXColor c; memcpy(&c, &u, sizeof(c) < 4 ? sizeof(c) : 4); return c; }
enum { PTRW = (int)((sizeof(void*) + 3) / 4) };   // words a pointer takes in a command
static inline void put_ptr(uint32_t* w, const void* p) { memset(w, 0, PTRW * 4); memcpy(w, &p, sizeof(p)); }
template <class T> static inline T* get_ptr(const uint32_t* w) { T* p; memcpy(&p, w, sizeof(p)); return p; }

// ---------------------------------------------------------------------------
// command blocks: 32 KB each, chained per frame, recycled (front end only touches the pool)
// ---------------------------------------------------------------------------
enum { RT_BLOCK_WORDS = 8188 };
struct RtBlock { RtBlock* next; uint32_t used; uint32_t w[RT_BLOCK_WORDS]; };

struct RtFrameBuf {
	RtBlock* head; RtBlock* tail;
	unsigned blocks; uint32_t words;
	GpuRtFrame gpu;
	void** grave; int ngrave, capGrave;     // memory to free once the worker is done with this frame
};
RtFrameBuf gRtF[2];
RtFrameBuf* gRtCur = &gRtF[0];             // the frame the front end is recording
unsigned gRtFe = 0;                        // its number
RtBlock* gRtPool = 0;
unsigned gRtPoolN = 0, gRtBlocksMade = 0;
unsigned gRtDropped = 0, gRtLeaked = 0;    // commands lost / blocks not deferred for lack of memory (both should stay 0)
// front-end statistics since the last report
uint64_t gRtWaitDoneTk = 0, gRtWaitBegunTk = 0;
uint64_t gRtWords = 0;
unsigned gRtFrames = 0, gRtPeakBlocks = 0;

// The graveyard is also filled from the game's main thread while the loading-screen thread records frames (the game's
// cache flushes drop display lists, see gpu_invalidate_range), so it and the switch to the next frame take this lock.
#ifdef __3DS__
LightLock gRtGraveLock = 1;
#define RT_GRAVE_LOCK() LightLock_Lock(&gRtGraveLock)
#define RT_GRAVE_UNLOCK() LightLock_Unlock(&gRtGraveLock)
#else
#define RT_GRAVE_LOCK() ((void)0)
#define RT_GRAVE_UNLOCK() ((void)0)
#endif
enum { RT_POOL_KEEP = 32 };                // spare blocks kept for the next frames (1 MB); more are given back

static RtBlock* rt_block_get()
{
	if (gRtPool) { RtBlock* b = gRtPool; gRtPool = b->next; --gRtPoolN; return b; }
	RtBlock* b = (RtBlock*)malloc(sizeof(RtBlock));
	if (b) ++gRtBlocksMade;
	return b;
}

// the worker is done with f: blocks back to the pool, deferred memory freed
static void rt_frame_release(RtFrameBuf& f)
{
	for (RtBlock* b = f.head; b; ) {
		RtBlock* n = b->next;
		if (gRtPoolN < RT_POOL_KEEP) { b->next = gRtPool; gRtPool = b; ++gRtPoolN; }
		else { free(b); --gRtBlocksMade; }
		b = n;
	}
	f.head = f.tail = 0; f.blocks = 0; f.words = 0;
	RT_GRAVE_LOCK();
	for (int i = 0; i < f.ngrave; ++i) free(f.grave[i]);
	f.ngrave = 0;
	RT_GRAVE_UNLOCK();
}

static void rt_grave(void* p)
{
	if (!p) return;
	RT_GRAVE_LOCK();
	RtFrameBuf& f = *gRtCur;
	if (f.ngrave == f.capGrave) {
		const int nc = f.capGrave ? f.capGrave * 2 : 512;
		void** g = (void**)realloc(f.grave, sizeof(void*) * (size_t)nc);
		if (!g) { ++gRtLeaked; RT_GRAVE_UNLOCK(); return; }   // cannot defer: leaking is safe, freeing now is not
		f.grave = g; f.capGrave = nc;
	}
	f.grave[f.ngrave++] = p;
	RT_GRAVE_UNLOCK();
}

// ---- front end: dropping state calls that change nothing (M45) ----
// The game sets the whole material again before every object, mostly to exactly what it already is. A setter whose
// arguments equal the last call to the same setter for the same stage / channel / texmap / register is not recorded,
// unless something that writes the same state ran since: overlapping setters invalidate each other's entries
// (fe_invalidate_overlaps), and a display list that writes registers directly, a lost command or a state call this does
// not track starts a new generation (gFeGen). The worker therefore sees fewer commands and rebuilds the draw state only
// when something really changed.
enum { FE_SLOTS = 16, FE_MAXW = 20 };
struct FeEnt { uint32_t gen, opgen, n; uint32_t w[FE_MAXW]; };
FeEnt gFeCache[RC_COUNT][FE_SLOTS];
uint32_t gFeGen = 1;
unsigned gFeSkipped = 0, gFeSent = 0;
// M61: a display list's BP write used to start a new generation (every setter sent again after every list, so the
// worker rebuilt the draw state for nearly every object). Now it only forgets the setters that write the same state
// as that register does on the worker (handle_bp_reg; registers it ignores forget nothing). gfx.txt dlinval=0 = off.
uint32_t gFeOpGen[RC_COUNT];
int gFeDlInval = -1;
unsigned gFeDlBpFull = 0, gFeDlBpFine = 0;
extern "C" int ctr_cfg_int(const char* key, int def);
static void fe_forget_bp(uint32_t hex)
{
	if (gFeDlInval < 0) gFeDlInval = ctr_cfg_int("dlinval", 1) == 1 ? 1 : 0;
	if (!gFeDlInval) { ++gFeGen; ++gFeDlBpFull; return; }
	++gFeDlBpFine;
	const uint32_t reg = (hex >> 24) & 0xFF;
	if (reg == 0x41) { ++gFeOpGen[RC_BLEND]; ++gFeOpGen[RC_PIPE]; ++gFeOpGen[RC_COLUPD]; ++gFeOpGen[RC_ALPHAUPD]; }
	else if (reg >= 0xE0 && reg <= 0xE7) { ++gFeOpGen[RC_TEVCOLOR]; ++gFeOpGen[RC_TEVCOLORS10]; ++gFeOpGen[RC_KCOLOR]; }
	else if (reg >= 0x80 && reg <= 0x87) ++gFeOpGen[RC_TEVORDER];
	else if (reg >= 0xC0 && reg <= 0xDF) { ++gFeOpGen[RC_TEVCIN]; ++gFeOpGen[RC_TEVAIN]; ++gFeOpGen[RC_TEVCOP]; ++gFeOpGen[RC_TEVAOP]; ++gFeOpGen[RC_SWAP]; }
	else if (reg >= 0xF6 && reg <= 0xFD) { ++gFeOpGen[RC_KCSEL]; ++gFeOpGen[RC_KASEL]; ++gFeOpGen[RC_SWAPTBL]; }
	else if (reg == 0xF3) ++gFeOpGen[RC_ALPHACMP];
	else if (reg == 0xFE) ++gFeOpGen[RC_NUMTEV];
}
// the same for a display list's XF register writes (handle_xf_regs applies only the channel colours and controls)
static void fe_forget_xf(uint32_t addr, uint32_t n)
{
	if (gFeDlInval < 0) gFeDlInval = ctr_cfg_int("dlinval", 1) == 1 ? 1 : 0;
	if (!gFeDlInval || n > 64) { ++gFeGen; ++gFeDlBpFull; return; }
	++gFeDlBpFine;
	for (uint32_t a = addr; a < addr + n; ++a) {
		if (a == GX_XF_REG_AMBIENT0 || a == GX_XF_REG_AMBIENT1) ++gFeOpGen[RC_CHANAMB];
		else if (a == GX_XF_REG_MATERIAL0 || a == GX_XF_REG_MATERIAL1) ++gFeOpGen[RC_CHANMAT];
		else if (a == GX_XF_REG_COLOR0CNTRL || a == GX_XF_REG_COLOR1CNTRL || a == GX_XF_REG_ALPHA0CNTRL || a == GX_XF_REG_ALPHA1CNTRL)
			++gFeOpGen[RC_CHANCTRL];
	}
}

static int fe_slot(unsigned op, const uint32_t* w)
{
	switch (op) {
	case RC_PROJ: case RC_VIEWPORT: case RC_SCISSOR: case RC_ZMODE: case RC_BLEND: case RC_CULL: case RC_PIPE:
	case RC_COLUPD: case RC_ALPHAUPD: case RC_ALPHACMP: case RC_FOG: case RC_FOGALLOW: case RC_NUMTEV: case RC_NUMCHANS:
		return 0;
	case RC_TEXMTX: case RC_TEXGEN: case RC_CHANCTRL: case RC_CHANMAT: case RC_CHANAMB: case RC_LIGHT:
	case RC_TEVORDER: case RC_TEVCIN: case RC_TEVAIN: case RC_TEVCOP: case RC_TEVAOP: case RC_TEVCOLOR: case RC_TEVCOLORS10:
	case RC_KCOLOR: case RC_KCSEL: case RC_KASEL: case RC_SWAP: case RC_SWAPTBL: case RC_LOADTEX:
		return (int)(w[0] & (FE_SLOTS - 1));   // (the index is part of the compared words: a shared slot only misses)
	default:
		return -1;                           // not deduplicated
	}
}

static void fe_invalidate_overlaps(unsigned op, int slot)
{
	switch (op) {
	case RC_PIPE: gFeCache[RC_ZMODE][0].gen = gFeCache[RC_BLEND][0].gen = gFeCache[RC_CULL][0].gen = 0; break;
	case RC_ZMODE: case RC_BLEND: case RC_CULL: gFeCache[RC_PIPE][0].gen = 0; break;
	case RC_TEVCOLOR: gFeCache[RC_TEVCOLORS10][slot].gen = 0; break;
	case RC_TEVCOLORS10: gFeCache[RC_TEVCOLOR][slot].gen = 0; break;
	case RC_CHANCTRL: case RC_CHANMAT: case RC_CHANAMB: case RC_LIGHT:
		// a channel can be named three ways (colour, alpha, both) and lights by overlapping masks: drop the others
		for (int s = 0; s < FE_SLOTS; ++s) if (s != slot) gFeCache[op][s].gen = 0;
		break;
	default: break;
	}
}

// true = the call changes nothing on the worker: do not record it
static bool fe_skip(unsigned op, const uint32_t* w, unsigned n)
{
	const int slot = fe_slot(op, w);
	if (slot < 0 || n > FE_MAXW) return false;
	FeEnt& e = gFeCache[op][slot];
	// (M54: plain word loops; these run ~20 times per draw with 2-6 words, where a libc call costs more than the work)
	if (e.gen == gFeGen && e.opgen == gFeOpGen[op] && e.n == n) {
		unsigned i = 0;
		while (i < n && e.w[i] == w[i]) ++i;
		if (i == n) { ++gFeSkipped; return true; }
	}
	fe_invalidate_overlaps(op, slot);
	e.gen = gFeGen; e.opgen = gFeOpGen[op]; e.n = n;
	for (unsigned i = 0; i < n; ++i) e.w[i] = w[i];
	++gFeSent;
	return false;
}

static inline bool fe_xf_matrix(uint32_t addr, uint32_t n)
{
	return (addr < 0x0180 && n == 12 && (addr % 12) == 0) || (addr >= 0x0400 && addr < 0x0400 + 24 * 9 && n == 9 && ((addr - 0x0400) % 9) == 0);
}

// room for one command of n payload words in the frame being recorded (0 = out of memory: the command is lost)
static uint32_t* rt_rec(unsigned op, unsigned n)
{
	RtFrameBuf& f = *gRtCur;
	RtBlock* b = f.tail;
	if (!b || b->used + 1 + n > RT_BLOCK_WORDS) {
		RtBlock* nb = (1 + n <= RT_BLOCK_WORDS) ? rt_block_get() : 0;
		if (!nb) {
			++gFeGen;                        // (the worker misses this one: assume nothing about its state)
			if (gRtDropped++ < 4) { printf("[rt] command %u (%u words) lost: no memory for its block\n", op, n); fflush(stdout); }
			return 0;
		}
		nb->next = 0; nb->used = 0;
		if (b) b->next = nb; else f.head = nb;
		f.tail = b = nb;
		++f.blocks;
	}
	uint32_t* p = b->w + b->used;
	p[0] = (uint32_t)op | ((uint32_t)n << 8);
	b->used += 1 + n;
	f.words += 1 + n;
	return p + 1;
}

static void rtw(unsigned op, std::initializer_list<uint32_t> w)
{
	const unsigned n = (unsigned)w.size();
	if (n <= FE_MAXW) {
		uint32_t tmp[FE_MAXW];
		unsigned k = 0;
		for (uint32_t v : w) tmp[k++] = v;
		if (fe_skip(op, tmp, n)) return;
	}
	if (op == RC_BOTPASS) ++gFeGen;          // (not tracked)
	uint32_t* p = rt_rec(op, n);
	if (!p) return;
	for (uint32_t v : w) *p++ = v;
}

// nhead words, then `bytes` bytes of data (padded to whole words)
static void rt_rec_data(unsigned op, unsigned nhead, const uint32_t* head, const void* data, size_t bytes)
{
	const unsigned nd = (unsigned)((bytes + 3) / 4);
	if (nhead + nd <= FE_MAXW && fe_slot(op, nhead ? head : (const uint32_t*)data) >= 0) {
		uint32_t tmp[FE_MAXW];
		for (unsigned i = 0; i < nhead; ++i) tmp[i] = head[i];
		if (nd) { tmp[nhead + nd - 1] = 0; memcpy(tmp + nhead, data, bytes); }
		if (fe_skip(op, tmp, nhead + nd)) return;
	}
	uint32_t* p = rt_rec(op, nhead + nd);
	if (!p) return;
	for (unsigned i = 0; i < nhead; ++i) p[i] = head[i];
	if (nd) { p[nhead + nd - 1] = 0; memcpy(p + nhead, data, bytes); }
}

// ---------------------------------------------------------------------------
// front end: recording
// ---------------------------------------------------------------------------
static void rt_emit_loadtex(int id, const TexImg* t)
{
	uint32_t w[1 + PTRW + 3];
	w[0] = (uint32_t)id;
	put_ptr(w + 1, t ? (const void*)t->gpu : 0);
	w[1 + PTRW] = t ? ((uint32_t)t->w | ((uint32_t)t->h << 16)) : 0;
	w[2 + PTRW] = t ? ((uint32_t)t->wrapS | ((uint32_t)t->wrapT << 8) | ((uint32_t)(t->pow2w ? 1 : 0) << 16) | ((uint32_t)(t->pow2h ? 1 : 0) << 24)) : 0;
	w[3 + PTRW] = t ? 1u : 0u;
	if (fe_skip(RC_LOADTEX, w, 1 + PTRW + 3)) return;
	uint32_t* p = rt_rec(RC_LOADTEX, 1 + PTRW + 3);
	if (!p) return;
	memcpy(p, w, sizeof(w));
}

// the front end's copy of the state the game can read back (pc_gfx_get_*) follows the display lists' BP writes too
static void fe_track_bp(uint32_t hex)
{
	const uint32_t reg = (hex >> 24) & 0xFF;
	if (reg == 0x41) {
		const bool blend = (hex & 1) != 0, logic = ((hex >> 1) & 1) != 0, sub = ((hex >> 11) & 1) != 0;
		gFePipe.blendType = sub ? GX_BM_SUBTRACT : logic ? GX_BM_LOGIC : blend ? GX_BM_BLEND : GX_BM_NONE;
		gFePipe.blendSrc = (GXBlendFactor)((hex >> 8) & 7);
		gFePipe.blendDst = (GXBlendFactor)((hex >> 5) & 7);
		gFePipe.blendOp = (GXLogicOp)((hex >> 12) & 15);
	} else if (reg == 0xF3) {
		gFeAlphaC0 = (int)((hex >> 16) & 7); gFeAlphaR0 = (int)(hex & 0xFF); gFeAlphaOp = (int)((hex >> 22) & 3);
		gFeAlphaC1 = (int)((hex >> 19) & 7); gFeAlphaR1 = (int)((hex >> 8) & 0xFF);
	}
}

// an indexed matrix load (reads the game's matrix array, so it is resolved now): address | count << 16, then the words
static void rt_emit_xfidx(uint8_t command, uint32_t header)
{
	const uint32_t index = header >> 16, size = ((header >> 12) & 15) + 1, addr = header & 0xFFF;
	const VArr& a = gVtxArr[GX_POS_MTX_ARRAY + ((command - 0x20) >> 3)];
	if (!fe_xf_matrix(addr, size)) ++gFeGen;    // (an indexed load into lights or other registers)
	uint32_t n = size;
	const uint8_t* src = 0;
	if (!a.base || a.stride == 0 || !ptr_ok(a.base)) n = 0;
	else { src = a.base + (size_t)index * a.stride; if (!ptr_ok(src)) n = 0; }
	uint32_t* p = rt_rec(RC_XFRES, 1 + n);
	if (!p) return;
	p[0] = addr | (n << 16);
	if (n) memcpy(p + 1, src, n * 4);
}

// a recorded display list: its indexed loads resolved, then the tape (the tape's memory stays until the worker is done)
static void rt_emit_replay(const GDl& d)
{
	uint32_t nx = 0;
	for (int i = 0; i < d.nops; ++i) {
		const GOp& o = d.ops[i];
		if (o.kind == GOP_XFIDX) { rt_emit_xfidx(o.n, o.a); ++nx; }
		else if (o.kind == GOP_BP) { fe_track_bp(o.a); fe_forget_bp(o.a); }
		else if (o.kind == GOP_XF && !fe_xf_matrix(o.a, o.n)) fe_forget_xf(o.a, o.n);
	}
	uint32_t* p = rt_rec(RC_REPLAY, 2 * PTRW + 3);
	if (!p) return;
	put_ptr(p, d.ops);
	put_ptr(p + PTRW, d.ch);
	p[2 * PTRW] = (uint32_t)d.nops;
	p[2 * PTRW + 1] = d.pure;
	p[2 * PTRW + 2] = nx;
}

static void rt_emit_draw(const GChunk& c) { rt_rec_data(RC_DRAW, 0, 0, &c, sizeof(c)); }

// ---------------------------------------------------------------------------
// worker: replaying a frame
// ---------------------------------------------------------------------------
TexImg gWTex[16];                          // the worker's copies of the selected textures (gTexSel points into these)
const uint32_t** gWXfRes = 0;              // resolved indexed loads waiting for their display list
unsigned gWXfResN = 0, gWXfResCap = 0;

static void rt_exec_loadtex(const uint32_t* a)
{
	const int id = (int)a[0];
	if (id < 0 || id >= 8) return;
	gDirty = true;
	if (!a[3 + PTRW]) { gTexSel[id] = 0; return; }
	GpuTexture* g = get_ptr<GpuTexture>(a + 1);
	// like the front end's cache: every texmap showing the same texture shares one entry (the last load's wrap wins)
	TexImg* e = 0;
	for (int i = 0; i < 8 && !e; ++i)
		if (i != id && gTexSel[i] && gTexSel[i]->gpu == g) e = const_cast<TexImg*>(gTexSel[i]);
	for (int k = 0; k < 16 && !e; ++k) {
		bool used = false;
		for (int i = 0; i < 8; ++i) if (i != id && gTexSel[i] == &gWTex[k]) used = true;
		if (!used) e = &gWTex[k];
	}
	if (!e) { gTexSel[id] = 0; return; }    // (cannot happen: 16 copies for 8 texmaps)
	e->px = 0; e->gpu = g;
	e->w = (int)(a[1 + PTRW] & 0xFFFF); e->h = (int)(a[1 + PTRW] >> 16);
	const uint32_t f = a[2 + PTRW];
	e->wrapS = (uint8_t)(f & 255); e->wrapT = (uint8_t)((f >> 8) & 255);
	e->pow2w = ((f >> 16) & 1) != 0; e->pow2h = ((f >> 24) & 1) != 0;
	gTexSel[id] = e;
}

// ---- skipping writes that change nothing (worker) ----
// Every display list sends its whole material again (BP and XF register writes), usually exactly what the list before
// sent. A write whose value equals the last value written to that register by a display list is skipped, unless
// anything else has changed GX state since (gWShGen: every state command starts a new generation). Writes that are
// applied bump gWEpoch, so the draw state is rebuilt only when it can differ (gpu_draw_chunk).
enum { XF_SHADOW = 0x1100 };
extern "C" int ctr_cfg_int(const char* key, int def);
uint32_t gWBp[256], gWBpGen[256];
uint32_t gWXf[XF_SHADOW], gWXfGen[XF_SHADOW];
uint32_t gWShGen = 1;
unsigned gWSkips = 0;
// M60: a state setter between display lists used to forget every register (++gWShGen), and the game sends thousands
// of them a frame, so no write was ever skipped ("register writes skipped 0"). Now a setter only forgets the register
// groups it can affect (following the GameCube's own register map):
//   BP 0x00-0x2F gen mode, indirect, scissor, TEV order (A) | 0x30-0x5F pixel engine (B) | 0x60-0xBF textures (D)
//   BP 0xC0-0xDF TEV combiners (C1) | 0xE0-0xE7 TEV / konst colours (C2) | 0xE8-0xFF fog, alpha compare, swap, ksel (C3)
//   XF 0x000-0x5FF matrices (XM) | 0x600-0x67F lights (XL) | 0x1000-0x1019 colour channels (XC)
//   XF 0x101A-0x1026 viewport, projection (XV) | 0x1027+ texgens (XT). gfx.txt regskip=0 = off.
enum { GRP_A = 0, GRP_B, GRP_D, GRP_C1, GRP_C2, GRP_C3, GRP_XM, GRP_XL, GRP_XC, GRP_XV, GRP_XT, GRP_N };
uint32_t gWGrp[GRP_N] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
uint32_t gWBpGG[256], gWXfGG[XF_SHADOW];
bool gWRegSkip = true;
static inline int bp_group(uint32_t reg)
{
	return reg < 0x30 ? GRP_A : reg < 0x60 ? GRP_B : reg < 0xC0 ? GRP_D : reg < 0xE0 ? GRP_C1 : reg < 0xE8 ? GRP_C2 : GRP_C3;
}
static inline int xf_group(uint32_t a)
{
	return a < 0x600 ? GRP_XM : a < 0x680 ? GRP_XL : a < 0x101A ? GRP_XC : a < 0x1027 ? GRP_XV : GRP_XT;
}

static void rt_bp(uint32_t hex)
{
	const uint32_t reg = hex >> 24;
	const uint32_t gg = gWGrp[bp_group(reg)];
	if (gWBpGen[reg] == gWShGen && gWBpGG[reg] == gg && gWBp[reg] == hex) { ++gWSkips; return; }
	handle_bp_reg(hex);
	gWBp[reg] = hex; gWBpGen[reg] = gWShGen; gWBpGG[reg] = gg;
	// a TEV register pair is applied by its second write, using the first: a new first write means the second applies again
	if (reg >= 0xE0 && reg <= 0xE7 && ((reg - 0xE0) & 1) == 0) gWBpGen[reg + 1] = 0;
	++gWEpoch;
}

static void rt_xf(uint32_t addr, uint32_t n, const uint32_t* w)
{
	// position and normal matrices: only the palettes read them, never the draw state
	if ((addr < 0x0180 && n == 12 && (addr % 12) == 0) || (addr >= 0x0400 && addr < 0x0400 + 24 * 9 && n == 9 && ((addr - 0x0400) % 9) == 0)) {
		handle_xf_regs(addr, n, w);
		return;
	}
	const bool tracked = addr + n <= XF_SHADOW;
	if (tracked) {
		bool same = true;
		for (uint32_t i = 0; i < n && same; ++i)
			same = gWXfGen[addr + i] == gWShGen && gWXfGG[addr + i] == gWGrp[xf_group(addr + i)] && gWXf[addr + i] == w[i];
		if (same) { ++gWSkips; return; }
	}
	handle_xf_regs(addr, n, w);
	if (tracked) {
		for (uint32_t i = 0; i < n; ++i) { gWXf[addr + i] = w[i]; gWXfGen[addr + i] = gWShGen; gWXfGG[addr + i] = gWGrp[xf_group(addr + i)]; }
	}
	++gWEpoch;
}

static void rt_exec_replay(const uint32_t* a)
{
	const GOp* ops = get_ptr<const GOp>(a);
	const GChunk* ch = get_ptr<const GChunk>(a + PTRW);
	const int nops = (int)a[2 * PTRW];
	const bool pure = a[2 * PTRW + 1] != 0;
	const unsigned nx = a[2 * PTRW + 2];
	// this list's resolved loads are the last nx ones (if a list's own command was lost, its loads are skipped)
	unsigned xi = gWXfResN > nx ? gWXfResN - nx : 0;
	bool drawn = false;   // as dl_replay: in a pure list the chunks after the first share its draw state
	for (int i = 0; i < nops; ++i) {
		const GOp& o = ops[i];
		switch (o.kind) {
		case GOP_BP: rt_bp(o.a); break;
		case GOP_XF: rt_xf(o.a, o.n, o.w); break;
		case GOP_XFIDX:
			if (xi < gWXfResN) {
				const uint32_t* r = gWXfRes[xi++];
				const uint32_t n = r[0] >> 16;
				if (n) rt_xf(r[0] & 0xFFFF, n, r + 1);
			}
			break;
		case GOP_DRAW: if (gpu_draw_chunk(ch[o.chunk], pure && drawn)) drawn = true; break;
		}
	}
	gWXfResN = 0;
}

static void rt_worker_report();

static void rt_exec(unsigned op, const uint32_t* a, unsigned n)
{
	(void)n;
	switch (op) {
	case RC_PROJ: { f32 m[4][4]; memcpy(m, a, sizeof(m)); impl_set_projection(m); break; }
	case RC_VIEWPORT: impl_set_viewport(bitsf(a[0]), bitsf(a[1]), bitsf(a[2]), bitsf(a[3])); break;
	case RC_SCISSOR: impl_set_scissor(a[0], a[1], a[2], a[3]); break;
	case RC_POSMTX: { f32 m[3][4]; memcpy(m, a + 1, sizeof(m)); impl_load_pos_mtx(m, a[0]); break; }
	case RC_CURMTX: impl_set_current_mtx(a[0]); break;
	case RC_NRMMTX: { f32 m[3][4]; memcpy(m, a + 1, sizeof(m)); impl_load_nrm_mtx(m, a[0]); break; }
	case RC_TEXMTX: { f32 m[3][4]; memcpy(m, a + 1, sizeof(m)); impl_load_tex_mtx(m, a[0]); break; }
	case RC_TEXGEN: impl_set_tex_coord_gen((GXTexCoordID)a[0], (GXTexGenType)a[1], (GXTexGenSrc)a[2], a[3]); break;
	case RC_ZMODE: impl_set_z_mode((GXBool)a[0], (GXCompare)a[1], (GXBool)a[2]); break;
	case RC_BLEND: impl_set_blend_mode((GXBlendMode)a[0], (GXBlendFactor)a[1], (GXBlendFactor)a[2], (GXLogicOp)a[3]); break;
	case RC_CULL: impl_set_cull_mode((GXCullMode)a[0]); break;
	case RC_PIPE: { PcGfxPipelineState s; memcpy(&s, a, sizeof(s)); impl_set_pipeline_state(s); break; }
	case RC_COLUPD: impl_set_color_update((GXBool)a[0]); break;
	case RC_ALPHAUPD: impl_set_alpha_update((GXBool)a[0]); break;
	case RC_ALPHACMP: impl_set_alpha_compare((GXCompare)a[0], (u8)a[1], (GXAlphaOp)a[2], (GXCompare)a[3], (u8)a[4]); break;
	case RC_FOG:
		impl_set_fog((int)a[0], bitsf(a[1]), bitsf(a[2]), bitsf(a[3]), bitsf(a[4]), (unsigned char)(a[5] & 255), (unsigned char)((a[5] >> 8) & 255),
		             (unsigned char)((a[5] >> 16) & 255));
		break;
	case RC_FOGALLOW: impl_set_fog_allowed((int)a[0]); break;
	case RC_BOTPASS: impl_bottom_pass((int)a[0]); break;
	case RC_CHANCTRL:
		impl_set_chan_ctrl((GXChannelID)a[0], (GXBool)a[1], (GXColorSrc)a[2], (GXColorSrc)a[3], a[4], (GXDiffuseFn)a[5], (GXAttnFn)a[6]);
		break;
	case RC_CHANMAT: impl_set_chan_mat_color((GXChannelID)a[0], bitscol(a[1])); break;
	case RC_CHANAMB: impl_set_chan_amb_color((GXChannelID)a[0], bitscol(a[1])); break;
	case RC_LIGHT: { uint32_t o[16]; memcpy(o, a + 1, sizeof(o)); impl_load_light(o, a[0]); break; }
	case RC_TEVORDER: impl_set_tev_order((GXTevStageID)a[0], (GXTexCoordID)a[1], (GXTexMapID)a[2], (GXChannelID)a[3]); break;
	case RC_NUMTEV: impl_set_num_tev_stages((u8)a[0]); break;
	case RC_NUMCHANS: impl_set_num_chans((u8)a[0]); break;
	case RC_DIAG: gCtrDiagNext = (int)a[0]; break;
	case RC_TEVCIN: impl_set_tev_color_in((GXTevStageID)a[0], (GXTevColorArg)a[1], (GXTevColorArg)a[2], (GXTevColorArg)a[3], (GXTevColorArg)a[4]); break;
	case RC_TEVAIN: impl_set_tev_alpha_in((GXTevStageID)a[0], (GXTevAlphaArg)a[1], (GXTevAlphaArg)a[2], (GXTevAlphaArg)a[3], (GXTevAlphaArg)a[4]); break;
	case RC_TEVCOP:
		impl_set_tev_color_op((GXTevStageID)a[0], (GXTevOp)a[1], (GXTevBias)a[2], (GXTevScale)a[3], (GXBool)a[4], (GXTevRegID)a[5]);
		break;
	case RC_TEVAOP:
		impl_set_tev_alpha_op((GXTevStageID)a[0], (GXTevOp)a[1], (GXTevBias)a[2], (GXTevScale)a[3], (GXBool)a[4], (GXTevRegID)a[5]);
		break;
	case RC_TEVCOLOR: impl_set_tev_color((GXTevRegID)a[0], bitscol(a[1])); break;
	case RC_TEVCOLORS10: {
		GXColorS10 c;
		c.r = (s16)(int32_t)a[1]; c.g = (s16)(int32_t)a[2]; c.b = (s16)(int32_t)a[3]; c.a = (s16)(int32_t)a[4];
		impl_set_tev_color_s10((GXTevRegID)a[0], c);
		break;
	}
	case RC_KCOLOR: impl_set_tev_kcolor((GXTevKColorID)a[0], bitscol(a[1])); break;
	case RC_KCSEL: impl_set_tev_kcolor_sel((GXTevStageID)a[0], (GXTevKColorSel)a[1]); break;
	case RC_KASEL: impl_set_tev_kalpha_sel((GXTevStageID)a[0], (GXTevKAlphaSel)a[1]); break;
	case RC_SWAP: impl_set_tev_swap_mode((GXTevStageID)a[0], (GXTevSwapSel)a[1], (GXTevSwapSel)a[2]); break;
	case RC_SWAPTBL:
		impl_set_tev_swap_mode_table((GXTevSwapSel)a[0], (GXTevColorChan)a[1], (GXTevColorChan)a[2], (GXTevColorChan)a[3], (GXTevColorChan)a[4]);
		break;
	case RC_LOADTEX: rt_exec_loadtex(a); break;
	case RC_TEXFREE: ctr_gpu_tex_free(get_ptr<GpuTexture>(a)); break;
	case RC_TEXUPD: { GpuTexUpdate u; memcpy(&u, a + PTRW, sizeof(u)); ctr_gpu_tex_apply_update(get_ptr<GpuTexture>(a), u); break; }
	case RC_XFRES:
		if (gWXfResN == gWXfResCap) {
			const unsigned nc = gWXfResCap ? gWXfResCap * 2 : 256;
			const uint32_t** p = (const uint32_t**)realloc(gWXfRes, sizeof(*gWXfRes) * nc);
			if (!p) break;                   // (the list then skips this load)
			gWXfRes = p; gWXfResCap = nc;
		}
		gWXfRes[gWXfResN++] = a;                   // the block stays until the frame is done
		break;
	case RC_REPLAY: rt_exec_replay(a); break;
	case RC_DRAW: { GChunk c; memcpy(&c, a, sizeof(c)); gpu_draw_chunk(c); break; }
	case RC_BOTBEGIN: ctr_gpu_rt_bottom_begin(a[0]); break;
	case RC_BOTDRAW: {
		static GpuState s;
		static GpuPalette pal;
		const unsigned ws = (unsigned)((sizeof(GpuState) + 3) / 4);
		memcpy(&s, a, sizeof(s));
		const uint32_t* q = a + ws;
		pal.n = (int)q[0];
		memcpy(pal.m, q + 1, sizeof(pal.m[0]) * (size_t)pal.n);
		q += 1 + pal.n * 12;
		GpuGeom g;
		g.v = get_ptr<GpuVtx>(q); g.idx = get_ptr<uint16_t>(q + PTRW); g.nv = (int)q[2 * PTRW]; g.ni = (int)q[2 * PTRW + 1];
		ctr_gpu_rt_bottom_draw(s, pal, g);
		break;
	}
	case RC_BOTEND: ctr_gpu_rt_bottom_end(); break;
	case RC_REPORT: rt_worker_report(); break;
	default: break;
	}
}

uint64_t gWListTk = 0, gWImmTk = 0, gWAllTk = 0;   // worker time in display lists / immediate draws / all commands

static void rt_execute(const RtFrameBuf& f)
{
	gWXfResN = 0;
	++gWShGen;                               // (a new frame: nothing is assumed about the registers)
	{ static unsigned last = 0; const unsigned s = gCtrGameFogSerial; gGameFogFresh = s != last; last = s; }
	const uint64_t t0 = prof_now();
	for (const RtBlock* b = f.head; b; b = b->next) {
		uint32_t i = 0;
		while (i < b->used) {
			const uint32_t h = b->w[i];
			const unsigned op = h & 255, n = h >> 8;
			switch (op) {
			case RC_POSMTX: case RC_NRMMTX: case RC_CURMTX:   // object matrices: not inputs of the draw state
			case RC_XFRES: case RC_REPORT:
			case RC_BOTBEGIN: case RC_BOTDRAW: case RC_BOTEND: // (bottom draws carry their own state)
				rt_exec(op, &b->w[i + 1], n);
				break;
			case RC_REPLAY: {
				const uint64_t t = prof_now();
				rt_exec(op, &b->w[i + 1], n);
				gWListTk += prof_now() - t;
				break;
			}
			case RC_DRAW: {
				const uint64_t t = prof_now();
				rt_exec(op, &b->w[i + 1], n);
				gWImmTk += prof_now() - t;
				break;
			}
			case RC_LOADTEX: case RC_TEXFREE: case RC_TEXUPD:  // textures: the state changes, the registers do not
				++gWEpoch;
				++gWGrp[GRP_D];                  // (but texture register writes must apply again after them)
				rt_exec(op, &b->w[i + 1], n);
				break;
			default:                             // a state setter: forgets the registers it can affect (see gWGrp)
				++gWEpoch;
				if (!gWRegSkip) { ++gWShGen; rt_exec(op, &b->w[i + 1], n); break; }
				switch (op) {
				// (M69: this port's lists carry the TEV order in BP 0x80-0x87, the stage count in 0xFE and the swap
				// selection in the odd combiner registers: those groups too)
				case RC_TEVORDER: ++gWGrp[GRP_A]; ++gWGrp[GRP_D]; break;
				case RC_NUMTEV: ++gWGrp[GRP_A]; ++gWGrp[GRP_C3]; break;
				case RC_CULL: case RC_SCISSOR: case RC_NUMCHANS: ++gWGrp[GRP_A]; break;
				case RC_SWAP: ++gWGrp[GRP_C1]; ++gWGrp[GRP_C3]; break;
				case RC_TEVCIN: case RC_TEVAIN: case RC_TEVCOP: case RC_TEVAOP: ++gWGrp[GRP_C1]; break;
				case RC_TEVCOLOR: case RC_TEVCOLORS10: case RC_KCOLOR: ++gWGrp[GRP_C2]; break;
				case RC_KCSEL: case RC_KASEL: case RC_SWAPTBL: case RC_ALPHACMP: case RC_FOG: case RC_FOGALLOW:
					++gWGrp[GRP_C3]; break;
				case RC_ZMODE: case RC_BLEND: case RC_PIPE: case RC_COLUPD: case RC_ALPHAUPD: ++gWGrp[GRP_B]; break;
				case RC_PROJ: case RC_VIEWPORT: ++gWGrp[GRP_XV]; break;
				case RC_TEXGEN: ++gWGrp[GRP_XT]; ++gWGrp[GRP_A]; break;         // (also the texgen count in gen mode)
				case RC_CHANCTRL: ++gWGrp[GRP_XC]; ++gWGrp[GRP_A]; break;       // (also the channel count in gen mode)
				case RC_CHANMAT: case RC_CHANAMB: ++gWGrp[GRP_XC]; break;
				case RC_LIGHT: ++gWGrp[GRP_XL]; break;
				case RC_TEXMTX: ++gWGrp[GRP_XM]; break;
				default: ++gWShGen; break;
				}
				rt_exec(op, &b->w[i + 1], n);
				break;
			}
			i += 1 + n;
		}
	}
	gWAllTk += prof_now() - t0;
}

extern "C" uint64_t ctr_audio_take_busy_ticks(void);   // ctr_sdl.cpp: time the audio mixer ran (it shares core 2)
extern "C" unsigned ctr_audio_take_boosts(void);      // ctr_sdl.cpp: times the mixer had to be raised above the worker

static void rt_worker_report()
{
	gpu_report();
	unsigned kicks = 0, frames = 0;
	double waitMs = 0, workMs = 0;
	ctr_gpu_rt_stats(&kicks, &frames, &waitMs, &workMs);
	const double audioMs = PROF_MS(ctr_audio_take_busy_ticks());
	if (frames) {
		const double n = frames;
		printf("[rt] worker per frame: drawing %.1f ms, waited for the GPU %.1f ms, kicks %.1f (frames %u)\n", workMs / n, waitMs / n, kicks / n, frames);
		printf("[rt] worker split per frame: display lists %.1f ms, immediate draws %.1f ms, other commands %.1f ms | state rebuilds %.0f, "
		       "register writes skipped %.0f | audio mixer (same core) %.1f ms\n",
		       PROF_MS(gWListTk) / n, PROF_MS(gWImmTk) / n, PROF_MS(gWAllTk - gWListTk - gWImmTk) / n, gWRebuilds / n, gWSkips / n, audioMs / n);
		printf("[rt] audio mixer raised above the worker %u times\n", ctr_audio_take_boosts());
	}
	gWListTk = gWImmTk = gWAllTk = 0; gWRebuilds = 0; gWSkips = 0;
	fflush(stdout);
}

// ---------------------------------------------------------------------------
// the worker thread and the hand-over (3DS only)
// ---------------------------------------------------------------------------
#ifdef __3DS__
LightLock gRtLock;
CondVar gRtToWorker, gRtToMain;
volatile unsigned gRtSubmitted = 0;        // frames handed to the worker
volatile unsigned gRtBegun = 0;            // frames it has begun (the GPU had finished the one before)
volatile unsigned gRtDone = 0;             // frames it has finished
volatile bool gRtBusy = false, gRtPaused = false, gRtQuit = false;
// Closing from the HOME menu: the app is suspended first (worker paused, citro3d gives up the GPU), then told to exit,
// with no resume in between. M43-M45 left the worker paused, the game's next GXCopyDisp waited for it forever, and the
// console hung on close. Now "exit" marks the worker dead: it stops without touching the GPU again, and the front end
// no longer waits for it or hands it frames.
volatile bool gRtDead = false;
Thread gRtThread = 0;
int gRtCore = -1;

static void rt_worker(void*)
{
	ctr_enable_ftz();
	ctr_gpu_rt_worker_attach();
	for (;;) {
		LightLock_Lock(&gRtLock);
		while (!gRtQuit && !gRtDead && (gRtPaused || gRtDone == gRtSubmitted)) CondVar_Wait(&gRtToWorker, &gRtLock);
		if (gRtQuit || gRtDead) { LightLock_Unlock(&gRtLock); break; }
		const unsigned k = gRtDone;          // the frame to draw
		gRtBusy = true;
		LightLock_Unlock(&gRtLock);

		RtFrameBuf& f = gRtF[k & 1];
		ctr_gpu_rt_frame_begin(f.gpu);
		LightLock_Lock(&gRtLock);
		gRtBegun = k + 1;
		CondVar_Broadcast(&gRtToMain);
		LightLock_Unlock(&gRtLock);

		rt_execute(f);
		ctr_gpu_rt_frame_end();

		LightLock_Lock(&gRtLock);
		gRtDone = k + 1;
		gRtBusy = false;
		CondVar_Broadcast(&gRtToMain);
		LightLock_Unlock(&gRtLock);
	}
}

static void rt_wait_done(unsigned n)
{
	LightLock_Lock(&gRtLock);
	while (gRtDone < n && !gRtDead) CondVar_Wait(&gRtToMain, &gRtLock);
	LightLock_Unlock(&gRtLock);
}

static void rt_wait_begun(unsigned n)
{
	LightLock_Lock(&gRtLock);
	while (gRtBegun < n && !gRtDead) CondVar_Wait(&gRtToMain, &gRtLock);
	LightLock_Unlock(&gRtLock);
}

// HOME menu / sleep: citro3d's own hook waits for the GPU and gives it up; the worker must not be in the middle of a
// frame then. Called before citro3d's hook on the way out, after it on the way back (see ctr_gpu.cpp). Not on exit: the
// game still draws a frame or two while it closes, and a paused worker froze it (M43).
static void rt_apt(int type)
{
	if (type == APTHOOK_ONSUSPEND || type == APTHOOK_ONSLEEP) {
		LightLock_Lock(&gRtLock);
		gRtPaused = true;
		while (gRtBusy) CondVar_Wait(&gRtToMain, &gRtLock);
		LightLock_Unlock(&gRtLock);
	} else if (type == APTHOOK_ONRESTORE || type == APTHOOK_ONWAKEUP) {
		LightLock_Lock(&gRtLock);
		gRtPaused = false;
		CondVar_Broadcast(&gRtToWorker);
		LightLock_Unlock(&gRtLock);
	} else if (type == APTHOOK_ONEXIT) {
		LightLock_Lock(&gRtLock);
		gRtDead = true;
		CondVar_Broadcast(&gRtToWorker);
		CondVar_Broadcast(&gRtToMain);
		LightLock_Unlock(&gRtLock);
	}
}
#endif

extern "C" void ctr_mem_set_threaded(int on);   // ctr_mem.cpp: locks the linear allocator
extern "C" int gCtrCore1Limit;                  // ctr_main.cpp: the app's share of core 1 (0 = none)

// the front end's copies of the state start from the worker's (the defaults: this runs right after init_defaults);
// both texture selections start empty
static void rt_init_mirrors()
{
	gFeCurMtx = gCurMtx;
	gFePipe = gPipe;
	gFeAlphaC0 = gAlphaC0; gFeAlphaC1 = gAlphaC1; gFeAlphaOp = gAlphaOp; gFeAlphaR0 = gAlphaR0; gFeAlphaR1 = gAlphaR1;
	for (int i = 0; i < 8; ++i) { gFeTexSel[i] = 0; gTexSel[i] = 0; }
	gDirty = true;
}

static void rt_start(int kickEvery)
{
#ifdef __3DS__
	if (gRt || !gGpuOn) return;
	LightLock_Init(&gRtLock);
	CondVar_Init(&gRtToWorker);
	CondVar_Init(&gRtToMain);
	gRtSubmitted = gRtBegun = gRtDone = 0;
	gRtBusy = gRtPaused = gRtQuit = gRtDead = false;
	gWRegSkip = ctr_cfg_int("regskip", 1) == 1;
	memset(gRtF, 0, sizeof(gRtF));
	gRtCur = &gRtF[0];
	gRtFe = 0;
	// the linear allocator gets a lock before a second thread can use it
	ctr_mem_set_threaded(1);
	// the worker first: it only waits until the first frame arrives
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	gRtCore = 2;
	gRtThread = threadCreate(rt_worker, NULL, 64 * 1024, prio, 2, false);
	if (!gRtThread && gCtrCore1Limit >= 50) {   // (the core-1 share is set once at startup, ctr_main.cpp)
		gRtCore = 1;
		gRtThread = threadCreate(rt_worker, NULL, 64 * 1024, prio, 1, false);
	}
	if (!gRtThread) {
		printf("[rt] fast mode off: no core for the render thread\n");
		fflush(stdout);
		return;
	}
	ctr_gpu_rt_set_waiter(rt_wait_begun);
	if (!ctr_gpu_rt_enable(kickEvery)) {
		LightLock_Lock(&gRtLock);
		gRtQuit = true;
		CondVar_Broadcast(&gRtToWorker);
		LightLock_Unlock(&gRtLock);
		threadJoin(gRtThread, U64_MAX);
		threadFree(gRtThread);
		gRtThread = 0;
		printf("[rt] fast mode off: the GPU back end could not switch over\n");
		fflush(stdout);
		return;
	}
	ctr_gpu_set_apt_callback(rt_apt);
	// the first frame: the clear that is pending now; the front end's copies of the state start from the defaults
	int clr = 1; uint32_t rgba = 0x000000FFu;
	ctr_gpu_get_clear(&clr, &rgba);
	gRtCur->gpu.clearDo = clr; gRtCur->gpu.clearRgba = rgba;
	rt_init_mirrors();
	gRt = true;
	printf("[rt] fast mode on: render thread on core %d (priority 0x%lx), kicks every %d draws\n", gRtCore, (unsigned long)prio, kickEvery);
	fflush(stdout);
#else
	(void)kickEvery;
#endif
}

// The game is closing: let the worker finish the frame it has, then end it, before the screens and the GPU are shut
// down (M43/M44 called gfxExit while the worker could still be drawing, and the console froze or crashed). Every wait
// is bounded, so a stuck GPU cannot keep the console from closing.
static void rt_stop()
{
#ifdef __3DS__
	if (!gRt || !gRtThread) return;
	if (gRtDead) {
		// closed from the HOME menu: the GPU is no longer ours; the worker was idle and has ended (or ends now)
		LightLock_Lock(&gRtLock);
		for (int i = 0; i < 20 && gRtBusy; ++i) CondVar_WaitTimeout(&gRtToMain, &gRtLock, 100000000LL);
		const bool idle = !gRtBusy;
		gRtQuit = true;
		CondVar_Broadcast(&gRtToWorker);
		LightLock_Unlock(&gRtLock);
		if (idle) { threadJoin(gRtThread, 2000000000ULL); threadFree(gRtThread); }
		gRtThread = 0;
		gRt = false;
		printf("[rt] render thread stopped (closed from the HOME menu)\n");
		fflush(stdout);
		return;
	}
	LightLock_Lock(&gRtLock);
	gRtPaused = false;
	CondVar_Broadcast(&gRtToWorker);
	for (int i = 0; i < 20 && (gRtBusy || gRtDone < gRtSubmitted); ++i) CondVar_WaitTimeout(&gRtToMain, &gRtLock, 100000000LL);
	const bool idle = !gRtBusy;
	gRtQuit = true;
	CondVar_Broadcast(&gRtToWorker);
	LightLock_Unlock(&gRtLock);
	if (idle) { threadJoin(gRtThread, 2000000000ULL); threadFree(gRtThread); }
	gRtThread = 0;
	gRt = false;
	ctr_gpu_rt_shutdown();
	printf("[rt] render thread stopped%s\n", idle ? "" : " (it did not finish its frame)");
	fflush(stdout);
#endif
}

// Closing from the HOME menu (ctr_quit_now, ctr_main.cpp): stop drawing at once. The worker finishes the frame it is on
// (at most ~0.5 s is waited for that), then ends; nothing is waited for after that. Returns true if it is stopped.
static bool rt_quit_fast()
{
#ifdef __3DS__
	if (!gRt || !gRtThread) return true;
	LightLock_Lock(&gRtLock);
	gRtPaused = false;
	gRtDead = true;
	CondVar_Broadcast(&gRtToWorker);
	CondVar_Broadcast(&gRtToMain);
	for (int i = 0; i < 5 && gRtBusy; ++i) CondVar_WaitTimeout(&gRtToMain, &gRtLock, 100000000LL);
	const bool idle = !gRtBusy;
	gRtQuit = true;
	CondVar_Broadcast(&gRtToWorker);
	LightLock_Unlock(&gRtLock);
	if (idle) threadJoin(gRtThread, 500000000ULL);
	gRt = false;
	printf("[rt] render thread stopped for closing%s\n", idle ? "" : " (still inside a frame)");
	return idle;
#else
	return true;
#endif
}

extern "C" void ctr_bottom_hook(void);

// GXCopyDisp with the render thread on: the bottom screen is recorded, the frame handed over, the next one begun
static void rt_submit_frame(bool clearNext, uint32_t clearRgbaNext)
{
#ifdef __3DS__
	ctr_bottom_hook();                       // reads the game's data: on the game's thread, into this frame
	if (gRtDead) {
		// closing: nothing more is drawn. The frame stays open (its commands are dropped with it at exit) and nothing
		// the worker may still be reading is released.
		(void)clearNext; (void)clearRgbaNext;
		return;
	}
	RtFrameBuf& f = *gRtCur;
	ctr_gpu_rt_fe_close(f.gpu);
	const unsigned k = gRtFe;
	gRtWords += f.words;
	if (f.blocks > gRtPeakBlocks) gRtPeakBlocks = f.blocks;
	++gRtFrames;
	const uint64_t t0 = prof_now();
	rt_wait_done(k);                         // at most one frame in flight
	const uint64_t t1 = prof_now();
	if (k > 0) rt_frame_release(gRtF[(k - 1) & 1]);
	LightLock_Lock(&gRtLock);
	gRtSubmitted = k + 1;
	CondVar_Broadcast(&gRtToWorker);
	LightLock_Unlock(&gRtLock);
	RT_GRAVE_LOCK();
	gRtFe = k + 1;
	gRtCur = &gRtF[gRtFe & 1];
	RT_GRAVE_UNLOCK();
	gRtCur->gpu.clearDo = clearNext ? 1 : 0;
	gRtCur->gpu.clearRgba = clearRgbaNext;
	ctr_gpu_rt_fe_open(gRtFe);               // picks a free stream slot; waits for the GPU only if there is none (M56)
	const uint64_t t2 = prof_now();
	gRtWaitDoneTk += t1 - t0;
	gRtWaitBegunTk += t2 - t1;
#else
	(void)clearNext; (void)clearRgbaNext;
#endif
}

// every ~2 s from GXCopyDisp: the front end's side now, the worker's when it reaches this point of the next frame
static void rt_report()
{
	const unsigned n = gRtFrames ? gRtFrames : 1;
	printf("[rt] front end per frame: waited for the worker %.1f ms, for the GPU %.1f ms | commands %.0f KB (peak %u blocks, %u made, %u free) "
	       "lost %u leaked %u | state calls sent %.0f, dropped as unchanged %.0f | list register writes %.0f (%s)\n",
	       PROF_MS(gRtWaitDoneTk) / n, PROF_MS(gRtWaitBegunTk) / n, (double)gRtWords * 4.0 / 1024.0 / n, gRtPeakBlocks, gRtBlocksMade, gRtPoolN,
	       gRtDropped, gRtLeaked, (double)gFeSent / n, (double)gFeSkipped / n,
	       (double)(gFeDlBpFine + gFeDlBpFull) / n, gFeDlBpFull ? "each resends everything" : "fine-grained");
	gFeSent = gFeSkipped = 0; gFeDlBpFine = gFeDlBpFull = 0;
	fflush(stdout);
	gRtWaitDoneTk = gRtWaitBegunTk = 0; gRtWords = 0; gRtFrames = 0; gRtPeakBlocks = 0;
	rtw(RC_REPORT, {});
}
