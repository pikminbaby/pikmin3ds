// GPU path of the GX renderer (included into ctr_gfx.cpp inside its anonymous namespace).
//
//   display list  --first call-->  recorded as a tape of ops: state writes (BP / XF registers, kept as they were)
//                                  and draw chunks (de-duplicated vertices + triangle indices in the static arena)
//   every call    -->  the tape is replayed: state writes go through the same handlers as before, each draw chunk
//                      is combined with the *current* GX state (TEV, lights, matrices, textures) and sent to the GPU.
//
// Matrices are not baked in: a chunk only remembers which GX matrix slots its vertices use (at most GPU_PAL_MAX).

// ---------------------------------------------------------------------------
// settings (sdmc:/pikmin/gfx.txt, "key=value" per line)
// ---------------------------------------------------------------------------
static int cfg_int(const char* key, int def)
{
	static bool loaded = false;
	static char buf[2048];
	if (!loaded) {
		loaded = true;
		buf[0] = 0;
		FILE* f = fopen("gfx.txt", "rb");
		if (f) { const size_t n = fread(buf, 1, sizeof(buf) - 1, f); buf[n] = 0; fclose(f); }
	}
	const size_t kl = strlen(key);
	for (const char* p = buf; *p; ) {
		if (strncmp(p, key, kl) == 0 && p[kl] == '=') return atoi(p + kl + 1);
		while (*p && *p != '\n') ++p;
		if (*p == '\n') ++p;
	}
	return def;
}

static int gCullFlip = 0;
// gfx.txt: cullflip=1 swaps front/back culling (diagnostic)
static int gFullWidth = 0;
extern "C" { int gCtrDiagNext = 0; }   // set by DGXGraphics::drawRectangle (3DS) to log its next draw     // gfx.txt: fullwidth=0 brings back the 4:3 picture with black side bars (GPU renderer only)

// numeric values of the PICA test functions / write bits (ctr_gpu.cpp static_asserts them)
enum { PF_NEVER = 0, PF_ALWAYS = 1, PF_EQUAL = 2, PF_NOTEQUAL = 3, PF_LESS = 4, PF_LEQUAL = 5, PF_GREATER = 6, PF_GEQUAL = 7 };
enum { PW_RGB = 7, PW_A = 8 };

// ---------------------------------------------------------------------------
// counters
// ---------------------------------------------------------------------------
struct GpuProf {
	unsigned dlCalls, dlHit, dlBuilt, dlStream, dlPure, dlImpure, dlRebuild, dlDynamic, dlReset;
	unsigned chunks, imm, immVerts, cacheVerts, cacheTris, unsup, noTex;
	uint64_t record, replay, state, tev;
} gGP;

// ---------------------------------------------------------------------------
// state -> GpuState
// ---------------------------------------------------------------------------
static GpuTev gTevCache;
static uint32_t gTevCacheSerial = 0;

static void gpu_note_material(const RasterCtx& C, const GpuTev& T)
{
	static uint32_t seen[64];
	static int nseen = 0;
	{
		// M69: materials that read the TEV registers C0-C2 / A0-A2: their values, once per material (bulborbs / pellets)
		static uint32_t rseen[64]; static int nr = 0;
		bool reads = false;
		for (int s = 0; s < C.nstg && s < MAXSTG && !reads; ++s)
			for (int k = 0; k < 4; ++k) if ((C.stg[s].cc[k] >= 2 && C.stg[s].cc[k] <= 7) || (C.stg[s].ca[k] >= 1 && C.stg[s].ca[k] <= 3)) reads = true;
		bool known = !reads || nr >= 64;
		for (int i = 0; i < nr && !known; ++i) if (rseen[i] == C.sig) known = true;
		if (!known) {
			rseen[nr++] = C.sig;
			printf("[gpu] material %08x registers: C0 %d,%d,%d,%d C1 %d,%d,%d,%d C2 %d,%d,%d,%d | colour 1 kind %d/%d %d,%d,%d,%d | %d stages, PICA %d, note 0x%x\n",
			       C.sig, C.tevReg[1][0], C.tevReg[1][1], C.tevReg[1][2], C.tevReg[1][3], C.tevReg[2][0], C.tevReg[2][1], C.tevReg[2][2],
			       C.tevReg[2][3], C.tevReg[3][0], C.tevReg[3][1], C.tevReg[3][2], C.tevReg[3][3], C.col1Kind, C.a1Kind, C.col1[0], C.col1[1],
			       C.col1[2], C.col1[3], C.nstg, T.nstage, T.note);
		}
		// M80: each new C0 value of such a material (pellets of each colour), with the PICA constants it became
		static uint32_t vseen[64]; static int nv = 0;
		if (reads && nv < 64) {
			const uint32_t key = C.sig * 2654435761u ^ (uint32_t)((C.tevReg[1][0] & 255) | ((C.tevReg[1][1] & 255) << 8) | ((C.tevReg[1][2] & 255) << 16) | ((C.tevReg[1][3] & 255) << 24));
			bool seenV = false;
			for (int i = 0; i < nv && !seenV; ++i) seenV = vseen[i] == key;
			// (M81: at most 6 values per material: the title's particles used up the whole list in M80)
			static uint32_t psig[64]; static uint8_t pcnt[64]; static int np = 0;
			int pi = 0;
			while (pi < np && psig[pi] != C.sig) ++pi;
			if (pi == np && np < 64) { psig[np] = C.sig; pcnt[np] = 0; ++np; }
			if (pi < np && pcnt[pi] >= 6) seenV = true;
			else if (pi < np && !seenV) ++pcnt[pi];
			if (!seenV) {
				vseen[nv++] = key;
				printf("[gpu] material %08x C0 %d,%d,%d,%d -> PICA constants", C.sig, C.tevReg[1][0], C.tevReg[1][1], C.tevReg[1][2], C.tevReg[1][3]);
				for (int i = 0; i < T.nstage && i < GPU_NSTAGE; ++i) printf(" %08lx", (unsigned long)T.st[i].color);
				printf(" note 0x%x\n", T.note);
			}
		}
	}
	if (!T.unsupported) return;
	// Log each odd material once, and only the first few: once the table was full this printed (and flushed to the
	// SD card) on every draw -- that alone cost over a second per two seconds of play in the first level.
	if (nseen >= 48) return;
	for (int i = 0; i < nseen; ++i) if (seen[i] == C.sig) return;
	seen[nseen++] = C.sig;
	printf("[gpu] material %08x: unsupported TEV features 0x%x:", C.sig, T.note);
	static const char* names[] = { "stages>6", "compare", "scale0.5", "bias+0.5", "out-reg", "swap", "colour1", "units>3", "two-consts", "prev+lerp", "reg-readback" };
	for (int b = 0; b < 11; ++b) if (T.note & (1u << b)) printf(" %s", names[b]);
	printf("\n");
	for (int s = 0; s < C.nstg && s < 8; ++s) {
		const TevStageC& t = C.stg[s];
		printf("[gpu]   gx stage %d: c(%d %d %d %d) a(%d %d %d %d) cop%d bias%d sc%d out%d | aop%d bias%d sc%d out%d | ras%d samp%d kc%d,%d,%d ka%d\n", s,
		       t.cc[0], t.cc[1], t.cc[2], t.cc[3], t.ca[0], t.ca[1], t.ca[2], t.ca[3], t.cop, t.cbias, t.cscale, t.cout,
		       t.aop, t.abias, t.ascale, t.aout, t.ras, t.samp, t.kc[0], t.kc[1], t.kc[2], t.ka);
	}
	fflush(stdout);
}

static void gpu_fill_texgen(GpuTexgen& g, int coord, uint32_t& note)
{
	memset(&g, 0, sizeof(g));
	g.row0[0] = 1.f; g.row1[1] = 1.f;
	if (coord < 0 || coord > 7) return;
	const TGen& tg = gTG[coord];
	const int src = tg.active ? tg.src : (int)(GX_TG_TEX0 + coord);
	const int mi = tg.active ? tg.mtx : (int)GX_IDENTITY;
	bool texSrc = false;
	if (tg.active && tg.type != GX_TG_MTX2X4 && tg.type != GX_TG_MTX3X4) note |= 1u;      // bump / SRTG
	if (src == GX_TG_POS) g.selPos = 1.f;
	else if (src == GX_TG_NRM) g.selNrm = 1.f;
	else if (src >= GX_TG_TEX0 && src <= GX_TG_TEX7) {
		const int n = src - GX_TG_TEX0;
		if (n < 3) g.selTc[n] = 1.f; else note |= 2u;
		texSrc = true;
	} else if (src >= GX_TG_TEXCOORD0 && src <= GX_TG_TEXCOORD6) {
		const int n = src - GX_TG_TEXCOORD0;
		if (n < 3) g.selTc[n] = 1.f; else note |= 2u;
		texSrc = true;
	} else note |= 4u;
	if (tg.active && tg.type == GX_TG_MTX3X4) note |= 8u;                                   // projective
	if (mi == (int)GX_IDENTITY || mi >= 64 || mi < 0) return;
	const float* t = gTexM[mi];
	for (int k = 0; k < 4; ++k) { g.row0[k] = t[k]; g.row1[k] = t[4 + k]; }
	if (texSrc) {                                // GX feeds (s, t, 1): the z column acts as a translation
		g.row0[3] += g.row0[2]; g.row1[3] += g.row1[2];
		g.row0[2] = 0.f; g.row1[2] = 0.f;
	}
}

static void gpu_fill_chan(GpuChan& c, uint32_t& note)
{
	memset(&c, 0, sizeof(c));
	const Chan& ch = gCh[0];
	c.lit = ch.en ? 1 : 0;
	c.matVtx = ch.matSrc == GX_SRC_VTX; c.aMatVtx = ch.aMatSrc == GX_SRC_VTX; c.ambVtx = ch.ambSrc == GX_SRC_VTX;
	for (int k = 0; k < 3; ++k) c.amb[k] = ch.amb[k];
	for (int k = 0; k < 4; ++k) c.mat[k] = ch.mat[k];
	if (ch.aEn) note |= 16u;                      // lit alpha channel
	if (!ch.en) return;
	if (ch.diff == GX_DF_NONE) { c.diffUseN = 0.f; c.diffConst = 1.f; } else { c.diffUseN = 1.f; c.diffConst = 0.f; }
	if (ch.diff == GX_DF_SIGN) note |= 32u;       // unclamped N.L
	if (ch.attn == GX_AF_SPEC) note |= 64u;
	for (int i = 0; i < 8; ++i) {
		if (!(ch.mask & (1u << i)) || !gLights[i].active) continue;
		if (c.nlight >= GPU_NLIGHT) { note |= 128u; break; }
		const Light& L = gLights[i];
		GpuLight& o = c.light[c.nlight++];
		for (int k = 0; k < 3; ++k) { o.pos[k] = L.pos[k]; o.col[k] = L.col[k]; }
		const float dl = sqrtf(L.dir[0] * L.dir[0] + L.dir[1] * L.dir[1] + L.dir[2] * L.dir[2]);
		for (int k = 0; k < 3; ++k) o.ndir[k] = dl > 1e-6f ? L.dir[k] / dl : 0.f;
		if (ch.attn == GX_AF_NONE) { o.a[0] = 1.f; o.a[1] = 0.f; o.a[2] = 0.f; o.k[0] = 1.f; o.k[1] = 0.f; o.k[2] = 0.f; }
		else {
			for (int k = 0; k < 3; ++k) { o.a[k] = L.a[k]; o.k[k] = L.k[k]; }
			// all-zero distance terms: the CPU path lights nothing (division guard), the shader would divide by its epsilon
			if (o.k[0] <= 0.f && o.k[1] <= 0.f && o.k[2] <= 0.f) { o.a[0] = o.a[1] = o.a[2] = 0.f; o.k[0] = 1.f; }
		}
	}
}

// The compare settings reduce to a table of 256 pass/fail entries; the PICA can do "alpha >= ref" style tests.
static void gpu_alpha_test_scan(const RasterCtx& C, int& en, int& func, int& ref, uint32_t& note);
// the table only changes when build_ctx rebuilds it (gAlphaTblSerial), so its reduction is kept until then
static void gpu_alpha_test(const RasterCtx& C, int& en, int& func, int& ref, uint32_t& note)
{
	en = 0; func = PF_ALWAYS; ref = 0;
	if (!C.alphaTest) return;
	static uint32_t cSer = 0xFFFFFFFFu;
	static int cEn, cFunc, cRef;
	static uint32_t cNote;
	if (&C == &gRC && cSer == gAlphaTblSerial) { en = cEn; func = cFunc; ref = cRef; note |= cNote; return; }
	uint32_t n = 0;
	gpu_alpha_test_scan(C, en, func, ref, n);
	note |= n;
	if (&C == &gRC) { cSer = gAlphaTblSerial; cEn = en; cFunc = func; cRef = ref; cNote = n; }
}
static void gpu_alpha_test_scan(const RasterCtx& C, int& en, int& func, int& ref, uint32_t& note)
{
	en = 0; func = PF_ALWAYS; ref = 0;
	if (!C.alphaTest) return;
	const uint8_t* t = C.alphaPass;
	int first = -1, last = -1, count = 0;
	for (int a = 0; a < 256; ++a) if (t[a]) { if (first < 0) first = a; last = a; ++count; }
	if (count == 256) return;
	en = 1;
	if (count == 0) { func = PF_NEVER; return; }
	const bool contiguous = last - first + 1 == count;
	if (first == 0 && contiguous) { func = PF_LEQUAL; ref = last; return; }
	if (last == 255 && contiguous) { func = PF_GEQUAL; ref = first; return; }
	if (count == 1) { func = PF_EQUAL; ref = first; return; }
	if (count == 255) { int miss = 0; while (t[miss]) ++miss; func = PF_NOTEQUAL; ref = miss; return; }
	note |= 256u;                                  // a band: approximate with its lower edge
	func = PF_GEQUAL; ref = first;
}

static inline int iround(float v) { return (int)floorf(v + 0.5f); }

// gpu_map_tev is a pure function of the material: the TEV stages, the samplers they use (which texmap / coordinate
// set, texture present or not), the TEV registers and the colour-1 constant. The material context is rebuilt hundreds
// of times a frame (every state write of a display list marks it dirty), but a scene only has a few dozen different
// materials, so the combiner program of each is kept and reused instead of being worked out again. The key holds every
// input the mapper reads, so a cached program is always exactly the one it would build.
// M54: the key puts the stages last and only the stages in use are hashed / compared (it used to hash all 16 stages,
// ~800 instructions per material change, every draw).
struct TevKeyHead {
	int nstg;
	uint8_t hasTex[MAXSAMP];
	int sMap[MAXSAMP], sCoord[MAXSAMP];
	int tevReg[4][4];
	int16_t col1[4];
	uint8_t col1Kind, a1Kind, pad0, pad1;
};
struct TevKey {
	TevKeyHead h;
	TevStageC stg[MAXSTG];
};
static_assert(sizeof(TevKeyHead) % 4 == 0, "TevKey is hashed as words");
static_assert(offsetof(TevKey, stg) == sizeof(TevKeyHead), "stages follow the head");
struct TevMemo { bool used; uint32_t len; TevKey key; GpuTev out; };
enum { TEVMEMO_N = 512 };   // M91: was 128: busy scenes (day starts) have more materials than that and kept missing
static TevMemo* gTevMemo = 0;
static unsigned gTevMemoHit = 0, gTevMemoMiss = 0;
static uint8_t gTevMemoNext[TEVMEMO_N / 2];   // per pair: which place the next new key takes
static int gTevKeyTrim = 1;                    // gfx.txt tevkey=0 = M72 keys
extern "C" int ctr_cfg_int(const char* key, int def);

// ---- M77: material patterns ----
// Particles, the bottom-screen HUD and the map screens draw the same material over and over with a different colour
// each time (a fading particle, a counter's tint): every one was a new key above, so its program was worked out again
// (200-300 a frame in Forest of Hope fights, ~5 ms of the render thread). The mapper only looks at a colour value to
// see whether it is 0, 255, or equal to another value of the material, and otherwise copies it into a stage's constant
// colour. So a material is also stored as a pattern: the key with every value replaced by its class (0, 255, or "the
// same as value n"), the program, and for each constant-colour byte either a fixed byte or which value it is. A new
// colour then only fills the bytes in. When a pattern is made, the mapper is run on the real values and on two sets of
// stand-in values; only if all three agree on everything but those bytes (and each byte is clearly one value) is the
// pattern kept, otherwise that pattern always uses the mapper. gfx.txt tevpattern=0 = off.
enum { TEVG_N = 512, TEVG_SLOTS = 20 + 4 * MAXSTG };   // M91: was 256 and one place per pattern (patterns were
                                                     // made again ~13 a frame in play, ~30 at a day's start)
static uint8_t gTevGNext[TEVG_N / 2];
struct TevGMemo { uint8_t used, gen; uint32_t len; TevKey key; GpuTev out; uint8_t map[GPU_NSTAGE][4]; };
static TevGMemo* gTevG = 0;
static int gTevPattern = -1;
static unsigned gTevGHit = 0, gTevGMade = 0, gTevGNo = 0;
// the values of a key in a fixed order: TEV registers, colour 1, then each stage's konst colour and alpha
static int tevg_vals(const TevKey& k, int nst, int* v)
{
	int n = 0;
	for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) v[n++] = k.h.tevReg[r][c];
	for (int c = 0; c < 4; ++c) v[n++] = k.h.col1[c];
	for (int s = 0; s < nst; ++s) { v[n++] = k.stg[s].kc[0]; v[n++] = k.stg[s].kc[1]; v[n++] = k.stg[s].kc[2]; v[n++] = k.stg[s].ka; }
	return n;
}
static void tevg_put_key(TevKey& k, int nst, const int* v)
{
	int n = 0;
	for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) k.h.tevReg[r][c] = v[n++];
	for (int c = 0; c < 4; ++c) k.h.col1[c] = (int16_t)v[n++];
	for (int s = 0; s < nst; ++s) { k.stg[s].kc[0] = (int16_t)v[n++]; k.stg[s].kc[1] = (int16_t)v[n++]; k.stg[s].kc[2] = (int16_t)v[n++]; k.stg[s].ka = (int16_t)v[n++]; }
}
static void tevg_put_ctx(RasterCtx& C, int nst, const int* v)
{
	int n = 0;
	for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) C.tevReg[r][c] = v[n++];
	for (int c = 0; c < 4; ++c) C.col1[c] = (int16_t)v[n++];
	for (int s = 0; s < nst; ++s) { C.stg[s].kc[0] = (int16_t)v[n++]; C.stg[s].kc[1] = (int16_t)v[n++]; C.stg[s].kc[2] = (int16_t)v[n++]; C.stg[s].ka = (int16_t)v[n++]; }
}
static inline uint8_t tevg_byte(uint32_t c, int b) { return (uint8_t)(c >> (b * 8)); }
// the program without its constant colours, for comparing runs
static void tevg_strip(GpuTev& t) { for (int i = 0; i < GPU_NSTAGE; ++i) t.st[i].color = 0; }

// k: the trimmed exact key (unused values zero). true = out holds the program (pattern found or made)
static bool tevg_map(const RasterCtx& C, const int* samplerMap, const int* samplerCoord, const TevKey& k, int nst, size_t len, GpuTev& out)
{
	if (gTevPattern < 0) gTevPattern = ctr_cfg_int("tevpattern", 1) == 1 ? 1 : 0;
	if (!gTevPattern) return false;
	if (!gTevG) { gTevG = (TevGMemo*)calloc(TEVG_N, sizeof(TevGMemo)); if (!gTevG) { gTevPattern = 0; return false; } }
	int val[TEVG_SLOTS], cls[TEVG_SLOTS], clsVal[TEVG_SLOTS];
	const int n = tevg_vals(k, nst, val);
	int nc = 0;
	for (int i = 0; i < n; ++i) {
		const int x = val[i];
		if (x < 0 || x > 255) return false;              // (out-of-range register values: the exact path)
		if (x == 0) { cls[i] = 0; continue; }
		if (x == 255) { cls[i] = 255; continue; }
		if (x == 128) { cls[i] = 128; continue; }   // (M82: the mapper's own constants HALF / 0.5 are 128: equal to it matters)
		int j = 0;
		while (j < nc && clsVal[j] != x) ++j;
		if (j == nc) clsVal[nc++] = x;
		cls[i] = 256 + j;
	}
	static TevKey g;
	memcpy(&g, &k, len);
	tevg_put_key(g, nst, cls);
	uint32_t h = 2166136261u;
	typedef uint32_t __attribute__((may_alias)) WordA;
	const WordA* w = (const WordA*)&g;
	for (size_t i = 0; i < len / 4; ++i) h = (h ^ w[i]) * 16777619u;
	// (M91: two places per pattern, the newer one replaced first, as the exact memo)
	const unsigned g0 = (h ^ (h >> 13)) & (TEVG_N - 1), g1 = g0 ^ 1;
	TevGMemo* hit = nullptr;
	for (unsigned gi : { g0, g1 }) {
		TevGMemo& c = gTevG[gi];
		if (c.used && c.len == len && memcmp(&c.key, &g, len) == 0) { hit = &c; gTevGNext[g0 >> 1] = (uint8_t)(gi == g0); break; }
	}
	if (!hit) { hit = &gTevG[gTevGNext[g0 >> 1] ? g1 : g0]; gTevGNext[g0 >> 1] ^= 1; hit->used = 0; }
	TevGMemo& e = *hit;
	if (e.used) {
		if (!e.gen) return false;
		out = e.out;
		for (int i = 0; i < out.nstage && i < GPU_NSTAGE; ++i)
			for (int b = 0; b < 4; ++b) {
				const uint8_t m = e.map[i][b];
				if (m == 0xFF) continue;
				out.st[i].color = (out.st[i].color & ~(0xFFu << (b * 8))) | ((uint32_t)clsVal[m] << (b * 8));
			}
		++gTevGHit;
		return true;
	}
	// make the pattern: the real run, then two runs with stand-in values (distinct per class, never 0 / 255, never a
	// real value of the material)
	GpuTev real, ra, rb;
	gpu_map_tev(C, samplerMap, samplerCoord, real);
	out = real;
	e.used = 1; e.gen = 0; e.len = (uint32_t)len; memcpy(&e.key, &g, len);
	++gTevGMade;
	int tagA[TEVG_SLOTS], tagB[TEVG_SLOTS];
	{
		bool usedV[256]; memset(usedV, 0, sizeof(usedV));
		usedV[128] = true;
		for (int j = 0; j < nc; ++j) usedV[clsVal[j]] = true;
		int a = 1, b = 254;
		for (int j = 0; j < nc; ++j) {
			while (a < 255 && usedV[a]) ++a;
			if (a >= 255) { ++gTevGNo; return true; }
			tagA[j] = a; usedV[a] = true;
			while (b > 0 && usedV[b]) --b;
			if (b <= 0) { ++gTevGNo; return true; }
			tagB[j] = b; usedV[b] = true;
		}
	}
	static RasterCtx T;
	int tv[TEVG_SLOTS];
	for (int pass = 0; pass < 2; ++pass) {
		T = C;
		for (int i = 0; i < n; ++i) { const int c = cls[i]; tv[i] = c < 256 ? c : (pass ? tagB[c - 256] : tagA[c - 256]); }
		tevg_put_ctx(T, nst, tv);
		gpu_map_tev(T, samplerMap, samplerCoord, pass ? rb : ra);
	}
	GpuTev s0 = real, s1 = ra, s2 = rb;
	tevg_strip(s0); tevg_strip(s1); tevg_strip(s2);
	if (memcmp(&s0, &s1, sizeof(GpuTev)) != 0 || memcmp(&s0, &s2, sizeof(GpuTev)) != 0) { ++gTevGNo; return true; }
	for (int i = 0; i < GPU_NSTAGE; ++i)
		for (int b = 0; b < 4; ++b) {
			const uint8_t x = tevg_byte(real.st[i].color, b), ya = tevg_byte(ra.st[i].color, b), yb = tevg_byte(rb.st[i].color, b);
			if (x == ya && x == yb) { e.map[i][b] = 0xFF; continue; }
			int j = 0;
			while (j < nc && !(tagA[j] == ya && tagB[j] == yb && clsVal[j] == x)) ++j;
			if (j == nc) { ++gTevGNo; return true; }
			e.map[i][b] = (uint8_t)j;
		}
	e.out = real;
	e.gen = 1;
	return true;
}

static void gpu_map_tev_cached(const RasterCtx& C, const int* samplerMap, const int* samplerCoord, GpuTev& out)
{
	static TevKey k;
	const int nst = C.nstg < 0 ? 0 : (C.nstg > MAXSTG ? MAXSTG : C.nstg);
	memset(&k.h, 0, sizeof(k.h));
	k.h.nstg = C.nstg;
	for (int s = 0; s < nst; ++s) {
		k.stg[s] = C.stg[s];
		const int si = C.stg[s].samp;
		if (si >= 0 && si < MAXSAMP) {
			k.h.hasTex[si] = C.samp[si].tex != 0 ? 1 : 2;
			k.h.sMap[si] = samplerMap[si];
			k.h.sCoord[si] = samplerCoord[si];
		}
	}
	memcpy(k.h.tevReg, C.tevReg, sizeof(k.h.tevReg));
	memcpy(k.h.col1, C.col1, sizeof(k.h.col1));
	k.h.col1Kind = C.col1Kind; k.h.a1Kind = C.a1Kind;
	if (gTevKeyTrim) {
		// M73: only what the stages read goes into the key. A register, konst colour or channel-1 colour that no stage
		// reads cannot change the program, but the last pellet's or particle's value made every later material a new
		// key: ~80-390 programs worked out per frame in Forest of Hope (2-6 ms of the render thread).
		bool reg[4] = { false, false, false, false }, ras1 = false;
		for (int s = 0; s < nst; ++s) {
			TevStageC& t = k.stg[s];
			bool kc = false, ka = false;
			for (int j = 0; j < 4; ++j) {
				const int c = t.cc[j], a = t.ca[j];
				if (c <= 7) reg[c >> 1] = true;
				if (c == 14) kc = true;
				if (a <= 3) reg[a] = true;
				if (a == 6) ka = true;
			}
			if (t.ras == 1) ras1 = true;
			if (!kc) { t.kc[0] = t.kc[1] = t.kc[2] = 0; }
			if (!ka) t.ka = 0;
		}
		for (int r = 0; r < 4; ++r)
			if (!reg[r]) memset(k.h.tevReg[r], 0, sizeof(k.h.tevReg[r]));
		if (!ras1) { memset(k.h.col1, 0, sizeof(k.h.col1)); k.h.col1Kind = 0; k.h.a1Kind = 0; }
	}
	if (!gTevMemo) { gTevMemo = (TevMemo*)calloc(TEVMEMO_N, sizeof(TevMemo)); gTevKeyTrim = ctr_cfg_int("tevkey", 1) == 1 ? 1 : 0; }
	if (!gTevMemo || C.nstg != nst) { gpu_map_tev(C, samplerMap, samplerCoord, out); return; }
	// bytes that matter: the head and the stages in use, rounded up to whole words (the pad bytes zeroed)
	size_t len = sizeof(TevKeyHead) + sizeof(TevStageC) * (size_t)nst;
	const size_t lenw = (len + 3) & ~(size_t)3;
	if (lenw > len) memset((uint8_t*)&k + len, 0, lenw - len);
	len = lenw;
	uint32_t h = 2166136261u;
	typedef uint32_t __attribute__((may_alias)) WordA;
	const WordA* w = (const WordA*)&k;
	for (size_t i = 0; i < len / 4; ++i) h = (h ^ w[i]) * 16777619u;
	// (M73: two places per key, the newer one replaced first)
	const unsigned i0 = (h ^ (h >> 16)) & (TEVMEMO_N - 1), i1 = i0 ^ 1;
	for (unsigned i : { i0, i1 }) {
		TevMemo& e = gTevMemo[i];
		if (e.used && e.len == len && memcmp(&e.key, &k, len) == 0) { out = e.out; ++gTevMemoHit; gTevMemoNext[i0 >> 1] = (uint8_t)(i == i0); return; }
	}
	TevMemo& e = gTevMemo[gTevMemoNext[i0 >> 1] ? i1 : i0];
	gTevMemoNext[i0 >> 1] ^= 1;
	if (!(gTevKeyTrim && tevg_map(C, samplerMap, samplerCoord, k, nst, len, out)))
		gpu_map_tev(C, samplerMap, samplerCoord, out);
	e.used = true; e.len = (uint32_t)len; memcpy(&e.key, &k, len); e.out = out;
	++gTevMemoMiss;
}

static void gpu_build_state(GpuState& S, uint32_t& note)
{
	const RasterCtx& C = gRC;
	memset(&S, 0, sizeof(S));
	note = 0;
	memcpy(S.proj, gProj, sizeof(S.proj));

	// viewport / scissor in logical 400x240 pixels: the 640x480 GX screen fills the whole top screen. The game is told
	// the screen is 5:3 (pc_gfx_get_current_aspect_ratio), so its 3D widens the view (hor+) instead of stretching.
	{
		// (the bottom screen: the game's 640x480 2D space onto 320x240, see ctr_radar.cpp)
		const bool bot = gCtrBottomPass != 0;
		const float kx = bot ? 0.5f : (gFullWidth ? 400.f / 640.f : 0.5f), ox = bot ? 0.f : (gFullWidth ? 0.f : 40.f), k = 0.5f;
		const float scrW = bot ? 320.f : 400.f;
		const float vx0 = ox + gVpX * kx, vy0 = gVpY * k, vx1 = ox + (gVpX + gVpW) * kx, vy1 = (gVpY + gVpH) * k;
		S.vpX = iround(vx0); S.vpY = iround(vy0); S.vpW = iround(vx1) - S.vpX; S.vpH = iround(vy1) - S.vpY;
		float sx0 = ox + gScX * kx, sy0 = gScY * k, sx1 = ox + (gScX + gScW) * kx, sy1 = (gScY + gScH) * k;
		if (sx0 < vx0) sx0 = vx0;
		if (sy0 < vy0) sy0 = vy0;
		if (sx1 > vx1) sx1 = vx1;
		if (sy1 > vy1) sy1 = vy1;
		if (sx0 < ox) sx0 = ox;
		if (sy0 < 0.f) sy0 = 0.f;
		if (sx1 > scrW - ox) sx1 = scrW - ox;
		if (sy1 > 240.f) sy1 = 240.f;
		S.scEn = 1; S.scL = iround(sx0); S.scT = iround(sy0); S.scR = iround(sx1); S.scB = iround(sy1);
	}

	// fog: only perspective draws (GX projection row 3 = 0 0 -1 0); the 2D screens switch it off anyway
	if (gFogReq && gFogAllowed && S.proj[14] == -1.f && S.proj[15] == 0.f) {
		S.fogOn = 1; S.fogStart = gFogStart; S.fogEnd = gFogEnd; S.fogColor = gFogRGB;
	}

	S.cull = gPipe.cull;
	if (gCullFlip && (S.cull == 1 || S.cull == 2)) S.cull = 3 - S.cull;
	S.zEn = gPipe.zCompare != 0; S.zFunc = gPipe.zFunc; S.zWrite = gPipe.zUpdate != 0;
	S.colMask = (gColorUpd ? PW_RGB : 0) | (gAlphaUpd ? PW_A : 0);
	switch (gPipe.blendType) {
	case GX_BM_BLEND:
		if (gPipe.blendSrc == GX_BL_ONE && gPipe.blendDst == GX_BL_ZERO) S.blendKind = 0;
		else { S.blendKind = 1; S.bsrc = gPipe.blendSrc; S.bdst = gPipe.blendDst; }
		break;
	case GX_BM_SUBTRACT: S.blendKind = 2; S.bsrc = gPipe.blendSrc; S.bdst = gPipe.blendDst; break;
	default: S.blendKind = 0; break;
	}
	gpu_alpha_test(C, S.atEn, S.atFunc, S.atRef, note);

	// TEV program (cached until the material set-up changes)
	if (gTevCacheSerial != gRcSerial) {
		const uint64_t tt0 = prof_now();
		gpu_map_tev_cached(C, gSampMap, gSampCoord, gTevCache);
		gGP.tev += prof_now() - tt0;
		gTevCacheSerial = gRcSerial;
		gpu_note_material(C, gTevCache);
	}
	S.tev = gTevCache;
	if (gTevCache.unsupported) ++gGP.unsup;

	gpu_fill_chan(S.chan, note);
	for (int u = 0; u < GPU_NUNIT; ++u) {
		S.tex[u] = 0;
		S.wrapS[u] = 0; S.wrapT[u] = 0;
		const int map = S.tev.unitMap[u];
		if (map < 0) { GpuTexgen& g = S.tg[u]; memset(&g, 0, sizeof(g)); g.row0[0] = 1.f; g.row1[1] = 1.f; continue; }
		gpu_fill_texgen(S.tg[u], S.tev.unitCoord[u], note);
		const TexImg* ti = (map < 8) ? gTexSel[map] : 0;
		if (ti && ti->gpu) { S.tex[u] = ti->gpu; S.wrapS[u] = ti->wrapS; S.wrapT[u] = ti->wrapT; }
		else ++gGP.noTex;
	}
	// diagnostics: the first draws of the game (the Nintendo logo) in full
	if (gCtrDiagNext > 0) {
		--gCtrDiagNext;
		printf("[diag] draw: blend %d (%d,%d) atest %d f%d r%d nstg %d nsamp %d | gx stages %d\n", S.blendKind, S.bsrc, S.bdst, S.atEn, S.atFunc,
		       S.atRef, S.tev.nstage, C.nsamp, C.nstg);
		printf("[diag]   chan0 lit %d matVtx %d mat %.2f,%.2f,%.2f,%.2f amb %.2f,%.2f,%.2f lights %d | C0 %d,%d,%d,%d C1 %d,%d,%d,%d C2 %d,%d,%d,%d | col1 kind %d %d,%d,%d\n",
		       S.chan.lit, S.chan.matVtx, S.chan.mat[0], S.chan.mat[1], S.chan.mat[2], S.chan.mat[3], S.chan.amb[0], S.chan.amb[1], S.chan.amb[2],
		       S.chan.nlight, C.tevReg[1][0], C.tevReg[1][1], C.tevReg[1][2], C.tevReg[1][3], C.tevReg[2][0], C.tevReg[2][1], C.tevReg[2][2],
		       C.tevReg[2][3], C.tevReg[3][0], C.tevReg[3][1], C.tevReg[3][2], C.tevReg[3][3], C.col1Kind, C.col1[0], C.col1[1], C.col1[2]);
		for (int k = 0; k < C.nstg && k < 4; ++k) {
			const TevStageC& t = C.stg[k];
			printf("[diag]   gx %d: c(%d %d %d %d) a(%d %d %d %d) ras%d samp%d\n", k, t.cc[0], t.cc[1], t.cc[2], t.cc[3], t.ca[0], t.ca[1], t.ca[2],
			       t.ca[3], t.ras, t.samp);
		}
		for (int k = 0; k < S.tev.nstage && k < GPU_NSTAGE; ++k) {
			const PicaStage& p = S.tev.st[k];
			printf("[diag]   pica %d: src %04x/%04x op %04x/%04x fn %d/%d col %08lx\n", k, p.srcRgb, p.srcAlpha, p.opRgb, p.opAlpha, p.funcRgb,
			       p.funcAlpha, (unsigned long)p.color);
		}
		for (int u = 0; u < GPU_NUNIT; ++u)
			printf("[diag]   unit %d: map %d coord %d tex %p\n", u, S.tev.unitMap[u], S.tev.unitCoord[u], (void*)S.tex[u]);
		for (int k = 0; k < C.nsamp && k < 2; ++k) {
			const TexImg* ti = C.samp[k].tex;
			printf("[diag]   samp %d: tex %p %dx%d gpu %p px %p\n", k, (const void*)ti, ti ? ti->w : 0, ti ? ti->h : 0, ti ? (void*)ti->gpu : 0,
			       ti ? (void*)ti->px : 0);
		}
		fflush(stdout);
	}
}

// ---------------------------------------------------------------------------
// geometry chunks
// ---------------------------------------------------------------------------
enum { CUR_MTX = 255, MAX_CHUNK_VERTS = 60000 };

struct GChunk {
	GpuGeom g;
	int npal;
	uint8_t pal[GPU_PAL_MAX];
	// M66: bounds of the positions (before the matrix) when every vertex uses one matrix, for the off-screen test
	uint8_t hasBox;
	float bmin[3], bmax[3];
};
extern "C" int ctr_cfg_int(const char* key, int def);
unsigned gCullChunks = 0, gCullTris = 0, gCullTested = 0, gCullFar = 0;
int gChunkCull = -1;   // gfx.txt chunkcull=0 turns the off-screen test off
// M69 (user-approved trade "shorter view distance"): pieces wholly beyond this percentage of the way from fog start
// to fog end are not drawn (the 3DS draws no fog, so the game's fog range is only a measure). gfx.txt farcut=N, 0 = off.
int gFarCut = -1;
extern "C" { float gCtrGameFogStart = 0.f, gCtrGameFogEnd = 0.f; volatile unsigned gCtrGameFogSerial = 0; }
static bool gGameFogFresh = false;   // the map was drawn with the game's fog range since the last worker frame

struct ChunkBuilder {
	GpuVtx* v; int nv, capV;
	uint16_t* ix; int ni, capI;
	uint8_t pal[GPU_PAL_MAX]; int npal;
	unsigned palOverflow;
} gCB;

static void cb_reset() { gCB.nv = 0; gCB.ni = 0; gCB.npal = 0; }

static bool cb_grow_v(int need)
{
	if (need <= gCB.capV) return true;
	int cap = gCB.capV ? gCB.capV : 2048;
	while (cap < need) cap *= 2;
	GpuVtx* p = (GpuVtx*)realloc(gCB.v, sizeof(GpuVtx) * (size_t)cap);
	if (!p) return false;
	gCB.v = p; gCB.capV = cap;
	return true;
}

static bool cb_grow_i(int need)
{
	if (need <= gCB.capI) return true;
	int cap = gCB.capI ? gCB.capI : 4096;
	while (cap < need) cap *= 2;
	uint16_t* p = (uint16_t*)realloc(gCB.ix, sizeof(uint16_t) * (size_t)cap);
	if (!p) return false;
	gCB.ix = p; gCB.capI = cap;
	return true;
}

// palette slot of a matrix id (appends it); -1 when the palette is full
static int cb_slot(unsigned id)
{
	for (int i = 0; i < gCB.npal; ++i) if (gCB.pal[i] == id) return i;
	if (gCB.npal >= GPU_PAL_MAX) return -1;
	gCB.pal[gCB.npal] = (uint8_t)id;
	return gCB.npal++;
}

static inline unsigned norm_mtx(unsigned id) { return id < 64 ? id : 0; }

static void cb_fill_vertex(GpuVtx& o, const RawVtx& rv, unsigned mtxId /* CUR_MTX or a slot id */, int slot)
{
	(void)mtxId;
	o.pos[0] = rv.pos[0]; o.pos[1] = rv.pos[1]; o.pos[2] = rv.pos[2];
	o.nrm[0] = rv.nrm[0]; o.nrm[1] = rv.nrm[1]; o.nrm[2] = rv.nrm[2];
	o.col[0] = rv.c0[0]; o.col[1] = rv.c0[1]; o.col[2] = rv.c0[2]; o.col[3] = rv.c0[3];
	o.idx = (float)(slot * 3);
	for (int k = 0; k < 3; ++k) { o.tc[k][0] = rv.tc[k][0]; o.tc[k][1] = rv.tc[k][1]; }
}

// appends the triangles of one primitive; vid[] maps the primitive's vertices to chunk vertices
static bool cb_tris(int type, const uint16_t* vid, int n)
{
	int add = 0;
	switch (type) {
	case GX_QUADS: add = (n / 4) * 6; break;
	case GX_TRIANGLES: add = (n / 3) * 3; break;
	case GX_TRIANGLESTRIP: case GX_TRIANGLEFAN: add = n >= 3 ? (n - 2) * 3 : 0; break;
	default: return true;
	}
	if (!add) return true;
	if (!cb_grow_i(gCB.ni + add)) return false;
	uint16_t* o = gCB.ix + gCB.ni;
	switch (type) {
	case GX_QUADS:
		for (int i = 0; i + 3 < n; i += 4) {
			*o++ = vid[i]; *o++ = vid[i + 1]; *o++ = vid[i + 2];
			*o++ = vid[i]; *o++ = vid[i + 2]; *o++ = vid[i + 3];
		}
		break;
	case GX_TRIANGLES:
		for (int i = 0; i + 2 < n; i += 3) { *o++ = vid[i]; *o++ = vid[i + 1]; *o++ = vid[i + 2]; }
		break;
	case GX_TRIANGLESTRIP:
		for (int i = 0; i + 2 < n; ++i) {
			if (i & 1) { *o++ = vid[i + 1]; *o++ = vid[i]; *o++ = vid[i + 2]; }
			else { *o++ = vid[i]; *o++ = vid[i + 1]; *o++ = vid[i + 2]; }
		}
		break;
	case GX_TRIANGLEFAN:
		for (int i = 1; i + 1 < n; ++i) { *o++ = vid[0]; *o++ = vid[i]; *o++ = vid[i + 1]; }
		break;
	}
	gCB.ni += add;
	return true;
}

// copies the builder's contents into an arena; false if the arena is full
static bool cb_emit(GChunk& out, bool useStatic)
{
	memset(&out, 0, sizeof(out));
	if (gCB.ni < 3 || gCB.nv < 1) return true;   // nothing to draw (leaves g.ni == 0)
	const size_t vb = sizeof(GpuVtx) * (size_t)gCB.nv, ib = sizeof(uint16_t) * (size_t)gCB.ni;
	uint8_t* mem = (uint8_t*)(useStatic ? ctr_gpu_alloc_static(vb + ib + 16) : ctr_gpu_alloc_stream(vb + ib + 16));
	if (!mem) return false;
	memcpy(mem, gCB.v, vb);
	// index buffer starts 16-byte aligned behind the vertices
	uint16_t* ip = (uint16_t*)(mem + ((vb + 15) & ~(size_t)15));
	memcpy(ip, gCB.ix, ib);
	out.g.v = (GpuVtx*)mem; out.g.idx = ip; out.g.nv = gCB.nv; out.g.ni = gCB.ni;
	out.npal = gCB.npal;
	memcpy(out.pal, gCB.pal, sizeof(out.pal));
	if (gCB.npal <= 1) {
		const GpuVtx* v = gCB.v;
		float lo[3] = { v[0].pos[0], v[0].pos[1], v[0].pos[2] }, hi[3] = { lo[0], lo[1], lo[2] };
		for (int i = 1; i < gCB.nv; ++i)
			for (int k = 0; k < 3; ++k) { const float p = v[i].pos[k]; if (p < lo[k]) lo[k] = p; if (p > hi[k]) hi[k] = p; }
		out.hasBox = 1;
		for (int k = 0; k < 3; ++k) { out.bmin[k] = lo[k]; out.bmax[k] = hi[k]; }
	}
	return true;
}

// M66: true when the chunk is certainly outside the view: all 8 corners of its box are beyond the same side of the
// clip volume (left / right / bottom / top) or all are behind the camera. Anything unsure is drawn.
// M69: also true when the whole box is farther than farDepth (eye-space distance, > 0; 0 = no limit)
static bool chunk_offscreen(const GChunk& c, const float* M /* 3x4 row major */, const float* P /* 4x4 row major */, float farDepth = 0.f)
{
	if (farDepth > 0.f) {
		// nearest point of the box along the view direction (view z < 0 in front of the camera)
		float zmax = M[11];
		for (int k = 0; k < 3; ++k) zmax += M[8 + k] * (M[8 + k] > 0.f ? c.bmax[k] : c.bmin[k]);
		if (-zmax > farDepth) { ++gCullFar; return true; }
	}
	unsigned all = 0x1F;
	for (int i = 0; i < 8; ++i) {
		const float x = (i & 1) ? c.bmax[0] : c.bmin[0], y = (i & 2) ? c.bmax[1] : c.bmin[1], z = (i & 4) ? c.bmax[2] : c.bmin[2];
		const float vx = M[0] * x + M[1] * y + M[2] * z + M[3];
		const float vy = M[4] * x + M[5] * y + M[6] * z + M[7];
		const float vz = M[8] * x + M[9] * y + M[10] * z + M[11];
		const float cx = P[0] * vx + P[1] * vy + P[2] * vz + P[3];
		const float cy = P[4] * vx + P[5] * vy + P[6] * vz + P[7];
		const float cw = P[12] * vx + P[13] * vy + P[14] * vz + P[15];
		unsigned o = 0;
		if (cw <= 1e-4f) o |= 16;
		else {
			if (cx < -cw) o |= 1;
			if (cx > cw) o |= 2;
			if (cy < -cw) o |= 4;
			if (cy > cw) o |= 8;
		}
		all &= o;
		if (!all) return false;
	}
	return all != 0;
}

// ---------------------------------------------------------------------------
// drawing a chunk with the live GX state
// ---------------------------------------------------------------------------
// sameState: the previous chunk drawn was in the same pure display list (nothing between them can change any GX
// state), so the draw state built for it still holds and only the matrix palette is new
// returns whether it drew (and so built or reused the draw state); an empty chunk leaves the state alone
static bool gpu_draw_chunk(const GChunk& c, bool sameState = false)
{
	if (c.g.ni < 3) return false;
	const uint64_t t0 = prof_now();
	static GpuState S;
	static GpuPalette P;
	static bool sValid = false;
	static unsigned sEpoch = 0;
	// (render thread: the state is a function of inputs that only change through counted commands, see ctr_rt.inc;
	// object matrices are not among them, so most display lists reuse the state of the one before)
	if (gRt ? (gDirty || !sValid || sEpoch != gWEpoch) : (!sameState || !sValid || gDirty)) {
		ensure_ctx();
		uint32_t note = 0;
		gpu_build_state(S, note);
		sValid = true;
		sEpoch = gWEpoch;
		++gWRebuilds;
	}
	P.n = c.npal > 0 ? c.npal : 1;
	if (c.npal == 0) { memcpy(P.m[0], gPos[gCurMtx < 64 ? gCurMtx : 0], sizeof(P.m[0])); }
	for (int k = 0; k < c.npal; ++k) {
		const unsigned id = c.pal[k] == CUR_MTX ? norm_mtx(gCurMtx) : norm_mtx(c.pal[k]);
		memcpy(P.m[k], gPos[id], sizeof(P.m[k]));
	}
	if (gChunkCull < 0) gChunkCull = ctr_cfg_int("chunkcull", 1) == 1 ? 1 : 0;
	if (gFarCut < 0) { gFarCut = ctr_cfg_int("farcut", 65); if (gFarCut < 0 || gFarCut > 100) gFarCut = 65; }   // (M82: was 75)
	if (gChunkCull && c.hasBox && c.npal <= 1) {
		++gCullTested;
		float farDepth = 0.f;
		// (M70: the game's fog range whether or not fog is allowed to draw: it is off in Forest of Hope, so M69 cut nothing)
		if (gFarCut > 0 && S.proj[14] == -1.f && S.proj[15] == 0.f) {
			float fs = 0.f, fe = 0.f;
			if (gFogReq) { fs = gFogStart; fe = gFogEnd; }
			else if (gGameFogFresh) { fs = gCtrGameFogStart; fe = gCtrGameFogEnd; }   // M71: the game's own range
			if (fe > fs && fs >= 0.f && fe < 1.0e6f) farDepth = fs + (fe - fs) * (float)gFarCut * 0.01f;
			// M72: never this close: the game's 2D screens (HUD, menus) are drawn as a plane ~900 units in front of a
			// perspective camera of their own, and must never be cut
			if (farDepth < 2000.f) farDepth = 0.f;
		}
		if (chunk_offscreen(c, P.m[0], S.proj, farDepth)) {
			++gCullChunks; gCullTris += (unsigned)(c.g.ni / 3);
			gGP.state += prof_now() - t0;
			return true;
		}
	}
	gGP.state += prof_now() - t0;
	ctr_gpu_draw(S, P, c.g);
	++gGP.chunks;
	return true;
}

// ---------------------------------------------------------------------------
// display-list recording
// ---------------------------------------------------------------------------
enum { GOP_BP = 0, GOP_XF = 1, GOP_XFIDX = 2, GOP_DRAW = 3 };

struct GOp {
	uint8_t kind, n;
	uint16_t chunk;
	uint32_t a;
	uint32_t* w;
};

struct GExt { uintptr_t lo, hi; };

struct GDl {
	const void* list; uint32_t nbytes, ctx, sig, gen;
	unsigned frame;
	uint8_t state;      // 0 empty / invalid, 1 recorded, 2 dynamic (never cached)
	uint8_t rebuilds, pure;
	uint8_t fullStream; // state 2 only because the static arena was full (retried after the next cache clear)
	GOp* ops; int nops, capOps;
	GChunk* ch; int nch, capCh;
	GExt ext[8]; int next;
};

enum { DLTAB = 4096, DLMAX = 2800 };
GDl** gDlTab = 0;
int gDlCount = 0;
uintptr_t gExtLo = ~(uintptr_t)0, gExtHi = 0;      // span of all vertex arrays read by recorded lists
uintptr_t gLstLo = ~(uintptr_t)0, gLstHi = 0;      // span of all recorded lists

// render thread (ctr_rt.inc): the worker may still have to replay this tape, so its memory is freed once the worker is
// done with the frame being recorded
static void rt_emit_replay(const GDl& d);
static void rt_emit_draw(const GChunk& c);

static void dl_free_contents(GDl& d)
{
	if (gRt) {
		for (int i = 0; i < d.nops; ++i) if (d.ops[i].w) rt_grave(d.ops[i].w);
		rt_grave(d.ops); rt_grave(d.ch);
	} else {
		for (int i = 0; i < d.nops; ++i) if (d.ops[i].w) free(d.ops[i].w);
		free(d.ops); free(d.ch);
	}
	d.ops = 0; d.ch = 0; d.nops = d.capOps = d.nch = d.capCh = 0; d.next = 0;
	d.state = 0;
}

static GOp* dl_push_op(GDl& d)
{
	if (d.nops == d.capOps) {
		const int cap = d.capOps ? d.capOps * 2 : 16;
		GOp* p = (GOp*)realloc(d.ops, sizeof(GOp) * (size_t)cap);
		if (!p) return 0;
		d.ops = p; d.capOps = cap;
	}
	GOp* o = &d.ops[d.nops++];
	memset(o, 0, sizeof(*o));
	return o;
}

static GChunk* dl_push_chunk(GDl& d, int& index)
{
	if (d.nch == d.capCh) {
		const int cap = d.capCh ? d.capCh * 2 : 8;
		GChunk* p = (GChunk*)realloc(d.ch, sizeof(GChunk) * (size_t)cap);
		if (!p) return 0;
		d.ch = p; d.capCh = cap;
	}
	index = d.nch;
	return &d.ch[d.nch++];
}

// closes the open chunk (if any) into the tape
static bool dl_flush(GDl& d, bool useStatic)
{
	if (gCB.ni < 3) { cb_reset(); return true; }
	int ci;
	GChunk* c = dl_push_chunk(d, ci);
	GOp* o = c ? dl_push_op(d) : 0;
	if (!c || !o) return false;
	if (!cb_emit(*c, useStatic)) { --d.nch; --d.nops; return false; }
	o->kind = GOP_DRAW; o->chunk = (uint16_t)ci;
	gGP.cacheVerts += (unsigned)c->g.nv; gGP.cacheTris += (unsigned)(c->g.ni / 3);
	cb_reset();
	return true;
}

static void dl_note_ext(GDl& d, const VArr& a, unsigned lo, unsigned hi, int attr)
{
	if (d.next >= 8 || !a.base) return;
	GExt& e = d.ext[d.next++];
	e.lo = (uintptr_t)a.base + (uintptr_t)lo * a.stride;
	e.hi = (uintptr_t)a.base + (uintptr_t)(hi + 1) * a.stride;
	(void)attr;
	if (e.lo < gExtLo) gExtLo = e.lo;
	if (e.hi > gExtHi) gExtHi = e.hi;
}

// one primitive command -> chunk. 0 = ok, 1 = give up on this list, 2 = chunk full: flush and call again
static int dl_add_prim(GDl& d, uint8_t opcode, uint8_t fmt, unsigned count, const uint8_t*& cur, const uint8_t* end, bool useStatic)
{
	VPlan pl;
	if (!build_plan(fmt, pl)) { note_once("display list: unsupported vertex layout"); return 1; }
	const size_t bytes = (size_t)count * pl.stride;
	if ((size_t)(end - cur) < bytes) { note_once("display list: vertex data ran out"); return 1; }
	const uint8_t* base = cur;
	const bool visible = (opcode >= GX_QUADS && opcode <= GX_TRIANGLEFAN);
	if (!visible || count < 3) { cur += bytes; gVerts += count; return 0; }

	// matrices used by this command
	uint64_t used = 0; bool usesCur = pl.mtxOff < 0;
	if (pl.mtxOff >= 0)
		for (unsigned i = 0; i < count; ++i) used |= 1ull << norm_mtx(base[(size_t)i * pl.stride + pl.mtxOff]);
	int need = usesCur ? 1 : 0;
	for (int m = 0; m < 64; ++m) if (used & (1ull << m)) ++need;
	int fresh = 0;
	if (usesCur) { bool have = false; for (int i = 0; i < gCB.npal; ++i) if (gCB.pal[i] == CUR_MTX) have = true; if (!have) ++fresh; }
	for (int m = 0; m < 64; ++m) if (used & (1ull << m)) {
		bool have = false; for (int i = 0; i < gCB.npal; ++i) if (gCB.pal[i] == m) have = true;
		if (!have) ++fresh;
	}
	if ((gCB.npal + fresh > GPU_PAL_MAX || gCB.nv + (int)count > MAX_CHUNK_VERTS) && gCB.ni > 0) return 2;
	(void)need;

	if (!cb_grow_v(gCB.nv + (int)count)) return 1;
	cur += bytes;
	gVerts += count;

	// de-duplicate identical vertex records inside this command
	unsigned hsz = 64;
	while (hsz < count * 2) hsz <<= 1;
	static uint32_t* ht = 0; static unsigned htCap = 0;
	static uint16_t* vid = 0; static unsigned vidCap = 0;
	if (htCap < hsz) { uint32_t* p = (uint32_t*)realloc(ht, hsz * sizeof(uint32_t)); if (!p) return 1; ht = p; htCap = hsz; }
	if (vidCap < count) { uint16_t* p = (uint16_t*)realloc(vid, count * sizeof(uint16_t)); if (!p) return 1; vid = p; vidCap = count; }
	memset(ht, 0, hsz * sizeof(uint32_t));
	static const uint8_t** firstOf = 0; static unsigned foCap = 0;   // first record seen for a chunk vertex (this command only)
	if (foCap < count) { const uint8_t** p = (const uint8_t**)realloc(firstOf, count * sizeof(void*)); if (!p) return 1; firstOf = p; foCap = count; }
	const int baseV = gCB.nv;
	unsigned localN = 0;
	unsigned ilo[GX_VA_MAX_ATTR], ihi[GX_VA_MAX_ATTR];
	for (int a = 0; a < GX_VA_MAX_ATTR; ++a) { ilo[a] = 0xFFFFFFFFu; ihi[a] = 0; }

	for (unsigned i = 0; i < count; ++i) {
		const uint8_t* p = base + (size_t)i * pl.stride;
		uint32_t h = 2166136261u;
		for (unsigned b = 0; b < pl.stride; ++b) h = (h ^ p[b]) * 16777619u;
		unsigned s = h & (hsz - 1);
		int found = -1;
		while (ht[s]) {
			const unsigned cand = ht[s] - 1;
			if (memcmp(firstOf[cand], p, pl.stride) == 0) { found = (int)cand; break; }
			s = (s + 1) & (hsz - 1);
		}
		if (found < 0) {
			found = (int)localN;
			ht[s] = localN + 1;
			firstOf[localN] = p;
			RawVtx rv;
			plan_decode_full(pl, p, rv);
			const unsigned mtx = pl.mtxOff >= 0 ? norm_mtx(rv.mtx) : (unsigned)CUR_MTX;
			int slot = cb_slot(mtx);
			if (slot < 0) { slot = GPU_PAL_MAX - 1; ++gCB.palOverflow; }
			cb_fill_vertex(gCB.v[baseV + localN], rv, mtx, slot);
			++localN;
			for (int k = 0; k < pl.n; ++k) {
				const VStep& t = pl.st[k];
				if (t.desc == GX_DIRECT || t.attr <= GX_VA_TEX7MTXIDX) continue;
				const unsigned idx = t.desc == GX_INDEX8 ? p[t.off] : (((unsigned)p[t.off] << 8) | p[t.off + 1]);
				if (idx < ilo[t.attr]) ilo[t.attr] = idx;
				if (idx > ihi[t.attr]) ihi[t.attr] = idx;
			}
		}
		vid[i] = (uint16_t)(baseV + found);
	}
	gCB.nv += (int)localN;
	for (int a = GX_VA_POS; a <= GX_VA_TEX7; ++a)
		if (ilo[a] != 0xFFFFFFFFu) dl_note_ext(d, gVtxArr[a], ilo[a], ihi[a], a);
	if (!cb_tris(opcode, vid, (int)count)) return 1;
	(void)useStatic;
	return 0;
}

// M54: the hash is a pure function of the vertex layout (descriptors, formats, arrays), which changes only through
// the four setters in ctr_gfx.cpp; they bump gVtxSerial, so the ~2 k instructions per display-list call are paid once
// per layout change instead.
static uint32_t gpu_ctx_hash_slow();
static uint32_t gpu_ctx_hash()
{
	static uint32_t sSerial = 0, sHash = 0;
	if (sSerial != gVtxSerial) { sHash = gpu_ctx_hash_slow(); sSerial = gVtxSerial; }
	return sHash;
}
static uint32_t gpu_ctx_hash_slow()
{
	uint32_t h = 2166136261u;
	auto mix = [&](uint32_t v) { h = (h ^ v) * 16777619u; };
	for (int a = 0; a <= GX_VA_TEX7; ++a) {
		mix((uint32_t)gVtxDesc[a]);
		if (gVtxDesc[a] == GX_INDEX8 || gVtxDesc[a] == GX_INDEX16) { mix((uint32_t)(uintptr_t)gVtxArr[a].base); mix(gVtxArr[a].stride); }
	}
	for (int f = 0; f < 8; ++f)
		for (int a = GX_VA_POS; a <= GX_VA_TEX7; ++a) {
			if (gVtxDesc[a] == GX_NONE) continue;
			const VFmt& v = gVtxFmt[f][a];
			mix((uint32_t)(v.cnt | (v.type << 4) | (v.frac << 8)));
		}
	return h;
}

// Parses a display list into the tape. false = the list could not be recorded (arena full, bad data).
static bool dl_record(GDl& d, const void* list, unsigned nbytes, bool useStatic, bool* arenaFull)
{
	const uint8_t* cur = (const uint8_t*)list;
	const uint8_t* end = cur + nbytes;
	cb_reset();
	gCB.palOverflow = 0;
	d.pure = 1;
	*arenaFull = false;
	auto flush = [&]() -> bool {
		if (!dl_flush(d, useStatic)) { *arenaFull = true; return false; }
		return true;
	};
	while (cur < end) {
		const uint8_t cmd = *cur++;
		if (cmd == 0 || cmd == GX_CMD_NOP) continue;
		if (cmd == GX_CMD_LOAD_BP_REG) {
			uint32_t h; if (!be32(cur, end, h)) break;
			if (!flush()) return false;
			GOp* o = dl_push_op(d); if (!o) return false;
			o->kind = GOP_BP; o->a = h; d.pure = 0;
			continue;
		}
		if (cmd == GX_CMD_LOAD_XF_REG) {
			PcGxXfLoad xf;
			if (!pc_gx_decode_xf_load(cur, end, xf)) break;
			if (!flush()) return false;
			GOp* o = dl_push_op(d); if (!o) return false;
			o->kind = GOP_XF; o->a = xf.addrBase; o->n = (uint8_t)(xf.numWords > 255 ? 255 : xf.numWords);
			o->w = (uint32_t*)malloc(sizeof(uint32_t) * (xf.numWords ? xf.numWords : 1));
			if (!o->w) return false;
			memcpy(o->w, xf.words, sizeof(uint32_t) * xf.numWords);
			d.pure = 0;
			continue;
		}
		if (cmd == GX_CMD_CALL_DL) { uint32_t a, s; if (!be32(cur, end, a) || !be32(cur, end, s)) break; note_once("nested display list skipped"); continue; }
		if (cmd == GX_CMD_INVL_VC) continue;
		if (cmd == GX_CMD_LOAD_CP_REG) { if (end - cur < 5) break; cur += 5; continue; }
		if (cmd >= 0x20 && cmd <= 0x3F) {
			uint32_t h; if (!be32(cur, end, h)) break;
			if (!flush()) return false;
			GOp* o = dl_push_op(d); if (!o) return false;
			o->kind = GOP_XFIDX; o->a = h; o->n = (uint8_t)(cmd & 0xF8);
			d.pure = 0;
			continue;
		}
		const uint8_t opcode = cmd & GX_OPCODE_MASK, fmt = cmd & GX_VAT_MASK;
		if (opcode < GX_CMD_DRAW_QUADS || opcode > GX_CMD_DRAW_POINTS) { note_once("display list: unknown command", cmd); break; }
		if (end - cur < 2) break;
		const unsigned count = ((unsigned)cur[0] << 8) | cur[1];
		cur += 2;
		const uint8_t* save = cur;
		int r = dl_add_prim(d, opcode, fmt, count, cur, end, useStatic);
		if (r == 2) {
			if (!flush()) return false;
			cur = save;
			r = dl_add_prim(d, opcode, fmt, count, cur, end, useStatic);
		}
		if (r != 0) break;
	}
	return flush();
}

// plays the tape back with the live state
static void dl_replay(const GDl& d)
{
	bool drawn = false;   // a chunk of this list has been drawn: in a pure list the next ones share its state
	for (int i = 0; i < d.nops; ++i) {
		const GOp& o = d.ops[i];
		switch (o.kind) {
		case GOP_BP: handle_bp_reg(o.a); break;
		case GOP_XF: handle_xf_regs(o.a, o.n, o.w); break;
		case GOP_XFIDX: handle_indexed_xf(o.n, o.a); break;
		case GOP_DRAW: if (gpu_draw_chunk(d.ch[o.chunk], d.pure && drawn)) drawn = true; break;
		}
	}
}

static GDl* dl_slot(const void* list, uint32_t nbytes, uint32_t ctx)
{
	if (!gDlTab) {
		gDlTab = (GDl**)calloc(DLTAB, sizeof(GDl*));
		if (!gDlTab) return 0;
	}
	unsigned s = (((uint32_t)(uintptr_t)list >> 4) * 2654435761u ^ nbytes * 40503u ^ ctx) & (DLTAB - 1);
	for (int probe = 0; probe < DLTAB; ++probe, s = (s + 1) & (DLTAB - 1)) {
		GDl*& e = gDlTab[s];
		if (!e) {
			if (gDlCount >= DLMAX) return 0;
			e = (GDl*)calloc(1, sizeof(GDl));
			if (!e) return 0;
			e->list = list; e->nbytes = nbytes; e->ctx = ctx;
			++gDlCount;
			return e;
		}
		if (e->list == list && e->nbytes == nbytes && e->ctx == ctx) return e;
	}
	return 0;
}

static void dl_cache_clear()
{
	if (!gDlTab) return;
	for (int i = 0; i < DLTAB; ++i) if (gDlTab[i]) { dl_free_contents(*gDlTab[i]); free(gDlTab[i]); gDlTab[i] = 0; }
	gDlCount = 0;
	gExtLo = ~(uintptr_t)0; gExtHi = 0; gLstLo = ~(uintptr_t)0; gLstHi = 0;
	ctr_gpu_static_reset();
	++gGP.dlReset;
}

// one-shot: record into the stream arena, play, forget
static void dl_run_stream(const void* list, unsigned nbytes)
{
	GDl tmp; memset(&tmp, 0, sizeof(tmp));
	bool full = false;
	const uint64_t t0 = prof_now();
	const bool ok = dl_record(tmp, list, nbytes, false, &full);
	gGP.record += prof_now() - t0;
	if (!ok && full) note_once("gpu: stream arena full, display list skipped");
	if (ok) { if (gRt) rt_emit_replay(tmp); else dl_replay(tmp); }
	dl_free_contents(tmp);
	++gGP.dlStream;
}

// bytes one recorded list holds in the static arena
static size_t dl_static_bytes(const GDl& d)
{
	size_t n = 0;
	for (int i = 0; i < d.nch; ++i) {
		const GChunk& c = d.ch[i];
		if (c.g.ni < 3) continue;
		n += (((size_t)c.g.nv * sizeof(GpuVtx) + 15) & ~(size_t)15) + (size_t)c.g.ni * sizeof(uint16_t) + 32;
	}
	return n;
}

// The static arena is full. It is a bump allocator, so the room of lists that were dropped (their game memory was
// rewritten, e.g. the title screen once the game moved on) or that nothing draws any more only comes back when the
// whole cache is cleared. Clear it when less than 3/4 of the arena belongs to lists drawn in the last second: a new
// scene then gets cached again. A scene that really is bigger than the arena (the title screen's bush) keeps what is
// cached and streams the rest; clearing in that case made every list rebuild every frame (4 fps). Without this, a
// level entered after the title screen could end up with every list streamed, the stream arena overflowing and the
// level flashing (dark blue screen, missing models).
static bool dl_try_reclaim(unsigned minFrames)
{
	static uint32_t sLastCheck = 0;
	if (!gDlTab || gFrameSerial - sLastCheck <= minFrames) return false;
	sLastCheck = gFrameSerial;
	size_t live = 0;
	for (int i = 0; i < DLTAB; ++i) {
		const GDl* e = gDlTab[i];
		if (e && e->state == 1 && gFrameSerial - e->frame <= 30) live += dl_static_bytes(*e);
	}
	if (live >= ctr_gpu_static_size() / 4 * 3) return false;
	note_once("gpu: static geometry arena full, cache dropped");
	printf("[gpu] geometry cache cleared (%u KB of it still in use)\n", (unsigned)(live >> 10));
	dl_cache_clear();
	return true;
}

static void gpu_call_display_list(const void* list, unsigned nbytes)
{
	if (!list || !nbytes || !ptr_ok(list)) return;
	++gDLs; ++gGP.dlCalls;
	const uint32_t ctx = gpu_ctx_hash();
	const uint32_t gen = ctr_gpu_static_generation();
	GDl* d = dl_slot(list, nbytes, ctx);
	// M54: a list already checked this frame is taken as unchanged for the rest of it (one model's lists are called
	// once per object: 100 Pikmin = 100 calls of the same lists). A write the game flushes still drops it at once
	// (gpu_invalidate_range).
	if (d && d->state == 1 && d->gen == gen && d->frame == gFrameSerial) {
		++gGP.dlHit;
		const uint64_t t0 = prof_now();
		if (gRt) rt_emit_replay(*d); else dl_replay(*d);
		gGP.replay += prof_now() - t0;
		return;
	}
	const uint32_t sig = sig_of(list, nbytes);
	if (!d) {
		if (gDlCount >= DLMAX) dl_cache_clear();
		dl_run_stream(list, nbytes);
		return;
	}
	if (d->state == 2) {
		++gGP.dlDynamic;
		// streamed only for lack of room: now and then check whether the room is held by lists nothing draws any more
		if (d->fullStream && dl_try_reclaim(120)) { dl_run_stream(list, nbytes); return; }
		dl_run_stream(list, nbytes);
		return;
	}
	if (d->state == 1 && d->gen == gen && d->sig == sig) {
		++gGP.dlHit;
		d->frame = gFrameSerial;
		const uint64_t t0 = prof_now();
		if (gRt) rt_emit_replay(*d); else dl_replay(*d);
		gGP.replay += prof_now() - t0;
		return;
	}
	if (d->state == 1 && d->gen == gen && d->sig != sig) {
		++gGP.dlRebuild;
		if (++d->rebuilds >= 3) { dl_free_contents(*d); d->state = 2; ++gGP.dlDynamic; dl_run_stream(list, nbytes); return; }
	}
	dl_free_contents(*d);
	bool full = false;
	const uint64_t t0 = prof_now();
	const bool ok = dl_record(*d, list, nbytes, true, &full);
	gGP.record += prof_now() - t0;
	if (ok) {
		d->state = 1; d->gen = ctr_gpu_static_generation(); d->sig = sig; d->frame = gFrameSerial;
		++gGP.dlBuilt;
		if (d->pure) ++gGP.dlPure; else ++gGP.dlImpure;
		const uint64_t t1 = prof_now();
		if (gRt) rt_emit_replay(*d); else dl_replay(*d);
		gGP.replay += prof_now() - t1;
		return;
	}
	dl_free_contents(*d);
	if (full) {
		if (ctr_gpu_static_pending()) {
			// the arena was just cleared and only becomes usable when the next frame starts: try again then
		} else if (!dl_try_reclaim(60)) {
			note_once("gpu: static geometry arena full, extra lists streamed");
			d->state = 2;                       // until the next cache clear frees the slot
			d->fullStream = 1;
		}
	}
	dl_run_stream(list, nbytes);
}

// the game wrote into this memory (DCStoreRange / DCFlushRange): drop recorded lists that depend on it
static void gpu_invalidate_range(const void* p, size_t n)
{
	if (!gDlTab || !gDlCount || !n) return;
	const uintptr_t lo = (uintptr_t)p, hi = lo + n;
	// quick exit: the range touches neither a vertex array a recorded list reads nor any list itself
	if (!(lo < gExtHi && hi > gExtLo) && !(lo < gLstHi && hi > gLstLo)) return;
	for (int i = 0; i < DLTAB; ++i) {
		GDl* d = gDlTab[i];
		if (!d || d->state != 1) continue;
		bool hit = lo < (uintptr_t)d->list + d->nbytes && hi > (uintptr_t)d->list;
		for (int k = 0; !hit && k < d->next; ++k) hit = lo < d->ext[k].hi && hi > d->ext[k].lo;
		if (hit) { dl_free_contents(*d); d->state = 0; }
	}
}

// ---------------------------------------------------------------------------
// immediate mode
// ---------------------------------------------------------------------------
RawVtx* gImmRaw = 0;
int gImmCap = 0;

static bool imm_reserve(int n)
{
	if (n <= gImmCap) return true;
	int cap = gImmCap ? gImmCap * 2 : 512;
	while (cap < n) cap *= 2;
	if (cap > 65536) cap = 65536;
	if (cap < n) return false;
	RawVtx* p = (RawVtx*)realloc(gImmRaw, sizeof(RawVtx) * (size_t)cap);
	if (!p) return false;
	gImmRaw = p; gImmCap = cap;
	return true;
}

static void gpu_draw_imm(int type, const RawVtx* rv, int n)
{
	if (n < 3) return;
	++gGP.imm; gGP.immVerts += (unsigned)n;
	if (!cb_grow_v(n)) return;
	cb_reset();
	static uint16_t* vid = 0; static int vidCap = 0;
	if (vidCap < n) { uint16_t* p = (uint16_t*)realloc(vid, sizeof(uint16_t) * (size_t)n); if (!p) return; vid = p; vidCap = n; }
	for (int i = 0; i < n; ++i) {
		const unsigned mtx = norm_mtx(rv[i].mtx);
		int slot = cb_slot(mtx);
		if (slot < 0) slot = GPU_PAL_MAX - 1;
		cb_fill_vertex(gCB.v[i], rv[i], mtx, slot);
		vid[i] = (uint16_t)i;
	}
	gCB.nv = n;
	if (!cb_tris(type, vid, n)) return;
	GChunk c;
	if (!cb_emit(c, false)) { note_once("gpu: stream arena full, immediate draw skipped"); return; }
	if (gRt) rt_emit_draw(c); else gpu_draw_chunk(c);
}

static void gpu_report()
{
	const GpuProf& g = gGP;
	printf("[gpu] dl calls %u hit %u built %u (pure %u impure %u) stream %u dynamic %u rebuilt %u reset %u | chunks %u imm %u (%u v) | cache +%uk v +%uk tri | unsup %u notex %u | ms: record %.1f replay %.1f state %.1f (materials %.1f)\n",
	       g.dlCalls, g.dlHit, g.dlBuilt, g.dlPure, g.dlImpure, g.dlStream, g.dlDynamic, g.dlRebuild, g.dlReset, g.chunks, g.imm, g.immVerts,
	       g.cacheVerts / 1000, g.cacheTris / 1000, g.unsup, g.noTex, PROF_MS(g.record), PROF_MS(g.replay), PROF_MS(g.state), PROF_MS(g.tev));
	unsigned d = 0, v = 0, t = 0;
	ctr_gpu_stats(&d, &v, &t);
	printf("[gpu] submitted: draws %u verts %u tris %u | material programs reused %u, new %u (of them from patterns %u, patterns made %u, not patternable %u) | off-screen skipped %u of %u tested (%u tris; %u of them past the view distance)\n",
	       d, v, t, gTevMemoHit, gTevMemoMiss, gTevGHit, gTevGMade, gTevGNo, gCullChunks, gCullTested, gCullTris, gCullFar);
	gTevGHit = gTevGMade = gTevGNo = 0;
	gCullChunks = gCullTris = gCullTested = gCullFar = 0;
	gTevMemoHit = gTevMemoMiss = 0;
	ctr_gpu_report();
	memset(&gGP, 0, sizeof(gGP));
}
