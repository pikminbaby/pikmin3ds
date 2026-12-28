// The bottom screen during a day: a field radar with the area's real map (from the game's own radar screen), the
// Pikmin, Onions, ship and parts on it, turned so the camera's forward is up, plus the day, the sun meter, the
// captain's health and the Pikmin counts. The frame and panels are pre-rendered artwork (ctr_bottom_art.cpp, made by
// tools/bottom_art/gen.py); only a few textured quads are drawn on top.
//
// Cost: it runs on the main thread after the game's frame (GXCopyDisp -> ctr_gpu_frame_end -> ctr_bottom_hook) and
// redraws only every 4th frame (about 7 times a second), every 8th when frames run long; in between nothing at all is
// drawn or copied for the bottom screen. Tap the touch screen to change the zoom.
#include "FlowController.h"
#include "NaviMgr.h"
#include "Navi.h"
#include "PikiMgr.h"
#include "Piki.h"
#include "ItemMgr.h"
#include "GoalItem.h"
#include "UfoItem.h"
#include "PikiHeadItem.h"
#include "PlayerState.h"
#include "RadarInfo.h"
#include "GameStat.h"
#include "gameflow.h"
#include "WorldClock.h"
#include "teki.h"
#include "system.h"
#include "Graphics.h"
#include "Camera.h"
#include "Texture.h"
#include "Pcam/CameraManager.h"
#include "Pcam/Camera.h"
#include "zen/ogRader.h"
#include "ctr_bottom_art.h"
extern "C" unsigned long long svcGetSystemTick(void);   // libctru (3ds.h clashes with the game headers)
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// from ctr_gpu.h (not included: its renderer headers clash with the game's own TexImg)
struct GpuTexture;
struct BotTVtx { float x, y, u, v; uint32_t abgr; };
bool ctr_gpu_on_main_thread(void);
bool ctr_gpu_bottom_begin(uint32_t clearRgba);
void ctr_gpu_bottom_end(void);
void ctr_gpu_bottom_textured(GpuTexture* t, const BotTVtx* v, int n, int clipL, int clipT, int clipR, int clipB);
GpuTexture* ctr_gpu_tex_create(const uint32_t* rgba, int w, int h);
void ctr_gpu_tex_update(GpuTexture* t, const uint32_t* rgba, int w, int h);

extern "C" bool ctr_gameplay_active(void);
extern "C" int ctr_touch_tapped(void);
extern "C" void ctr_touch_pos(int* x, int* y);
extern "C" int ctr_gyro_state(void);   // ctr_gyro.cpp: 0 off, 1 on, 2 measuring drift
extern "C" void ctr_gyro_toggle(void);
extern "C" void* ctr_gfx_texobj_own(const void* texObj);
extern "C" void ctr_gfx_own_free(void* t);
// M72: the game's own HUD on the bottom screen (drawGameInfo.cpp)
extern "C" int ctr_hud_on_bottom(void);
extern "C" int ctr_cfg_int(const char* key, int def);
extern "C" void* gCtrBottomHud;
extern "C" void ctr_hud_draw_bottom(void* hud, Graphics* gfx);
extern "C" void ctr_hud_draw_skip(Graphics* gfx, int state, int x, int y);
extern "C" void ctr_hud_draw_text(Graphics* gfx, const char* text, int x, int y, int centred, int r, int g, int b);
extern "C" const char* ctr_gyro_mode_name(void);   // ctr_gyro.cpp (M79)
extern "C" int ctr_gyro_map_fixed(void);
extern "C" void ctr_gyro_set_map_fixed(int on);
extern "C" int ctr_touch_held(void);               // ctr_window.cpp
extern "C" int ctr_touch_released(void);
// M75: END DAY test button, off since M78 (gfx.txt dayskip=1 shows it). Two taps within 2 s: the game then ends the day the normal way
// (gameCoreSection.cpp reads the request), so days can be skipped to check that every day starts.
extern "C" { volatile int gCtrSkipDayRequest = 0; }
extern "C" void ctr_gfx_bottom_pass(int on);

namespace {

// ---------------------------------------------------------------------------------------------------------------
// state

zen::ogRaderMgr* sRadar[STAGE_COUNT] = {};   // one per area, only to load its map screen (p_map0N.blo) once
GpuTexture* sBg = nullptr;
GpuTexture* sAtlas = nullptr;
bool sArtTried = false;
enum { SHOW_NONE, SHOW_DAY, SHOW_IDLE };
int sShowing = SHOW_NONE;
unsigned sFrame = 0;
unsigned sPulse = 0;
const float kZoom[3] = { 2.2f, 1.15f, 0.6f };   // screen pixels per map pixel (the map is 310 px for 5400 units)
int sZoom = 1;
uint64_t sLastTick = 0;
float sFrameMs = 33.f;                           // smoothed frame time
uint64_t sCostTicks = 0;
unsigned sCostN = 0;

const float kTicksPerMs = 268111.856f;
const float kCogX = 257.f, kCogY = 19.f;
const float kCogX2 = 294.f, kCogY2 = 74.f;   // M86: with the game HUD down here: right side under the day counter (was top left, over the sun)
// (kCogX, kCogY: the GYRO button in the top bar of the old radar screen, tools/bottom_art/gen.py GYRO_BTN)
uint64_t sToastUntil = 0;                        // the gyro message shows until then
const int kClipL = kBotOverlayX, kClipT = kBotOverlayY;
const int kClipR = kBotOverlayX + kBotOverlaySize, kClipB = kBotOverlayY + kBotOverlaySize;

inline uint32_t abgr(int r, int g, int b, int a) { return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24); }

bool load_art()
{
	if (sArtTried) return sBg && sAtlas;
	sArtTried = true;
	uint32_t* tmp = sBg ? nullptr : (uint32_t*)malloc(sizeof(uint32_t) * BOT_BG_W * BOT_BG_H);
	if (tmp) {
		for (int i = 0; i < BOT_BG_W * BOT_BG_H; ++i) {
			const uint32_t v = kBotBg565[i];
			const uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
			tmp[i] = abgr((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2), 255);
		}
		sBg = ctr_gpu_tex_create(tmp, BOT_BG_W, BOT_BG_H);
		free(tmp);
	}
	if (!sAtlas) sAtlas = ctr_gpu_tex_create(kBotAtlas, BOT_ATLAS_W, BOT_ATLAS_H);
	printf("[radar] bottom screen art %s\n", sBg && sAtlas ? "ready" : "FAILED (out of memory)");
	return sBg && sAtlas;
}

// ---------------------------------------------------------------------------------------------------------------
// quad batches

struct Batch {
	enum { MAXV = 6 * 420 };
	BotTVtx v[MAXV];
	int n = 0;
	GpuTexture* tex = nullptr;
	float tw = 1, th = 1;   // texture size, for atlas pixel rectangles
	int cl = 0, ct = 0, cr = 320, cb = 240;

	void begin(GpuTexture* t, float w, float h, int l, int tp, int r, int b)
	{
		n = 0; tex = t; tw = w; th = h; cl = l; ct = tp; cr = r; cb = b;
	}
	void flush()
	{
		if (n >= 3) ctr_gpu_bottom_textured(tex, v, n, cl, ct, cr, cb);
		n = 0;
	}
	// a quad from four corners (clockwise from top-left) and texture coordinates 0..1
	void quad4(const float* xs, const float* ys, float u0, float v0, float u1, float v1, uint32_t c)
	{
		if (n + 6 > MAXV) flush();
		const float us[4] = { u0, u1, u1, u0 }, vs[4] = { v0, v0, v1, v1 };
		static const int idx[6] = { 0, 1, 2, 0, 2, 3 };
		for (int k = 0; k < 6; ++k) {
			BotTVtx& o = v[n++];
			const int i = idx[k];
			o.x = xs[i]; o.y = ys[i]; o.u = us[i]; o.v = vs[i]; o.abgr = c;
		}
	}
	// an atlas rectangle (a sub-rectangle of it when sw/sh are given) drawn axis-aligned at (x, y), scaled by s
	void sprite(const BotRect& r, float x, float y, uint32_t c = 0xFFFFFFFFu, float s = 1.f, int sw = -1, int sh = -1)
	{
		const int w = sw >= 0 ? sw : r.w, h = sh >= 0 ? sh : r.h;
		if (w <= 0 || h <= 0) return;
		const float xs[4] = { x, x + w * s, x + w * s, x }, ys[4] = { y, y, y + h * s, y + h * s };
		quad4(xs, ys, r.x / tw, r.y / th, (r.x + w) / tw, (r.y + h) / th, c);
	}
	// an atlas rectangle centred on (cx, cy), rotated by ang (radians, clockwise on screen), pivot at (px, py)
	// in sprite pixels
	void rsprite(const BotRect& r, float cx, float cy, float ang, float s, float px, float py, uint32_t c = 0xFFFFFFFFu)
	{
		const float ca = cosf(ang), sa = sinf(ang);
		const float lx[4] = { -px, r.w - px, r.w - px, -px }, ly[4] = { -py, -py, r.h - py, r.h - py };
		float xs[4], ys[4];
		for (int i = 0; i < 4; ++i) {
			xs[i] = cx + (lx[i] * ca - ly[i] * sa) * s;
			ys[i] = cy + (lx[i] * sa + ly[i] * ca) * s;
		}
		quad4(xs, ys, r.x / tw, r.y / th, (r.x + r.w) / tw, (r.y + r.h) / th, c);
	}
	// a whole texture as an axis-aligned square centred on (cx, cy)
	void icon(float cx, float cy, float size, uint32_t c)
	{
		const float h = size * 0.5f;
		const float xs[4] = { cx - h, cx + h, cx + h, cx - h }, ys[4] = { cy - h, cy - h, cy + h, cy + h };
		quad4(xs, ys, 0, 0, 1, 1, c);
	}
};

Batch sB;

// right-aligned number at xr, vertically centred on yc
void number(const char* s, float xr, float yc, const BotRect* glyphs, bool slash)
{
	int w = 2;
	for (const char* p = s; *p; ++p) {
		const int g = *p == '/' ? (slash ? 10 : -1) : *p - '0';
		if (g < 0 || g > 10) continue;
		w += glyphs[g].w - 2;
	}
	float x = floorf(xr - w + 0.5f);
	for (const char* p = s; *p; ++p) {
		const int g = *p == '/' ? (slash ? 10 : -1) : *p - '0';
		if (g < 0 || g > 10) continue;
		const BotRect& r = glyphs[g];
		sB.sprite(r, x, floorf(yc - r.h * 0.5f + 0.5f));
		x += r.w - 2;
	}
}

// ---------------------------------------------------------------------------------------------------------------
// the radar

struct View {
	float cx, cy;     // player's map position (map pixels)
	float ca, sa;     // rotation
	float k;          // zoom
	// map pixels -> screen
	void to_screen(float mx, float my, float& sx, float& sy) const
	{
		const float dx = (mx - cx) * k, dy = (my - cy) * k;
		// camera forward up: the map turned by (camera angle + 180 degrees)
		sx = kBotRadarCX - (dx * ca - dy * sa);
		sy = kBotRadarCY - (dx * sa + dy * ca);
	}
};

inline void map_px(const Vector3f& p, float& mx, float& my)
{
	// as ogRaderMgr::ogCalcDispXZ (without its x10)
	mx = (p.x + 2800.0f) * 310.0f / 5400.0f;
	my = (p.z + 4300.0f) * 528.0f / 9200.0f;
}

float camera_forward_angle()
{
	if (gsys && gsys->mDGXGfx && gsys->mDGXGfx->mCamera) {
		const Vector3f& z = gsys->mDGXGfx->mCamera->mViewZAxis;   // points back at the camera
		if (z.x * z.x + z.z * z.z > 1e-6f) return atan2f(-z.x, -z.z);
	}
	if (cameraMgr && cameraMgr->mCamera) {
		const float az = cameraMgr->mCamera->getPolar().mAzimuth;   // the camera sits at target + (sin az, cos az)
		return atan2f(-sinf(az), -cosf(az));
	}
	return 0.f;
}

// the game's radar textures, decoded once into textures of our own (freed when the area changes)
struct OwnTex { Texture* src; GpuTexture* gpu; bool tried; };
OwnTex sOwn[8];
int sOwnStage = -1;

void own_reset(int stage)
{
	if (sOwnStage == stage) return;
	for (OwnTex& o : sOwn) { if (o.gpu) ctr_gfx_own_free(o.gpu); o = OwnTex(); }
	sOwnStage = stage;
}

GpuTexture* game_tex(Texture* t)
{
	if (!t) return nullptr;
	for (OwnTex& o : sOwn)
		if (o.src == t) return o.gpu;
	for (OwnTex& o : sOwn) {
		if (o.src) continue;
		o.src = t;
		if (t->mAttachName == (u32)-1) t->attach();
		o.gpu = t->mTexObj ? (GpuTexture*)ctr_gfx_texobj_own(t->mTexObj) : nullptr;
		printf("[radar] texture %dx%d for the bottom screen %s\n", t->mWidth, t->mHeight, o.gpu ? "ready" : "failed");
		return o.gpu;
	}
	return nullptr;
}

// ---------------------------------------------------------------------------------------------------------------
// M91 (testers' most-wanted): the map is discovered. An area's map starts hidden and opens up around the captain as he
// walks; what was seen stays open for later days (one small file per save slot and area on the SD card:
// sdmc:/pikmin/mapfog_<slot>_<area>.bin, written when play stops: pause, day end). A new game starts with every
// map hidden again (a file from a later day than the one being played belongs to an older game and is ignored).
// Challenge mode and gfx.txt mapfog=0: the whole map, as before.
enum { FOG_W = 64, FOG_H = 128 };                // cells over the map picture (~310 x 528 map pixels: ~84 x 72 units)
const float kFogR0 = 340.f, kFogR1 = 560.f;      // fully open within kFogR0 units of the captain, fading out to kFogR1
uint8_t sFog[FOG_W * FOG_H];                     // 0 hidden .. 255 seen
uint32_t sFogPx[FOG_W * FOG_H];
GpuTexture* sFogTex = nullptr;
int sFogStage = -1, sFogSlot = -1, sFogDay = -1;
bool sFogDirty = false, sFogTexDirty = true;
uint64_t sFogTexAt = 0;
int sFogOn = -1;

bool fog_wanted()
{
	if (sFogOn < 0) sFogOn = ctr_cfg_int("mapfog", 1) != 0 ? 1 : 0;
	return sFogOn && !gameflow.mIsChallengeMode;
}
void fog_path(char* buf, size_t n, int slot, int stage) { snprintf(buf, n, "sdmc:/pikmin/mapfog_%d_%d.bin", slot, stage); }
void fog_save()
{
	if (!sFogDirty || sFogStage < 0 || sFogSlot < 0) return;
	sFogDirty = false;
	char path[64];
	fog_path(path, sizeof(path), sFogSlot, sFogStage);
	FILE* f = fopen(path, "wb");
	if (!f) { printf("[radar] map discovery: could not write %s\n", path); return; }
	const int32_t head[2] = { 0x31464D50, sFogDay };   // "PMF1", the day it was written on
	fwrite(head, sizeof(head), 1, f);
	fwrite(sFog, sizeof(sFog), 1, f);
	fclose(f);
}
void fog_load(int stage, int slot, int day)
{
	fog_save();
	sFogStage = stage; sFogSlot = slot; sFogDay = day;
	memset(sFog, 0, sizeof(sFog));
	sFogTexDirty = true;
	if (day <= 1) { sFogDirty = true; return; }   // a new game: hidden (and any old file is replaced at the next save)
	char path[64];
	fog_path(path, sizeof(path), slot, stage);
	FILE* f = fopen(path, "rb");
	if (!f) return;
	int32_t head[2] = { 0, 0 };
	const bool ok = fread(head, sizeof(head), 1, f) == 1 && head[0] == 0x31464D50 && head[1] <= day && fread(sFog, sizeof(sFog), 1, f) == 1;
	fclose(f);
	if (!ok) memset(sFog, 0, sizeof(sFog));
	int seen = 0;
	for (uint8_t v : sFog) seen += v > 128;
	printf("[radar] map discovery: area %d slot %d day %d, %d%% seen\n", stage, slot, day, seen * 100 / (FOG_W * FOG_H));
}
// open the map around a world position
void fog_reveal(const Vector3f& p, float mw, float mh)
{
	float mx, my;
	map_px(p, mx, my);
	const float sx = 310.f / 5400.f, sy = 528.f / 9200.f;      // map pixels per unit
	const float cw = mw / FOG_W, ch = mh / FOG_H;              // map pixels per cell (the map picture is mw x mh)
	const float rx = kFogR1 * sx, ry = kFogR1 * sy;
	const int x0 = (int)floorf((mx - rx) / cw), x1 = (int)floorf((mx + rx) / cw);
	const int y0 = (int)floorf((my - ry) / ch), y1 = (int)floorf((my + ry) / ch);
	for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < FOG_H; ++y)
		for (int x = x0 < 0 ? 0 : x0; x <= x1 && x < FOG_W; ++x) {
			const float dx = ((x + 0.5f) * cw - mx) / sx, dy = ((y + 0.5f) * ch - my) / sy;   // units
			const float d = sqrtf(dx * dx + dy * dy);
			if (d >= kFogR1) continue;
			const int v = d <= kFogR0 ? 255 : (int)(255.f * (kFogR1 - d) / (kFogR1 - kFogR0));
			uint8_t& c = sFog[y * FOG_W + x];
			if (v > c) { c = (uint8_t)v; sFogDirty = true; sFogTexDirty = true; }
		}
}
// the hiding layer over the map (the screen's background colour, see-through where seen); remade at most 4 times a
// second, only when something opened up
GpuTexture* fog_texture(uint64_t now)
{
	if (sFogTexDirty && (!sFogTex || now - sFogTexAt > (uint64_t)(kTicksPerMs * 250.f))) {
		for (int i = 0; i < FOG_W * FOG_H; ++i) {
			const uint32_t a = 255u - sFog[i];
			sFogPx[i] = 0x0Bu | (0x14u << 8) | (0x0Eu << 16) | (a << 24);
		}
		if (!sFogTex) sFogTex = ctr_gpu_tex_create(sFogPx, FOG_W, FOG_H);
		else ctr_gpu_tex_update(sFogTex, sFogPx, FOG_W, FOG_H);
		sFogTexDirty = false;
		sFogTexAt = now;
	}
	return sFogTex;
}

inline uint32_t colour_abgr(const Colour& c, int alphaScale = 255) { return abgr(c.r, c.g, c.b, (c.a * alphaScale) / 255); }

// gyro aiming: the GYRO button in the top bar lights up while it is on, and says what a tap did (both screens: day and standby)
void draw_gyro_ui()
{
	const int gs = ctr_gyro_state();
	if (gs) sB.sprite(kBot_gyro_btn, kCogX - kBot_gyro_btn.w * 0.5f, kCogY - kBot_gyro_btn.h * 0.5f);
	const BotRect* msg = nullptr;
	if (gs == 2) msg = &kBot_gyro_hold;
	else if (svcGetSystemTick() < sToastUntil) msg = gs ? &kBot_gyro_on : &kBot_gyro_off;
	if (msg) sB.sprite(*msg, floorf((kBotSunTrack[0] + kBotSunTrack[2]) * 0.5f - msg->w * 0.5f + 0.5f),
	                   floorf((kBotSunTrack[1] + kBotSunTrack[3]) * 0.5f - msg->h * 0.5f + 0.5f));
}
// a tap on the cog: gyro aiming on / off (true if the tap was there)
bool gyro_tap(uint64_t now)
{
	if (!ctr_touch_tapped()) return false;
	int tx = 0, ty = 0;
	ctr_touch_pos(&tx, &ty);
	// generous: the button and the space around it in the top bar
	bool hit;
	if (ctr_hud_on_bottom())   // M86: the button sits at (kCogX2, kCogY2) with the game's HUD on this screen
		hit = tx >= kCogX2 - 24 && tx <= kCogX2 + 24 && ty >= kCogY2 - 16 && ty <= kCogY2 + 16;
	else
		hit = tx >= kCogX - 22 && tx <= kCogX + 22 && ty <= kCogY + 19;
	static int sTapLogs = 0;
	if (sTapLogs < 40) { ++sTapLogs; printf("[touch] tap %d,%d%s\n", tx, ty, hit ? " -> gyro button" : ""); }
	if (!hit) return false;
	ctr_gyro_toggle();
	sToastUntil = now + (uint64_t)(kTicksPerMs * 1600.f);
	return true;
}

void draw_day(zen::ogRaderMgr* radar, Navi* navi)
{
	zen::ogRaderMgr::BottomArt art;
	radar->getBottomArt(art);

	View V;
	map_px(navi->getPosition(), V.cx, V.cy);
	const float g = camera_forward_angle();
	V.ca = cosf(g); V.sa = sinf(g);
	V.k = kZoom[sZoom];
	const float R = kBotGlassR;

	// 1. background art
	sB.begin(sBg, BOT_BG_W, BOT_BG_H, 0, 0, 320, 240);
	{
		const float xs[4] = { 0, 320, 320, 0 }, ys[4] = { 0, 0, 240, 240 };
		// the texture is padded to 512x256 inside the renderer; 0..1 is the 320x240 picture itself
		sB.quad4(xs, ys, 0, 0, 1, 1, 0xFFFFFFFFu);
	}
	sB.flush();

	// 2. the area's map, from the game's own radar screen
	if (GpuTexture* mt = game_tex(art.map)) {
		const float mw = art.mapW > 0 ? art.mapW : 310.f, mh = art.mapH > 0 ? art.mapH : 528.f;
		float xs[4], ys[4];
		V.to_screen(0, 0, xs[0], ys[0]);
		V.to_screen(mw, 0, xs[1], ys[1]);
		V.to_screen(mw, mh, xs[2], ys[2]);
		V.to_screen(0, mh, xs[3], ys[3]);
		sB.begin(mt, 1, 1, kClipL, kClipT, kClipR, kClipB);
		sB.quad4(xs, ys, 0, 0, 1, 1, abgr(196, 238, 176, 235));   // a soft leaf-green over the dark glass
		sB.flush();
	}

	// 3. view cone, enemies, sprouts, Pikmin (atlas)
	sB.begin(sAtlas, BOT_ATLAS_W, BOT_ATLAS_H, kClipL, kClipT, kClipR, kClipB);
	const float face = navi->mFaceDirection;
	const float markAng = g - face;   // the marker's arrow points up when the captain faces the camera's forward
	sB.rsprite(kBot_cone, kBotRadarCX, kBotRadarCY, markAng, 0.9f, kBot_cone.w * 0.5f, (float)kBot_cone.h, abgr(255, 255, 255, 200));

	const float dotS = sZoom == 2 ? 0.75f : (sZoom == 1 ? 0.9f : 1.f);
	auto put_dot = [&](const BotRect& r, const Vector3f& p, float s) {
		float mx, my, sx, sy;
		map_px(p, mx, my);
		V.to_screen(mx, my, sx, sy);
		const float dx = sx - kBotRadarCX, dy = sy - kBotRadarCY;
		if (dx * dx + dy * dy > (R + 4) * (R + 4)) return;
		sB.sprite(r, floorf(sx - r.w * s * 0.5f + 0.5f), floorf(sy - r.h * s * 0.5f + 0.5f), 0xFFFFFFFFu, s);
	};
	if (tekiMgr) {
		Iterator it(tekiMgr);
		CI_LOOP(it)
		{
			Creature* t = *it;
			if (t && t->isAlive() && t->isVisible()) put_dot(kBot_dot_e, t->getPosition(), dotS);
		}
	}
	if (itemMgr && itemMgr->getPikiHeadMgr()) {
		Iterator it(itemMgr->getPikiHeadMgr());
		CI_LOOP(it)
		{
			Creature* s = *it;
			if (s) put_dot(kBot_dot_s, s->getPosition(), dotS);
		}
	}
	if (pikiMgr) {
		Iterator it(pikiMgr);
		CI_LOOP(it)
		{
			Piki* p = static_cast<Piki*>(*it);
			if (!p || !p->isAlive()) continue;
			const BotRect& r = p->mColor == Red ? kBot_dot_r : (p->mColor == Yellow ? kBot_dot_y : kBot_dot_b);
			put_dot(r, p->getPosition(), dotS);
		}
	}
	sB.flush();

	// 4. ship parts, the Onions and the ship: the game's own radar icons
	auto draw_icon = [&](int idx, const Vector3f& p, bool clampToRim, float sizeScale) {
		float mx, my, sx, sy;
		map_px(p, mx, my);
		V.to_screen(mx, my, sx, sy);
		float dx = sx - kBotRadarCX, dy = sy - kBotRadarCY;
		const float d = sqrtf(dx * dx + dy * dy);
		int alpha = 255;
		const float lim = R - 8.f;
		if (d > lim) {
			if (!clampToRim) return;
			sx = kBotRadarCX + dx / d * lim; sy = kBotRadarCY + dy / d * lim;   // off the radar: wait at its rim
			alpha = 190;
		}
		float size = art.iconW[idx] > 0 ? art.iconW[idx] * 0.5f : 16.f;
		size = size < 11.f ? 11.f : (size > 20.f ? 20.f : size);
		size *= sizeScale;
		GpuTexture* t = game_tex(art.icon[idx]);
		if (t) {
			sB.begin(t, 1, 1, kClipL, kClipT, kClipR, kClipB);
			sB.icon(floorf(sx + 0.5f), floorf(sy + 0.5f), size, colour_abgr(art.col[idx], alpha));
			sB.flush();
		} else {
			static const BotRect* fb[5] = { &kBot_dot_b, &kBot_dot_r, &kBot_dot_y, &kBot_pip1, &kBot_sun };
			const BotRect& r = *fb[idx];
			sB.begin(sAtlas, BOT_ATLAS_W, BOT_ATLAS_H, kClipL, kClipT, kClipR, kClipB);
			sB.sprite(r, floorf(sx - r.w * 0.7f + 0.5f), floorf(sy - r.h * 0.7f + 0.5f), abgr(255, 255, 255, alpha), 1.4f);
			sB.flush();
		}
	};
	if (radarInfo && playerState && playerState->hasRadar()) {
		int n = 0;
		for (RadarInfo::PartsInfo* info = radarInfo->getFirst(); info && n < 40; info = info->getNext(), ++n) draw_icon(4, info->getPos(), false, 0.8f);
	}
	if (itemMgr) {
		for (int c = 0; c < 3; ++c) {
			GoalItem* goal = itemMgr->getContainer(c);
			// container colours are Blue = 0, Red = 1, Yellow = 2, as the icons
			if (goal) draw_icon(c, goal->getPosition(), true, 1.f);
		}
		if (UfoItem* ufo = itemMgr->getUfo()) draw_icon(3, ufo->getPosition(), true, 1.f);
	}

	// 5. the captain: a pulse ring and the direction marker, always in the middle
	sB.begin(sAtlas, BOT_ATLAS_W, BOT_ATLAS_H, kClipL, kClipT, kClipR, kClipB);
	{
		const float t = sPulse / 100.f;
		const float s = 0.45f + t * 0.75f;
		const int a = (int)(220.f * (1.f - t));
		sB.rsprite(kBot_pulse, kBotRadarCX, kBotRadarCY, 0.f, s, kBot_pulse.w * 0.5f, kBot_pulse.h * 0.5f, abgr(255, 255, 255, a));
	}
	sB.rsprite(kBot_marker, kBotRadarCX, kBotRadarCY, markAng, 1.f, kBot_marker.w * 0.5f, kBot_marker.h * 0.5f);
	sB.flush();

	// 6. the frame over the radar and the panels' live values
	sB.begin(sAtlas, BOT_ATLAS_W, BOT_ATLAS_H, 0, 0, 320, 240);
	sB.sprite(kBotOverlayRect, (float)kBotOverlayX, (float)kBotOverlayY);
	for (int i = 0; i < 3; ++i) {
		sB.sprite(i == sZoom ? kBot_pip1 : kBot_pip0, floorf(kBotRadarCX - 14 + i * 10 + 0.5f), floorf(kBotRadarCY + kBotRingR - 9 + 0.5f));
	}

	// sun meter
	{
		const float st = gameflow.mParameters ? gameflow.mParameters->mStartHour() : 7.f;
		const float en = gameflow.mParameters ? gameflow.mParameters->mEndHour() : 19.f;
		float f = en > st ? (gameflow.mWorldClock.mTimeOfDay - st) / (en - st) : 0.f;
		f = f < 0 ? 0 : (f > 1 ? 1 : f);
		const float* t = kBotSunTrack;
		const float sx = t[0] + 6 + f * (t[2] - t[0] - 12);
		const int fw = (int)(sx - t[0] - 1);
		if (fw > 0) sB.sprite(kBot_sunfill, t[0] + 1, t[1] + 1, 0xFFFFFFFFu, 1.f, fw > kBot_sunfill.w ? kBot_sunfill.w : fw, kBot_sunfill.h);
		sB.sprite(kBot_sun, floorf(sx - kBot_sun.w * 0.5f + 0.5f), floorf((t[1] + t[3]) * 0.5f - kBot_sun.h * 0.5f + 0.5f));
	}

	// health
	{
		const float maxH = C_NAVI_PARM(navi, mHealth);
		float f = maxH > 0 ? navi->mHealth / maxH : 0.f;
		f = f < 0 ? 0 : (f > 1 ? 1 : f);
		const uint32_t c = f > 0.5f ? abgr(112, 208, 62, 255) : (f > 0.25f ? abgr(244, 198, 40, 255) : abgr(232, 72, 50, 255));
		const int fw = (int)(kBot_hpfill.w * f + 0.5f);
		if (fw > 0) sB.sprite(kBot_hpfill, kBotHealth[0] + 1, kBotHealth[1] + 1, c, 1.f, fw, kBot_hpfill.h);
	}

	// numbers
	char buf[16];
	if (playerState) {
		snprintf(buf, sizeof(buf), "%d", playerState->getCurrDay());
		number(buf, kBot_day[0] + 22, kBot_day[1], kBotGlyph_big, true);
		snprintf(buf, sizeof(buf), "%02d/%02d", playerState->getCurrParts(), playerState->getTotalParts());
		number(buf, kBot_parts[0], kBot_parts[1], kBotGlyph_sml, true);
	}
	const int rows[3] = { GameStat::mapPikis[Red], GameStat::mapPikis[Yellow], GameStat::mapPikis[Blue] };
	for (int i = 0; i < 3; ++i) {
		snprintf(buf, sizeof(buf), "%d", rows[i] < 0 ? 0 : (rows[i] > 999 ? 999 : rows[i]));
		number(buf, kBotRows[i][0], kBotRows[i][1], kBotGlyph_hug, false);
	}
	snprintf(buf, sizeof(buf), "%d", (int)GameStat::formationPikis);
	number(buf, kBot_squad[0], kBot_squad[1], kBotGlyph_big, true);
	snprintf(buf, sizeof(buf), "%d", (int)GameStat::allPikis);
	number(buf, kBot_total[0], kBot_total[1], kBotGlyph_big, true);

	draw_gyro_ui();
	sB.flush();
}

// M72 (gfx.txt hudbottom=1, the default): the bottom screen made only of the game's own pieces. The area's map from
// the game's radar fills the screen, turned so the camera's forward is up, with the radar's own icons on it: Pikmin,
// sprouts, Olimar in the middle, the Onions, the ship and its parts. The game's HUD (sun meter, day, captain and
// health, Pikmin counters) is drawn over it by the caller, in its GameCube layout.
const float kMapCX = 160.f, kMapCY = 124.f;
void draw_map_game(zen::ogRaderMgr* radar, Navi* navi)
{
	zen::ogRaderMgr::BottomArt art;
	radar->getBottomArt(art);
	// M79: the map turns with the camera, or stays as the game's map is drawn (held finger on the map switches)
	const float g = ctr_gyro_map_fixed() ? (float)M_PI : camera_forward_angle();
	const float ca = cosf(g), sa = sinf(g), k = kZoom[sZoom];
	float cx, cy;
	map_px(navi->getPosition(), cx, cy);
	auto to_screen = [&](float mx, float my, float& sx, float& sy) {
		const float dx = (mx - cx) * k, dy = (my - cy) * k;
		sx = kMapCX - (dx * ca - dy * sa);
		sy = kMapCY - (dx * sa + dy * ca);
	};
	// the map
	if (GpuTexture* mt = game_tex(art.map)) {
		const float mw = art.mapW > 0 ? art.mapW : 310.f, mh = art.mapH > 0 ? art.mapH : 528.f;
		float xs[4], ys[4];
		to_screen(0, 0, xs[0], ys[0]);
		to_screen(mw, 0, xs[1], ys[1]);
		to_screen(mw, mh, xs[2], ys[2]);
		to_screen(0, mh, xs[3], ys[3]);
		sB.begin(mt, 1, 1, 0, 0, 320, 240);
		sB.quad4(xs, ys, 0, 0, 1, 1, 0xFFFFFFFFu);
		sB.flush();
		// M91: the parts not discovered yet
		if (fog_wanted()) {
			const int stage = sOwnStage;
			const int slot = gameflow.mPlayState.mSaveSlot;
			const int day = gameflow.mWorldClock.mCurrentDay;   // 1 on the first day of a game
			if (stage != sFogStage || slot != sFogSlot || day != sFogDay) fog_load(stage, slot, day);
			fog_reveal(navi->getPosition(), mw, mh);
			if (GpuTexture* ft = fog_texture(svcGetSystemTick())) {
				sB.begin(ft, 1, 1, 0, 0, 320, 240);
				sB.quad4(xs, ys, 0, 0, 1, 1, 0xFFFFFFFFu);
				sB.flush();
			}
		}
	}
	// one icon of the game's radar (idx into art), size from its picture
	auto icon_size = [&](int idx, float lo, float hi) {
		float s = art.iconW[idx] > 0 ? art.iconW[idx] * 0.5f : 12.f;
		return s < lo ? lo : (s > hi ? hi : s);
	};
	auto put_many = [&](int idx, auto&& each) {
		GpuTexture* t = game_tex(art.icon[idx]);
		if (!t) return;
		const float size = icon_size(idx, 5.f, 10.f);
		const uint32_t c = colour_abgr(art.col[idx]);
		sB.begin(t, 1, 1, 0, 0, 320, 240);
		each([&](const Vector3f& p) {
			float mx, my, sx, sy;
			map_px(p, mx, my);
			to_screen(mx, my, sx, sy);
			if (sx < -8 || sx > 328 || sy < -8 || sy > 248) return;
			sB.icon(floorf(sx + 0.5f), floorf(sy + 0.5f), size, c);
		});
		sB.flush();
	};
	if (itemMgr && itemMgr->getPikiHeadMgr()) {
		put_many(8, [&](auto&& put) {
			Iterator it(itemMgr->getPikiHeadMgr());
			CI_LOOP(it) { if (Creature* s = *it) put(s->getPosition()); }
		});
	}
	if (pikiMgr) {
		static const int kCol[3] = { Blue, Red, Yellow };   // icons 5, 6, 7
		for (int i = 0; i < 3; ++i) {
			put_many(5 + i, [&](auto&& put) {
				Iterator it(pikiMgr);
				CI_LOOP(it)
				{
					Piki* p = static_cast<Piki*>(*it);
					if (p && p->isAlive() && p->mColor == kCol[i]) put(p->getPosition());
				}
			});
		}
	}
	// the Onions, the ship and its parts (the first ones wait at the edge when off the screen)
	auto big_icon = [&](int idx, const Vector3f& p, bool clampToEdge) {
		float mx, my, sx, sy;
		map_px(p, mx, my);
		to_screen(mx, my, sx, sy);
		int alpha = 255;
		const float m = 10.f;
		if (sx < m || sx > 320 - m || sy < m || sy > 240 - m) {
			if (!clampToEdge) return;
			sx = sx < m ? m : (sx > 320 - m ? 320 - m : sx);
			sy = sy < m ? m : (sy > 240 - m ? 240 - m : sy);
			alpha = 190;
		}
		GpuTexture* t = game_tex(art.icon[idx]);
		if (!t) return;
		sB.begin(t, 1, 1, 0, 0, 320, 240);
		sB.icon(floorf(sx + 0.5f), floorf(sy + 0.5f), icon_size(idx, 11.f, 20.f), colour_abgr(art.col[idx], alpha));
		sB.flush();
	};
	if (radarInfo && playerState && playerState->hasRadar()) {
		int n = 0;
		for (RadarInfo::PartsInfo* info = radarInfo->getFirst(); info && n < 40; info = info->getNext(), ++n) big_icon(4, info->getPos(), false);
	}
	if (itemMgr) {
		for (int c = 0; c < 3; ++c)
			if (GoalItem* goal = itemMgr->getContainer(c)) big_icon(c, goal->getPosition(), true);
		if (UfoItem* ufo = itemMgr->getUfo()) big_icon(3, ufo->getPosition(), true);
	}
	// Olimar in the middle, turned the way he faces
	if (GpuTexture* t = game_tex(art.icon[9])) {
		const float size = icon_size(9, 12.f, 20.f);
		const float ang = g - navi->mFaceDirection;
		BotRect r; r.x = 0; r.y = 0; r.w = 1; r.h = 1;
		sB.begin(t, 1, 1, 0, 0, 320, 240);
		sB.rsprite(r, kMapCX, kMapCY, ang, size, 0.5f, 0.5f, colour_abgr(art.col[9]));
		sB.flush();
	}
}

// the gyro button (top left) and its message, the only port-made pieces left (the gyro is not part of the game)
const int kSkipX = 6, kSkipY = 46;   // M75: END DAY button, just under the gyro button
void draw_gyro_ui2()
{
	if (!sAtlas) return;
	sB.begin(sAtlas, BOT_ATLAS_W, BOT_ATLAS_H, 0, 0, 320, 240);
	const int gs = ctr_gyro_state();
	// M80: always shown (testers could not find it while off): dimmed when off, full when on
	sB.sprite(kBot_gyro_btn, kCogX2 - kBot_gyro_btn.w * 0.5f, kCogY2 - kBot_gyro_btn.h * 0.5f, gs ? 0xFFFFFFFFu : abgr(120, 120, 120, 200));
	const BotRect* msg = nullptr;
	if (gs == 2) msg = &kBot_gyro_hold;
	else if (svcGetSystemTick() < sToastUntil && !gs) msg = &kBot_gyro_off;   // (the mode's name is drawn as text, M79)
	if (msg) sB.sprite(*msg, floorf(kMapCX - msg->w * 0.5f + 0.5f), floorf(kMapCY - 30.f - msg->h * 0.5f + 0.5f));
	sB.flush();
}

} // namespace

extern "C" void ctr_bottom_hook(void)
{
	// the loading-screen thread presents frames too, while the main thread builds the level: hands off then
	if (!ctr_gpu_on_main_thread()) return;
	// the HUD the top screen handed over this frame (used now or never: it lives in a heap reset at day end)
	void* const hud = gCtrBottomHud;
	gCtrBottomHud = nullptr;

	const uint64_t now = svcGetSystemTick();
	if (sLastTick) {
		const float ms = (float)(now - sLastTick) / kTicksPerMs;
		if (ms > 0 && ms < 500) sFrameMs += (ms - sFrameMs) * 0.1f;
	}
	sLastTick = now;

	const int stage = flowCont.mCurrentStage ? flowCont.mCurrentStage->mStageID : -1;
	Navi* navi = naviMgr ? naviMgr->getNavi() : nullptr;
	const bool inDay = ctr_gameplay_active() && navi && pikiMgr && itemMgr && stage >= 0 && stage < STAGE_COUNT;

	if (!inDay) {
		fog_save();   // M91: what was discovered goes to the SD card while nothing is being played
		// M86 (user): outside a day (boot, title, menus, loading) no port artwork: the bottom screen is cleared to
		// black once and the art is let go
		if (sShowing != SHOW_IDLE) {
			if (sBg) { ctr_gfx_own_free(sBg); sBg = nullptr; sArtTried = false; }
			if (ctr_gpu_bottom_begin(0x000000FFu)) ctr_gpu_bottom_end();
			sShowing = SHOW_IDLE;
		}
		return;
	}

	static int sSkipOn = -1;
	if (sSkipOn < 0) sSkipOn = ctr_cfg_int("dayskip", 0) == 1 && ctr_hud_on_bottom() ? 1 : 0;
	static uint64_t sSkipArmUntil = 0, sSkipShowUntil = 0;
	bool skipHit = false;
	if (sSkipOn && ctr_touch_tapped()) {
		int tx = 0, ty = 0;
		ctr_touch_pos(&tx, &ty);
		if (tx >= kSkipX - 6 && tx <= kSkipX + 84 && ty >= kSkipY - 6 && ty <= kSkipY + 22) {
			skipHit = true;
			if (now < sSkipArmUntil) {
				sSkipArmUntil = 0;
				gCtrSkipDayRequest = 1;
				sSkipShowUntil = now + (uint64_t)(kTicksPerMs * 3000.f);
				printf("[3DS] END DAY button: day end requested\n");
			} else {
				sSkipArmUntil = now + (uint64_t)(kTicksPerMs * 2000.f);
			}
		}
	}
	const int skipState = now < sSkipShowUntil ? 2 : now < sSkipArmUntil ? 1 : 0;
	// M79: a short tap on the map changes the zoom (on letting go); a finger held on it ~0.6 s fixes the map / lets
	// it turn with the camera again
	static bool sTouchOnMap = false, sHoldDone = false;
	static uint64_t sTouchStart = 0, sMapToastUntil = 0;
	const bool gyroHit = !skipHit && gyro_tap(now);
	if (ctr_touch_tapped()) { sTouchOnMap = !skipHit && !gyroHit; sHoldDone = false; sTouchStart = now; }
	if (sTouchOnMap && !sHoldDone && ctr_touch_held() && now - sTouchStart > (uint64_t)(kTicksPerMs * 600.f)) {
		sHoldDone = true;
		ctr_gyro_set_map_fixed(!ctr_gyro_map_fixed());
		sMapToastUntil = now + (uint64_t)(kTicksPerMs * 1800.f);
		printf("[radar] map %s\n", ctr_gyro_map_fixed() ? "fixed" : "turns with the camera");
	}
	if (ctr_touch_released()) {
		if (sTouchOnMap && !sHoldDone) sZoom = (sZoom + 1) % 3;
		sTouchOnMap = false;
	}
	++sFrame;
	// M74: with the game's HUD down here (hudbottom=1) it costs ~2 ms of the game thread a frame (M73 log) plus the drawing
	// thread's and the GPU's share, so in a day it is drawn every other frame (15 updates a second; the screen keeps the
	// last picture in between, citro3d swaps the bottom buffers only on frames that drew it). gfx.txt botevery=1 = every
	// frame (old). Under ~15 FPS every other frame anyway.
	static int sBotEvery = -1;
	if (sBotEvery < 0) { sBotEvery = ctr_cfg_int("botevery", 2); if (sBotEvery < 1) sBotEvery = 1; if (sBotEvery > 4) sBotEvery = 4; }
	unsigned every = ctr_hud_on_bottom() ? (unsigned)sBotEvery : 1u;
	if (sFrameMs > 66.f && every < 2u) every = 2u;
	if (sShowing == SHOW_DAY && (sFrame % every) != 0) return;

	if (ctr_hud_on_bottom()) {
		// M72: in a day only the gyro pieces of the port's own art are used: the big background goes (graphics memory
		// is short in Forest of Hope); the standby screen loads it again
		// M86: only the small atlas (the gyro button); the big background is never made here
		if (!sAtlas) sAtlas = ctr_gpu_tex_create(kBotAtlas, BOT_ATLAS_W, BOT_ATLAS_H);
		if (sBg) { ctr_gfx_own_free(sBg); sBg = nullptr; sArtTried = false; }
	} else if (!load_art()) return;
	if (!sRadar[stage]) {
		sRadar[stage] = new zen::ogRaderMgr;   // loads the area's map screen (p_map0N.blo) once
		printf("[radar] bottom screen map for area %d loaded\n", stage);
	}
	own_reset(stage);
	if (!ctr_gpu_bottom_begin(0x0B140EFFu)) return;
	sPulse = (unsigned)((now / (uint64_t)(kTicksPerMs * 16.f)) % 100u);   // 1.6 s cycle, in 100 steps
	if (ctr_hud_on_bottom()) {
		draw_map_game(sRadar[stage], navi);
		if (hud && gsys && gsys->mDGXGfx) {
			ctr_gfx_bottom_pass(1);
			ctr_hud_draw_bottom(hud, gsys->mDGXGfx);
			if (sSkipOn) ctr_hud_draw_skip(gsys->mDGXGfx, skipState, kSkipX, kSkipY);
			// M79 messages: the gyro mode just picked, the map choice, and a label while the map is fixed
			if (now < sToastUntil && ctr_gyro_state() == 1)
				ctr_hud_draw_text(gsys->mDGXGfx, ctr_gyro_mode_name(), (int)kMapCX, (int)kMapCY - 36, 1, 255, 230, 90);
			if (now < sMapToastUntil)
				ctr_hud_draw_text(gsys->mDGXGfx, ctr_gyro_map_fixed() ? "MAP FIXED" : "MAP TURNS WITH CAMERA", (int)kMapCX,
				                  (int)kMapCY + 24, 1, 255, 230, 90);
			if (ctr_gyro_map_fixed()) ctr_hud_draw_text(gsys->mDGXGfx, "FIXED MAP", kSkipX, sSkipOn ? kSkipY + 18 : kSkipY, 0, 200, 220, 255);
			ctr_gfx_bottom_pass(0);
		}
		draw_gyro_ui2();
	} else {
		draw_day(sRadar[stage], navi);
	}
	ctr_gpu_bottom_end();
	sShowing = SHOW_DAY;

	sCostTicks += svcGetSystemTick() - now;
	if (++sCostN == 256) {
		printf("[radar] bottom screen: %.2f ms CPU per update, every %u frames (frame %.1f ms)\n",
		       (float)sCostTicks / kTicksPerMs / 256.f, every, sFrameMs);
		sCostTicks = 0; sCostN = 0;
	}
}
