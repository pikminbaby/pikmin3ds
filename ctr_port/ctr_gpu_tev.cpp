// GX TEV -> PICA200 texture combiner.
//
// A GX stage computes   out = clamp(scale * (d (+|-) lerp(a, b, c) + bias))   with a,b,c,d picked from
// a handful of colour sources. A PICA stage applies one fixed function to up to three sources.
// The common GX set-ups (modulate, replace, blend, decal, add, multiply-add, pass-through) map to
// one PICA stage; "d + lerp" needs two. Anything that cannot be expressed is approximated and
// counted in GpuTev::unsupported / GpuTev::note so the log can tell us what the game really uses.
#include "ctr_gpu.h"
#include <string.h>

namespace {

// numeric values of the libctru GPU_* enums (checked with static_asserts in ctr_gpu.cpp)
enum { S_PRIMARY = 0x0, S_TEX0 = 0x3, S_BUF = 0xD, S_CONST = 0xE, S_PREV = 0xF };
enum { OPC_COLOR = 0, OPC_ALPHA = 2 };
enum { OPA_ALPHA = 0 };
enum { F_REPLACE = 0, F_MODULATE = 1, F_ADD = 2, F_ADD_SIGNED = 3, F_INTERPOLATE = 4, F_SUBTRACT = 5, F_MULT_ADD = 8 };

enum {
	N_TRUNC = 1, N_COMPARE = 2, N_SCALE = 4, N_BIAS = 8, N_OUTREG = 16, N_SWAP = 32, N_COL1 = 64,
	N_UNITS = 128, N_CONST = 256, N_COMPLEX = 512, N_REGREAD = 1024
};

struct Arg {
	int zero;          // contributes nothing (GX ZERO)
	int one;           // exactly 1 (GX ONE)
	int src;           // PICA source
	int op;            // PICA operand
	int needRgb;       // uses the stage constant's rgb
	uint8_t crgb[3];
	int needA;         // uses the stage constant's alpha
	uint8_t ca;
};

struct Expr {
	int func;
	int n;
	Arg a[3];
};

struct Mapper {
	const RasterCtx* C;
	const int* sMap;
	const int* sCoord;
	GpuTev* out;
	int unit[MAXSAMP];
	bool regWritten[4];
	uint32_t note;
	int bad;
	bool noSplit;      // second try: do not spend extra stages on exact splits (they did not fit)
	// M82: GX TEV registers written by a stage of the material, held by the PICA (see map_tev_once)
	bool prevInBuf;    // the GX previous colour is in the combiner buffer (CPREV reads it there)
	int regInPrev;     // this GX register's colour is the PICA previous result (0 = none)
	int regInBuf;      // this GX register's colour is in the combiner buffer (0 = none)
	int biasPend[2];   // colour / alpha: a +-0.5 still to add after the expression (1 = +0.5, 2 = -0.5)
	bool prevToBuf;    // this GX stage's CPREV is read from the buffer (the previous result kept there: splits free)
	int ns;            // PICA stages so far (decompose: whether the buffer can keep the previous result)
	bool bufSave;      // decompose asked for the previous result to be kept in the buffer (read as S_BUF)
	bool half[2];      // colour / alpha is to be halved (x0.5): decompose may fold it in exactly (halfDone)
	bool halfDone[2];
};
static bool buf_free(const Mapper& M) { return !M.prevInBuf && !M.regInBuf && M.ns >= 1 && M.ns - 1 <= 3; }

static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

static Arg A_zero() { Arg a; memset(&a, 0, sizeof(a)); a.zero = 1; a.src = S_CONST; a.op = OPC_COLOR; a.needRgb = 1; a.needA = 1; return a; }

static int gTevOne = 1;   // M71, gfx.txt tevone=0 = old
static Arg A_const_rgb(int r, int g, int b, int one)
{
	Arg a; memset(&a, 0, sizeof(a));
	a.src = S_CONST; a.op = OPC_COLOR; a.needRgb = 1;
	a.crgb[0] = clamp8(r); a.crgb[1] = clamp8(g); a.crgb[2] = clamp8(b);
	a.one = one;
	if (gTevOne && !a.crgb[0] && !a.crgb[1] && !a.crgb[2]) a.zero = 1;   // M71: a black constant contributes nothing
	return a;
}

static Arg A_const_alpha_as_rgb(int al)
{
	Arg a; memset(&a, 0, sizeof(a));
	a.src = S_CONST; a.op = OPC_ALPHA; a.needA = 1; a.ca = clamp8(al);
	return a;
}

static Arg A_src(int src, int op)
{
	Arg a; memset(&a, 0, sizeof(a));
	a.src = src; a.op = op;
	return a;
}

// M69 (see map_tev_once): register values as GX's a / b / c inputs see them
static bool gWrapRegs = false;
static int gTevWrap = 1, gTevAlphaPlace = 1, gTevHalf = 1, gTevM82 = 1;
static inline int regv(int v) { return gWrapRegs ? (v & 255) : v; }

// colour-channel argument (GX_CC_*)
static Arg colour_arg(Mapper& M, const TevStageC& st, int si, int id)
{
	const RasterCtx& C = *M.C;
	const int samp = st.samp;
	const bool haveTex = samp >= 0 && C.samp[samp].tex != 0;
	switch (id) {
	case 0: // CPREV
		if (si == 0) return A_const_rgb(regv(C.tevReg[0][0]), regv(C.tevReg[0][1]), regv(C.tevReg[0][2]), 0);
		if (M.prevInBuf || M.prevToBuf) return A_src(S_BUF, OPC_COLOR);
		return A_src(S_PREV, OPC_COLOR);
	case 1: // APREV
		if (si == 0) return A_const_alpha_as_rgb(regv(C.tevReg[0][3]));
		return A_src(S_PREV, OPC_ALPHA);
	case 2: case 4: case 6: { // C0 C1 C2
		const int r = (id >> 1);
		if (r == M.regInPrev) return A_src(S_PREV, OPC_COLOR);
		if (r == M.regInBuf) return A_src(S_BUF, OPC_COLOR);
		if (M.regWritten[r]) M.note |= N_REGREAD;
		return A_const_rgb(regv(C.tevReg[r][0]), regv(C.tevReg[r][1]), regv(C.tevReg[r][2]), 0);
	}
	case 3: case 5: case 7: { // A0 A1 A2
		const int r = (id >> 1);
		if (M.regWritten[r]) M.note |= N_REGREAD;
		return A_const_alpha_as_rgb(regv(C.tevReg[r][3]));
	}
	case 8: // TEXC
		if (!haveTex) return A_const_rgb(255, 255, 255, 1);
		return A_src(S_TEX0 + M.unit[samp], OPC_COLOR);
	case 9: // TEXA
		if (!haveTex) return A_const_rgb(255, 255, 255, 1);
		return A_src(S_TEX0 + M.unit[samp], OPC_ALPHA);
	case 10: // RASC
		if (st.ras < 0) return A_zero();
		if (st.ras == 1) {
			if (C.col1Kind == 1) return A_const_rgb(C.col1[0], C.col1[1], C.col1[2], C.col1[0] >= 255 && C.col1[1] >= 255 && C.col1[2] >= 255);
			if (C.col1Kind == 2) return A_zero();
			M.note |= N_COL1;
		}
		return A_src(S_PRIMARY, OPC_COLOR);
	case 11: // RASA
		if (st.ras < 0) return A_zero();
		if (st.ras == 1) {
			if (C.a1Kind == 1) return A_const_alpha_as_rgb(C.col1[3]);
			if (C.a1Kind == 2) return A_zero();
			M.note |= N_COL1;
		}
		return A_src(S_PRIMARY, OPC_ALPHA);
	case 12: return A_const_rgb(255, 255, 255, 1);
	case 13: return A_const_rgb(128, 128, 128, 0);
	case 14: return A_const_rgb(st.kc[0], st.kc[1], st.kc[2], 0);
	default: return A_zero();
	}
}

// alpha-channel argument (GX_CA_*)
static Arg alpha_arg(Mapper& M, const TevStageC& st, int si, int id)
{
	const RasterCtx& C = *M.C;
	const int samp = st.samp;
	const bool haveTex = samp >= 0 && C.samp[samp].tex != 0;
	Arg a; memset(&a, 0, sizeof(a));
	a.op = OPA_ALPHA;
	switch (id) {
	case 0: // APREV
		if (si == 0) { a.src = S_CONST; a.needA = 1; a.ca = clamp8(regv(C.tevReg[0][3])); return a; }
		a.src = S_PREV; return a;
	case 1: case 2: case 3: { // A0 A1 A2
		if (M.regWritten[id]) M.note |= N_REGREAD;
		a.src = S_CONST; a.needA = 1; a.ca = clamp8(regv(C.tevReg[id][3])); return a;
	}
	case 4: // TEXA
		if (!haveTex) { a.src = S_CONST; a.needA = 1; a.ca = 255; a.one = 1; return a; }
		a.src = S_TEX0 + M.unit[samp]; return a;
	case 5: // RASA
		if (st.ras < 0) { a.src = S_CONST; a.needA = 1; a.ca = 0; a.zero = 1; return a; }
		if (st.ras == 1) {
			if (C.a1Kind == 1) { a.src = S_CONST; a.needA = 1; a.ca = clamp8(C.col1[3]); a.one = (C.col1[3] >= 255); return a; }
			if (C.a1Kind == 2) { a.src = S_CONST; a.needA = 1; a.ca = 0; a.zero = 1; return a; }
			M.note |= N_COL1;
		}
		a.src = S_PRIMARY; return a;
	case 6: a.src = S_CONST; a.needA = 1; a.ca = clamp8(st.ka); a.one = (st.ka >= 255); return a;
	default: a.src = S_CONST; a.needA = 1; a.ca = 0; a.zero = 1; return a;
	}
}

static Expr E1(int func, const Arg& s0)
{
	Expr e; memset(&e, 0, sizeof(e)); e.func = func; e.n = 1; e.a[0] = s0; e.a[1] = s0; e.a[2] = s0; return e;
}
static Expr E2(int func, const Arg& s0, const Arg& s1)
{
	Expr e = E1(func, s0); e.n = 2; e.a[1] = s1; e.a[2] = s1; return e;
}
static Expr E3(int func, const Arg& s0, const Arg& s1, const Arg& s2)
{
	Expr e = E2(func, s0, s1); e.n = 3; e.a[2] = s2; return e;
}

// Two arguments that each need the stage constant, with different values: a PICA stage has only one constant.
static bool gNoSplit = false;
static bool clash(const Arg& x, const Arg& y)
{
	if (gNoSplit) return false;
	if (x.zero || y.zero) return false;
	if (x.needRgb && y.needRgb && memcmp(x.crgb, y.crgb, 3) != 0) return true;
	if (x.needA && y.needA && x.ca != y.ca) return true;
	return false;
}
// Reads the previous stage's result. A later PICA stage of a split sees the partial result there instead, so arguments
// used after the first stage of a split must not be this.
static bool isPrev(const Arg& x) { return !x.zero && x.src == S_PREV; }
// 1 - x (the PICA "one minus" operand: colour 0->1, 2->3; alpha 0->1)
static Arg inv(const Arg& x) { Arg r = x; r.op = x.op + 1; r.one = 0; r.zero = 0; return r; }

// The shared algebra for colour and alpha. Fills ex[0..n-1], returns n (1 to 3).
// lerp(a, b, c) = a*(1-c) + b*c can always be built as two multiply-adds, one constant each; that is used when the
// one-stage form would need two different constants (e.g. the HUD's "colour between C0 and C1 by texture") and when
// the stage adds the previous result to a blend (which one PICA stage cannot express).
// M82: a +-0.5 the expression's own stages did not add: one more PICA stage adds it (ADD_SIGNED with a constant 1 or 0).
// Exact whenever the value before it is at most 1, which the clamped PICA stages guarantee except for a sum over 1
// with -0.5 (folded into the sum's stage where the form allows, see L_CB). gfx.txt tevregs=0 = old (ignored, noted).
static void pend_bias(Mapper& M, bool isAlpha, int bias)
{
	if (bias == 0) return;
	if (!gTevM82) { M.note |= N_BIAS; return; }
	M.biasPend[isAlpha ? 1 : 0] = bias;
}

static int decompose(Mapper& M, bool isAlpha, int cop, int bias, const Arg& a0, const Arg& b0, const Arg& c0, const Arg& d, Expr* ex)
{
	// M71: ONE times x is x. "d + ONE*x" (the bulborbs' and pellets' "+ shine" stage) became one PICA stage needing two
	// constants, ONE (white) and x; there is only one constant, so x read as white: everything drawn solid white.
	Arg a = a0, b = b0, c = c0;
	if (gTevOne && a.zero && !c.zero && !b.zero) {
		if (b.one && !c.one) { b = c; c = A_const_rgb(255, 255, 255, 1); if (isAlpha) { c.op = OPA_ALPHA; c.needRgb = 0; c.needA = 1; c.ca = 255; } }
	}
	const bool sub = (cop == 1);
	const Arg zero = A_zero();
	Arg zz = zero;
	if (isAlpha) zz.op = OPA_ALPHA;
	const Arg prev = A_src(S_PREV, isAlpha ? (int)OPA_ALPHA : (int)OPC_COLOR);

	enum { L_ZERO, L_A, L_B, L_CB, L_INTERP } lk;
	if (c.zero) lk = a.zero ? L_ZERO : L_A;
	else if (a.zero) lk = b.zero ? L_ZERO : (c.one ? L_B : L_CB);
	else if (c.one) lk = b.zero ? L_ZERO : L_B;
	else lk = L_INTERP;

	const bool dPrev = (d.src == S_PREV && !d.zero);
	if (lk == L_ZERO) {                        // the lerp part is exactly 0, so the stage is just d (+bias)
		ex[0] = E1(F_REPLACE, d.zero ? zz : d);
		pend_bias(M, isAlpha, bias);
		return 1;
	}
	if (d.zero) {
		if (sub) { if (bias == 1) M.note |= N_BIAS; ex[0] = E1(F_REPLACE, zz); return 1; } // -x clamps to 0 (-x - 0.5 too)
		switch (lk) {
		case L_A: ex[0] = E1(F_REPLACE, a); break;
		case L_B: ex[0] = E1(F_REPLACE, b); break;
		case L_CB: ex[0] = E2(F_MODULATE, b, c); break;
		default:
			if (clash(a, b) && !isPrev(b) && !isPrev(c)) {
				pend_bias(M, isAlpha, bias);
				ex[0] = E2(F_MODULATE, a, inv(c));
				ex[1] = E3(F_MULT_ADD, b, c, prev);
				return 2;
			}
			ex[0] = E3(F_INTERPOLATE, b, a, c); break;
		}
		pend_bias(M, isAlpha, bias);
		return 1;
	}
	const int si = isAlpha ? 1 : 0;
	if (!sub && M.half[si] && bias == 0 && gTevM82 && !gNoSplit && !d.zero && !isPrev(d)) {
		// M82: (d + x) * 0.5 is the blend half-way between x and d: exact, unlike halving a sum the PICA clamped at 1
		Arg h; memset(&h, 0, sizeof(h));
		h.src = S_CONST;
		if (isAlpha) { h.op = OPA_ALPHA; h.needA = 1; h.ca = 128; }
		else { h.op = OPC_COLOR; h.needRgb = 1; h.crgb[0] = h.crgb[1] = h.crgb[2] = 128; }
		if (lk == L_A || lk == L_B) { ex[0] = E3(F_INTERPOLATE, lk == L_A ? a : b, d, h); M.halfDone[si] = true; return 1; }
		if (lk == L_CB && !isPrev(b) && !isPrev(c)) { ex[0] = E2(F_MODULATE, b, c); ex[1] = E3(F_INTERPOLATE, prev, d, h); M.halfDone[si] = true; return 2; }
		if (lk == L_INTERP && !isPrev(a) && !isPrev(b) && !isPrev(c)) {
			if (!clash(a, b)) { ex[0] = E3(F_INTERPOLATE, b, a, c); ex[1] = E3(F_INTERPOLATE, prev, d, h); M.halfDone[si] = true; return 2; }
			ex[0] = E2(F_MODULATE, a, inv(c)); ex[1] = E3(F_MULT_ADD, b, c, prev); ex[2] = E3(F_INTERPOLATE, prev, d, h);
			M.halfDone[si] = true; return 3;
		}
	}
	if (!sub) {
		switch (lk) {
		case L_A:
		case L_B: {
			const Arg& x = lk == L_A ? a : b;
			if (clash(x, d)) {
				ex[0] = E1(F_REPLACE, x);
				ex[1] = E2(bias == 2 ? F_ADD_SIGNED : F_ADD, prev, d);
				pend_bias(M, isAlpha, bias == 1 ? 1 : 0);
				return 2;
			}
			ex[0] = E2(bias == 2 ? F_ADD_SIGNED : F_ADD, x, d); pend_bias(M, isAlpha, bias == 1 ? 1 : 0); return 1;
		}
		case L_CB:
			if (bias == 2 && gTevM82 && !gNoSplit && !isPrev(b) && !isPrev(c) && (!isPrev(d) || (!isAlpha && buf_free(M)))) {
				// M82: b*c + d - 0.5, exactly (d added by the second stage; a previous-result d waits in the buffer)
				Arg dd = d;
				if (isPrev(d)) { dd = A_src(S_BUF, OPC_COLOR); M.bufSave = true; }
				ex[0] = E2(F_MODULATE, b, c);
				ex[1] = E2(F_ADD_SIGNED, prev, dd);
				return 2;
			}
			pend_bias(M, isAlpha, bias);
			if (clash(b, d) || clash(c, d)) {
				ex[0] = E2(F_MODULATE, b, c);
				ex[1] = E2(F_ADD, prev, d);
				return 2;
			}
			ex[0] = E3(F_MULT_ADD, b, c, d); return 1;
		default:
			if (dPrev && bias == 0 && !gNoSplit && !isPrev(b) && !isPrev(c)) {
				// d + a*(1-c) + b*c, exactly; the partial sums never exceed the total, so clamping is unchanged
				ex[0] = E3(F_MULT_ADD, a, inv(c), d);
				ex[1] = E3(F_MULT_ADD, b, c, prev);
				return 2;
			}
			if (dPrev) { M.note |= N_COMPLEX; ex[0] = E3(F_INTERPOLATE, b, a, c); return 1; }
			if (clash(a, b) && !isPrev(b) && !isPrev(c) && !isPrev(d)) {
				ex[0] = E2(F_MODULATE, a, inv(c));
				ex[1] = E3(F_MULT_ADD, b, c, prev);
				ex[2] = E2(bias == 2 ? F_ADD_SIGNED : F_ADD, prev, d);
				pend_bias(M, isAlpha, bias == 1 ? 1 : 0);
				return 3;
			}
			ex[0] = E3(F_INTERPOLATE, b, a, c);
			ex[1] = E2(bias == 2 ? F_ADD_SIGNED : F_ADD, prev, d);
			pend_bias(M, isAlpha, bias == 1 ? 1 : 0);
			return 2;
		}
	}
	// d - lerp
	pend_bias(M, isAlpha, bias);
	switch (lk) {
	case L_A: ex[0] = E2(F_SUBTRACT, d, a); return 1;
	case L_B: ex[0] = E2(F_SUBTRACT, d, b); return 1;
	default:
		if (dPrev) { M.note |= N_COMPLEX; ex[0] = lk == L_CB ? E2(F_MODULATE, b, c) : E3(F_INTERPOLATE, b, a, c); return 1; }
		ex[0] = lk == L_CB ? E2(F_MODULATE, b, c) : E3(F_INTERPOLATE, b, a, c);
		ex[1] = E2(F_SUBTRACT, d, prev);
		return 2;
	}
}

static int scale_code(Mapper& M, int s)
{
	if (s == 1) return 1;
	if (s == 2) return 2;
	if (s == 3) M.note |= N_SCALE; // x0.5 has no PICA equivalent
	return 0;
}

// puts one side (colour or alpha) of an expression into a stage
static void put_side(Mapper& M, PicaStage& st, bool haveRgb[1], bool haveA[1], bool isAlpha, const Expr& e, int scale)
{
	int src[3], op[3];
	// M82: which grey colour constants should read the alpha byte: when the arguments need two different colour
	// constants and all but one value are grey (ONE, HALF, a grey register), the grey ones go to the alpha byte
	bool toAlpha[3] = { false, false, false };
	if (gTevM82 && !isAlpha) {
		uint32_t nonGrey = 0xFFFFFFFFu, greyV = 0xFFFFFFFFu, firstRgb = 0xFFFFFFFFu;
		bool twoNonGrey = false, twoGrey = false, distinct = false;
		for (int i = 0; i < 3; ++i) {
			const Arg& a = e.a[i < e.n ? i : e.n - 1];
			if (a.src != S_CONST || !a.needRgb || a.op == OPC_ALPHA || a.op == OPC_ALPHA + 1) continue;
			const uint32_t rgb = (uint32_t)a.crgb[0] | ((uint32_t)a.crgb[1] << 8) | ((uint32_t)a.crgb[2] << 16);
			if (firstRgb == 0xFFFFFFFFu) firstRgb = rgb; else if (rgb != firstRgb) distinct = true;
			const bool grey = a.crgb[0] == a.crgb[1] && a.crgb[1] == a.crgb[2];
			if (grey) { if (greyV != 0xFFFFFFFFu && greyV != a.crgb[0]) twoGrey = true; greyV = a.crgb[0]; }
			else { if (nonGrey != 0xFFFFFFFFu && nonGrey != rgb) twoNonGrey = true; nonGrey = rgb; }
		}
		bool alphaFree = !haveA[0] || (greyV != 0xFFFFFFFFu && (st.color >> 24) == greyV);
		for (int i = 0; i < 3; ++i) {   // (arguments of this side that read the alpha byte themselves)
			const Arg& a = e.a[i < e.n ? i : e.n - 1];
			if (a.src == S_CONST && a.needA && (a.op == OPC_ALPHA || a.op == OPC_ALPHA + 1) && a.ca != greyV) alphaFree = false;
		}
		if (distinct && !twoNonGrey && !twoGrey && nonGrey != 0xFFFFFFFFu && greyV != 0xFFFFFFFFu && alphaFree
		    && (!haveRgb[0] || (st.color & 0xFFFFFFu) == nonGrey))
			for (int i = 0; i < 3; ++i) {
				const Arg& a = e.a[i < e.n ? i : e.n - 1];
				if (a.src == S_CONST && a.needRgb && (a.op == OPC_COLOR || a.op == OPC_COLOR + 1) && a.crgb[0] == a.crgb[1] && a.crgb[1] == a.crgb[2])
					toAlpha[i] = true;
			}
	}
	for (int i = 0; i < 3; ++i) {
		const Arg& a = e.a[i < e.n ? i : e.n - 1];
		if (toAlpha[i]) {
			src[i] = a.src; op[i] = a.op == OPC_COLOR ? OPC_ALPHA : OPC_ALPHA + 1;
			st.color = (st.color & 0x00FFFFFFu) | ((uint32_t)a.crgb[0] << 24); haveA[0] = true;
			continue;
		}
		src[i] = a.src; op[i] = a.op;
		// M82: an argument needs the constant's colour bytes or its alpha byte according to the operand that reads it
		// (a colour operand of "zero" asked for both, so it took the alpha byte some other argument needed)
		bool needRgb = a.needRgb != 0, needA = a.needA != 0;
		if (gTevM82 && a.src == S_CONST) {
			const bool alphaOp = isAlpha ? a.op <= 1 : (a.op == OPC_ALPHA || a.op == OPC_ALPHA + 1);
			if (alphaOp) needRgb = false; else needA = false;
		}
		// constants of this stage
		if (needRgb) {
			const uint32_t rgb = (uint32_t)a.crgb[0] | ((uint32_t)a.crgb[1] << 8) | ((uint32_t)a.crgb[2] << 16);
			// M82: a grey constant (ONE, HALF, a grey register) that clashes with the stage's colour constant reads the
			// constant's alpha byte instead, as "alpha as colour" (an alpha needing that byte then gets its own stage)
			if (gTevM82 && !isAlpha && haveRgb[0] && (st.color & 0xFFFFFFu) != rgb && a.crgb[0] == a.crgb[1] && a.crgb[1] == a.crgb[2]
			    && (op[i] == OPC_COLOR || op[i] == OPC_COLOR + 1) && (!haveA[0] || (st.color >> 24) == a.crgb[0])) {
				st.color = (st.color & 0x00FFFFFFu) | ((uint32_t)a.crgb[0] << 24); haveA[0] = true;
				op[i] = op[i] == OPC_COLOR ? OPC_ALPHA : OPC_ALPHA + 1;
				continue;
			}
			if (haveRgb[0] && (st.color & 0xFFFFFFu) != rgb) M.note |= N_CONST;
			else { st.color = (st.color & 0xFF000000u) | rgb; haveRgb[0] = true; }
		}
		if (needA) {
			if (haveA[0] && (st.color >> 24) != a.ca) M.note |= N_CONST;
			else { st.color = (st.color & 0x00FFFFFFu) | ((uint32_t)a.ca << 24); haveA[0] = true; }
		}
	}
	const uint16_t s = (uint16_t)(src[0] | (src[1] << 4) | (src[2] << 8));
	const uint16_t o = (uint16_t)(op[0] | (op[1] << 4) | (op[2] << 8));
	if (isAlpha) { st.srcAlpha = s; st.opAlpha = o; st.funcAlpha = (uint8_t)e.func; st.scaleAlpha = (uint8_t)scale; }
	else { st.srcRgb = s; st.opRgb = o; st.funcRgb = (uint8_t)e.func; st.scaleRgb = (uint8_t)scale; }
}

static void identity_side(PicaStage& st, bool isAlpha)
{
	const uint16_t s = (uint16_t)(S_PREV | (S_PRIMARY << 4) | (S_PRIMARY << 8));
	if (isAlpha) { st.srcAlpha = s; st.opAlpha = 0; st.funcAlpha = F_REPLACE; st.scaleAlpha = 0; }
	else { st.srcRgb = s; st.opRgb = 0; st.funcRgb = F_REPLACE; st.scaleRgb = 0; }
}

} // namespace

static void map_tev_once(const RasterCtx& C, const int* samplerMap, const int* samplerCoord, GpuTev& out);

extern "C" int ctr_cfg_int(const char* key, int def);
void gpu_map_tev(const RasterCtx& C, const int* samplerMap, const int* samplerCoord, GpuTev& out)
{
	static bool cfg = false;
	if (!cfg) { cfg = true; gTevWrap = ctr_cfg_int("tevwrap", 1) == 1; gTevAlphaPlace = ctr_cfg_int("tevalpha", 1) == 1; gTevOne = ctr_cfg_int("tevone", 1) == 1; gTevHalf = ctr_cfg_int("tevhalf", 1) == 1; gTevM82 = ctr_cfg_int("tevregs", 1) == 1; }
	gNoSplit = false;
	map_tev_once(C, samplerMap, samplerCoord, out);
	if (out.note & N_TRUNC) {           // the exact form ran out of stages: fall back to the compact approximation
		GpuTev compact;
		gNoSplit = true;
		map_tev_once(C, samplerMap, samplerCoord, compact);
		gNoSplit = false;
		if (compact.unsupported <= out.unsupported || !(compact.note & N_TRUNC)) out = compact;
	}
}

static void map_tev_once(const RasterCtx& C, const int* samplerMap, const int* samplerCoord, GpuTev& out)
{
	Mapper M;
	memset(&M, 0, sizeof(M));
	M.C = &C; M.sMap = samplerMap; M.sCoord = samplerCoord; M.out = &out;
	memset(&out, 0, sizeof(out));
	for (int i = 0; i < GPU_NUNIT; ++i) { out.unitMap[i] = -1; out.unitCoord[i] = 0; }
	for (int i = 0; i < MAXSAMP; ++i) M.unit[i] = 0;

	// texture units, in order of first use
	int nunit = 0;
	for (int s = 0; s < C.nstg; ++s) {
		const int si = C.stg[s].samp;
		if (si < 0 || !C.samp[si].tex) continue;
		bool known = false;
		for (int u = 0; u < nunit; ++u) if (out.unitMap[u] == samplerMap[si] && out.unitCoord[u] == samplerCoord[si]) { M.unit[si] = u; known = true; break; }
		if (known) continue;
		if (nunit == GPU_NUNIT) { M.note |= N_UNITS; M.unit[si] = GPU_NUNIT - 1; continue; }
		out.unitMap[nunit] = samplerMap[si];
		out.unitCoord[nunit] = samplerCoord[si];
		M.unit[si] = nunit++;
	}

	// TEV registers (C0-C2 / A0-A2) that an earlier stage of this material wrote. The PICA has no such registers, so
	// a stage whose result goes to one is left out (it used to overwrite the previous result instead, which turned
	// the title screen's ground black), and later reads of that register see zero ("no extra effect") instead of the
	// stale value some other draw left there. One form keeps reading the set value: prev + prev*reg, the lightmap
	// boost of the level grounds, which has always looked right that way.
	bool wC[4] = { false, false, false, false }, wA[4] = { false, false, false, false };

	// M82: a stage whose colour goes to a GX register (C0-C2) whose value later stages read. The PICA has one extra
	// place for a value, the combiner buffer (a stage's output kept for the stages after it, stages 0-3 only):
	//  A: the register is read by the next stage only, which writes the previous colour: the register's value is made
	//     as the previous result, the previous colour kept in the buffer meanwhile (the map materials' texture layers)
	//  B: no stage reads the previous colour until it is written again: the register's value goes into the buffer and
	//     stays there for every later read (the level grounds' lightmap). gfx.txt tevregs=0 = old (left out, reads 0).
	//  C: the register is read only by the next stage, which itself writes a register, and nothing reads the previous
	//     colour meanwhile: the value is made as the previous result for that next stage (a chain of registers)
	int pendA = 0;          // the next stage is mode A's reader of this register
	int pendC = 0;          // the next stage is mode C's reader of this register
	out.bufMask = 0;

	int ns = 0;
	for (int s = 0; s < C.nstg; ++s) {
		TevStageC st = C.stg[s];
		int modeHere = 0;   // 1 = A, 2 = B (decided for this stage)
		if (pendA) { M.prevInBuf = true; M.regInPrev = pendA; }
		if (pendC) M.regInPrev = pendC;
		if (gTevM82 && !gNoSplit && st.cout >= 1 && st.cout <= 3 && st.aout == 0 && !M.regInBuf && !M.prevInBuf
		    && (!M.regInPrev || pendC) && st.cop < 2 && st.aop < 2) {
			const int r = st.cout;
			int q = -1;
			bool other = false;
			for (int t = s + 1; t < C.nstg; ++t) { if (C.stg[t].cout == 0) { q = t; break; } other = true; }
			bool readAfter = false, prevReadBefore = false;
			for (int t = s + 1; t < C.nstg; ++t)
				for (int k = 0; k < 4; ++k) {
					if (t > q && q >= 0 && C.stg[t].cc[k] == 2 * r) readAfter = true;
					if ((q < 0 || t <= q) && C.stg[t].cc[k] == 0) prevReadBefore = true;
				}
			bool again = false;
			for (int t = s + 1; t < C.nstg; ++t) if (C.stg[t].cout == r || C.stg[t].aout == r) again = true;   // (written again: old way)
			// C: the next stage writes another register and is the only reader of this one
			bool onlyNext = s + 1 < C.nstg && C.stg[s + 1].cout >= 1 && C.stg[s + 1].cout <= 3 && C.stg[s + 1].cout != r;
			for (int t = s + 2; t < C.nstg && onlyNext; ++t)
				for (int k = 0; k < 4; ++k) if (C.stg[t].cc[k] == 2 * r) onlyNext = false;
			if (pendC) {   // (a chain goes on, or ends in the buffer)
				if (onlyNext && !prevReadBefore && !again) modeHere = 3;
				else if (q > s && !other && !prevReadBefore && !again) modeHere = 2;
			}
			else if (q == s + 1 && !other && !readAfter && !again && ns >= 1 && ns - 1 <= 3) modeHere = 1;
			else if (q > s && !other && !prevReadBefore && !again) modeHere = 2;
			else if (onlyNext && !prevReadBefore && !again) modeHere = 3;
		}
		if (st.cop >= 2 || st.aop >= 2) M.note |= N_COMPARE;
		if ((st.cout != 0 && !modeHere) || st.aout != 0) M.note |= N_OUTREG;
		if (st.rasSwap != 0 || st.texSwap != 0) M.note |= N_SWAP;

		const bool cBoost = st.cc[1] == 0 && st.cc[3] == 0;   // b = CPREV, d = CPREV
		const bool aBoost = st.ca[1] == 0 && st.ca[3] == 0;   // b = APREV, d = APREV
		for (int k = 0; k < 4; ++k) {
			const int id = st.cc[k];
			if (id >= 2 && id <= 7 && !(k == 2 && cBoost) && ((id & 1) ? wA[id >> 1] : wC[id >> 1])) st.cc[k] = 15; // ZERO
			const int ia = st.ca[k];
			if (ia >= 1 && ia <= 3 && !(k == 2 && aBoost) && wA[ia]) st.ca[k] = 7;                               // ZERO
		}
		const int regOut = st.cout;
		if (modeHere) st.cout = 0;   // computed as the previous result (A) or for the buffer (B)
		const bool cOut = st.cout >= 1 && st.cout <= 3, aOut = st.aout >= 1 && st.aout <= 3;
		if (cOut) wC[st.cout] = true;
		if (aOut) wA[st.aout] = true;
		if (st.cout >= 1 && st.cout <= 3) M.regWritten[st.cout] = true;
		if (st.aout >= 1 && st.aout <= 3) M.regWritten[st.aout] = true;
		if (cOut && aOut) continue;   // nothing of this stage reaches the previous result

		Expr ec[3], ea[3];
		// M69: GX feeds a, b and c the low 8 bits of a TEV register (d gets the whole signed value), so a register
		// set to 256 reads as 0 there, not as 255 (gfx.txt tevwrap=0 = the old clamping)
		Arg xc[4], xa[4];
		M.ns = ns;
		// M82: a stage that reads the previous colour keeps it in the buffer, so its colour can take several PICA stages
		// exactly (two constants, a blend plus the previous result, a bias) without losing it
		M.prevToBuf = false;
		if (gTevM82 && !gNoSplit && s > 0 && buf_free(M) && st.cout == 0)
			for (int k = 0; k < 4; ++k) if (st.cc[k] == 0) M.prevToBuf = true;
		for (int k = 0; k < 4; ++k) {
			gWrapRegs = k < 3 && gTevWrap;
			xc[k] = colour_arg(M, st, s, st.cc[k]);
			xa[k] = alpha_arg(M, st, s, st.ca[k]);
		}
		gWrapRegs = false;
		M.biasPend[0] = M.biasPend[1] = 0;
		M.bufSave = M.prevToBuf; M.half[0] = gTevHalf && st.cscale == 3; M.half[1] = gTevHalf && st.ascale == 3;
		M.halfDone[0] = M.halfDone[1] = false;
		const int nc = cOut ? 0 : decompose(M, false, st.cop, st.cbias, xc[0], xc[1], xc[2], xc[3], ec);
		const int na = aOut ? 0 : decompose(M, true, st.aop, st.abias, xa[0], xa[1], xa[2], xa[3], ea);
		const int cBias = nc > 0 ? M.biasPend[0] : 0, aBias = na > 0 ? M.biasPend[1] : 0;
		// M80: x0.5 (the pellets' and the number pellets' first stage) is an extra PICA stage that multiplies by a
		// constant 128 (gfx.txt tevhalf=0 = old: drawn at x1, twice as bright)
		bool cHalf = gTevHalf && nc > 0 && st.cscale == 3 && !M.halfDone[0], aHalf = gTevHalf && na > 0 && st.ascale == 3 && !M.halfDone[1];
		const int csAll = (cHalf || M.halfDone[0]) ? 0 : scale_code(M, st.cscale), asAll = (aHalf || M.halfDone[1]) ? 0 : scale_code(M, st.ascale);
		// (M82: with a bias still to add, the scale goes on the bias stage: GX scales the biased sum)
		const int cs = cBias ? 0 : csAll, as = aBias ? 0 : asAll;
		if (modeHere == 1) out.bufMask |= (uint8_t)(1u << (ns - 1));   // the previous colour, kept for the reader
		if (M.bufSave) out.bufMask |= (uint8_t)(1u << (ns - 1));
		const int n = nc > na ? nc : na;
		bool alphaLater = false;   // M80: the alpha's constant clashed with the colour's: it gets a stage of its own
		// M69: a one-part alpha goes with the colour part whose constant it can share. It always went with the first,
		// and when that one's constant alpha was already taken (the bulborbs' and pellets' "C0 alpha" whitening stage)
		// the alpha read the wrong value. The colour parts before it pass the previous alpha on unchanged, which is
		// what the alpha's own "previous" means, so only a part after the material's first PICA stage can take it.
		int ap = 0;
		if (na == 1 && nc > 1 && ns > 0 && gTevAlphaPlace) {
			for (int p = 0; p < nc; ++p) {
				PicaStage tmp; memset(&tmp, 0, sizeof(tmp));
				bool hr[1] = { false }, ha[1] = { false };
				const uint32_t saved = M.note;
				M.note = 0;
				put_side(M, tmp, hr, ha, false, ec[p], 0);
				const bool colourClash = (M.note & N_CONST) != 0;
				put_side(M, tmp, hr, ha, true, ea[0], 0);
				const bool alphaClash = !colourClash && (M.note & N_CONST) != 0;
				M.note = saved;
				if (!alphaClash) { ap = p; break; }
			}
		}
		for (int j = 0; j < n; ++j) {
			if (ns >= GPU_NSTAGE) { M.note |= N_TRUNC; break; }
			PicaStage& ps = out.st[ns];
			ps.color = 0;
			bool haveRgb[1] = { false }, haveA[1] = { false };
			if (j < nc) put_side(M, ps, haveRgb, haveA, false, ec[j], j == nc - 1 ? cs : 0); else identity_side(ps, false);
			if (ap > 0) { if (j == ap) put_side(M, ps, haveRgb, haveA, true, ea[0], as); else identity_side(ps, true); }
			else if (j < na) {
				const uint32_t before = M.note;
				const uint32_t keepCol = ps.color;
				put_side(M, ps, haveRgb, haveA, true, ea[j], j == na - 1 ? as : 0);
				if (gTevHalf && na == 1 && !(before & N_CONST) && (M.note & N_CONST)) {
					M.note = before; ps.color = keepCol; identity_side(ps, true); alphaLater = true;
				}
			} else identity_side(ps, true);
			++ns;
		}
		if (alphaLater) {
			if (ns >= GPU_NSTAGE) M.note |= N_TRUNC;
			else {
				PicaStage& ps = out.st[ns++];
				memset(&ps, 0, sizeof(ps));
				bool haveRgb[1] = { false }, haveA[1] = { false };
				identity_side(ps, false);
				put_side(M, ps, haveRgb, haveA, true, ea[0], as);
			}
		}
		if (cBias || aBias) {
			if (ns >= GPU_NSTAGE) M.note |= N_TRUNC | N_BIAS;
			else {
				PicaStage& ps = out.st[ns++];
				memset(&ps, 0, sizeof(ps));
				bool haveRgb[1] = { false }, haveA[1] = { false };
				// ADD_SIGNED: a + b - 0.5, so b = 1 adds 0.5 and b = 0 takes 0.5 away
				Arg k; memset(&k, 0, sizeof(k));
				k.src = S_CONST; k.op = OPC_COLOR; k.needRgb = 1; k.crgb[0] = k.crgb[1] = k.crgb[2] = cBias == 1 ? 255 : 0;
				// (x + 0.5) * 0.5 is the blend half-way between x and 0.5: exact, where the sum would clamp first
				Arg k5; memset(&k5, 0, sizeof(k5));
				k5.src = S_CONST; k5.op = OPC_COLOR; k5.needRgb = 1; k5.crgb[0] = k5.crgb[1] = k5.crgb[2] = 128;
				if (cBias == 1 && cHalf) { put_side(M, ps, haveRgb, haveA, false, E3(F_INTERPOLATE, A_src(S_PREV, OPC_COLOR), k5, k5), 0); cHalf = false; }
				else if (cBias) put_side(M, ps, haveRgb, haveA, false, E2(F_ADD_SIGNED, A_src(S_PREV, OPC_COLOR), k), csAll);
				else identity_side(ps, false);
				Arg ka; memset(&ka, 0, sizeof(ka));
				ka.src = S_CONST; ka.op = OPA_ALPHA; ka.needA = 1; ka.ca = aBias == 1 ? 255 : 0;
				Arg ka5; memset(&ka5, 0, sizeof(ka5));
				ka5.src = S_CONST; ka5.op = OPA_ALPHA; ka5.needA = 1; ka5.ca = 128;
				if (aBias == 1 && aHalf) { put_side(M, ps, haveRgb, haveA, true, E3(F_INTERPOLATE, A_src(S_PREV, OPA_ALPHA), ka5, ka5), 0); aHalf = false; }
				else if (aBias) put_side(M, ps, haveRgb, haveA, true, E2(F_ADD_SIGNED, A_src(S_PREV, OPA_ALPHA), ka), asAll);
				else identity_side(ps, true);
			}
		}
		if (cHalf || aHalf) {
			if (ns >= GPU_NSTAGE) M.note |= N_TRUNC | N_SCALE;
			else {
				PicaStage& ps = out.st[ns++];
				memset(&ps, 0, sizeof(ps));
				bool haveRgb[1] = { false }, haveA[1] = { false };
				Arg half; memset(&half, 0, sizeof(half));
				half.src = S_CONST; half.op = OPC_COLOR; half.needRgb = 1; half.crgb[0] = half.crgb[1] = half.crgb[2] = 128;
				if (cHalf) put_side(M, ps, haveRgb, haveA, false, E2(F_MODULATE, A_src(S_PREV, OPC_COLOR), half), 0);
				else identity_side(ps, false);
				Arg halfA; memset(&halfA, 0, sizeof(halfA));
				halfA.src = S_CONST; halfA.op = OPA_ALPHA; halfA.needA = 1; halfA.ca = 128;
				if (aHalf) put_side(M, ps, haveRgb, haveA, true, E2(F_MODULATE, A_src(S_PREV, OPA_ALPHA), halfA), 0);
				else identity_side(ps, true);
			}
		}
		if (modeHere == 2) {
			if (ns - 1 > 3 || ns < 1) { M.note |= N_OUTREG; wC[regOut] = true; }   // (too late for the buffer: reads see 0)
			else { out.bufMask |= (uint8_t)(1u << (ns - 1)); M.regInBuf = regOut; }
		}
		if (pendA) { M.prevInBuf = false; M.regInPrev = 0; wC[pendA] = true; pendA = 0; }
		if (pendC) { M.regInPrev = 0; wC[pendC] = true; pendC = 0; }
		if (modeHere == 1) pendA = regOut;
		if (modeHere == 3) pendC = regOut;
	}
	out.nstage = ns;
	// M82: the PICA hands a stage's output to the buffer one stage late (a stage reads the buffer as it was two stages
	// back: Citra's combiner model). A stage right after the one whose output was kept reads that value as its
	// previous result instead, which is the same value.
	for (int i = 1; i < ns; ++i) {
		if (!((out.bufMask >> (i - 1)) & 1)) continue;
		PicaStage& p = out.st[i];
		for (int k = 0; k < 3; ++k)
			if (((p.srcRgb >> (4 * k)) & 15) == S_BUF) p.srcRgb = (uint16_t)((p.srcRgb & ~(15u << (4 * k))) | ((unsigned)S_PREV << (4 * k)));
	}
	out.note = M.note;
	int bits = 0; for (uint32_t m = M.note; m; m >>= 1) bits += (int)(m & 1);
	out.unsupported = bits;
}
