// 3DS window/input layer: replaces pc_window.cpp. The 3DS buttons, circle pad
// and C-stick are turned into a GameCube controller (PADStatus) every poll.
#include "pc_window.h"
#include "Dolphin/pad.h"
#include "audio/pc_audio.h"
#include <cstring>
#include <cstdio>
extern "C" void pc_settings_touch_buttons(unsigned short pressed);
extern "C" bool pc_settings_consume_game_input(void);
#include <3ds.h>

extern "C" void ctr_present_frame(void); // implemented by the graphics layer

const SDL_Scancode kDefaultKeyBindings[PC_KEY_ACT_COUNT] = {
    /* PC_KEY_ACT_A       */ SDL_SCANCODE_SPACE,      // A: Space / Left Click
    /* PC_KEY_ACT_B       */ SDL_SCANCODE_LCTRL,      // B: Ctrl / Right Click
    /* PC_KEY_ACT_X       */ SDL_SCANCODE_X,          // X: X key
    /* PC_KEY_ACT_Y       */ SDL_SCANCODE_Y,          // Y: Y key
    /* PC_KEY_ACT_Z       */ SDL_SCANCODE_Z,          // Z: Z key / Mouse wheel click
    /* PC_KEY_ACT_START   */ SDL_SCANCODE_RETURN,     // Start: Enter
    /* PC_KEY_ACT_L       */ SDL_SCANCODE_Q,          // L: Q
    /* PC_KEY_ACT_R       */ SDL_SCANCODE_E,          // R: E
    /* PC_KEY_ACT_DPAD_UP    */ SDL_SCANCODE_UP,       // D-Pad: Arrow keys
    /* PC_KEY_ACT_DPAD_DOWN  */ SDL_SCANCODE_DOWN,
    /* PC_KEY_ACT_DPAD_LEFT  */ SDL_SCANCODE_LEFT,
    /* PC_KEY_ACT_DPAD_RIGHT */ SDL_SCANCODE_RIGHT,
    /* PC_KEY_ACT_STICK_UP   */ SDL_SCANCODE_W,        // Main Stick: WASD
    /* PC_KEY_ACT_STICK_DOWN */ SDL_SCANCODE_S,
    /* PC_KEY_ACT_STICK_LEFT */ SDL_SCANCODE_A,
    /* PC_KEY_ACT_STICK_RIGHT*/ SDL_SCANCODE_D,
    /* PC_KEY_ACT_CSTICK_UP   */ SDL_SCANCODE_T,       // C-Stick (fallback): TFGH
    /* PC_KEY_ACT_CSTICK_DOWN */ SDL_SCANCODE_G,
    /* PC_KEY_ACT_CSTICK_LEFT */ SDL_SCANCODE_F,
    /* PC_KEY_ACT_CSTICK_RIGHT*/ SDL_SCANCODE_H,
    /* PC_KEY_ACT_SWARM       */ SDL_SCANCODE_C,
    /* PC_KEY_ACT_LOCKON      */ SDL_SCANCODE_R, // F chocaba con C-Stick Left
    /* PC_KEY_ACT_FIRSTPERSON */ SDL_SCANCODE_V,
    /* PC_KEY_ACT_GYRO_RECENTER */ SDL_SCANCODE_UNKNOWN, // el giroscopio va en el mando
    /* PC_KEY_ACT_BOMB        */ SDL_SCANCODE_B, // B solo es "atrás" dentro de los menús
    /* PC_KEY_ACT_SPEEDRUN_RESET */ SDL_SCANCODE_F5,
    /* PC_KEY_ACT_SWARM_STICK */ SDL_SCANCODE_UNKNOWN, // el teclado ya tiene Swarm y TFGH
    /* PC_KEY_ACT_LIEDOWN     */ SDL_SCANCODE_SLASH, // tumbarse sin la flecha abajo; los menús no la leen
    /* PC_KEY_ACT_AIM_STICK  */ SDL_SCANCODE_UNKNOWN, // el ratón ya apunta
    // Quick Save: F6/F7 are debug keys only outside deterministic mode, which
    // the feature always runs in, and F5 stays the speedrun reset.
    /* PC_KEY_ACT_QUICKSAVE    */ SDL_SCANCODE_F6,
    /* PC_KEY_ACT_QUICKLOAD    */ SDL_SCANCODE_F7,
};

static bool sQuit = false;

static s8 axis8(int v, int range)
{
	int o = v * 127 / range;
	if (o > 127) o = 127;
	if (o < -127) o = -127;
	return (s8)o;
}

extern "C" void ctr_shot_request(void);
extern "C" float pc_settings_get_free_camera_pad_scale(void);

static float sCamDrag = 0.f, sCamSubY = 0.f;
static bool sSwarmHeld = false, sSwarmPress = false;
bool pc_window_swarm_held(void) { return sSwarmHeld; }
// a level is being played (set by the game around a day; the bottom-screen radar reads the game's objects only then)
static bool sGameplayActive = false;
void pc_window_set_gameplay_active(bool active) { sGameplayActive = active; }
extern "C" bool ctr_gameplay_active(void) { return sGameplayActive; }
// the touch screen was tapped this frame (hid is scanned once per frame in pc_window_poll_events)
extern "C" int ctr_touch_tapped(void) { return (hidKeysDown() & KEY_TOUCH) ? 1 : 0; }
// where the touch screen is touched (bottom-screen pixels)
extern "C" void ctr_touch_pos(int* x, int* y)
{
	touchPosition t;
	hidTouchRead(&t);
	*x = t.px; *y = t.py;
}
extern "C" void ctr_gyro_poll(void);
extern "C" int ctr_gyro_swarm(float* x, float* y);
// touch held / let go this frame (M79: holding a finger on the map fixes it)
extern "C" int ctr_touch_held(void) { return (hidKeysHeld() & KEY_TOUCH) ? 1 : 0; }
extern "C" int ctr_touch_released(void) { return (hidKeysUp() & KEY_TOUCH) ? 1 : 0; }
extern "C" void ctr_quit_now(const char* why);   // ctr_main.cpp
bool pc_window_take_swarm_press(int player) { if (player != 0) return false; const bool p = sSwarmPress; sSwarmPress = false; return p; }
float pc_window_free_camera_sub_y(void) { return sCamSubY; }
extern "C" void pc_window_add_camera_drag(float normalizedDx)
{
	sCamDrag += normalizedDx;
	if (sCamDrag > 1.f) sCamDrag = 1.f;
	if (sCamDrag < -1.f) sCamDrag = -1.f;
}
// the camera turn not taken by the game yet (ctr_gyro.cpp adds nothing while it piles up)
extern "C" float ctr_camera_drag_pending(void) { return sCamDrag; }
extern "C" float pc_window_take_camera_drag_player(int player)
{
	if (player != 0) return 0.f;
	const float d = sCamDrag;
	sCamDrag = 0.f;
	return d;
}

void pc_window_poll_events(PADStatus* pad)
{
	// The New 3DS C-stick and the ZL/ZR buttons come from a separate service (ir:rst) that has to be started first;
	// without it they always read as untouched. hidScanInput merges its buttons in once it runs.
	static bool sIrrst = false;
	if (!sIrrst) {
		sIrrst = true;
		const Result rc = irrstInit();
		printf("[3DS] C-stick / ZL / ZR service: %s (0x%08lx)\n", R_SUCCEEDED(rc) ? "ok" : "FAILED", (unsigned long)rc);
		fflush(stdout);
	}
	// Advance the music/sound sequencer (the PC build does this in its poll too).
	pc_audio_tick();
	hidScanInput();
	ctr_gyro_poll();   // optional gyro aiming (ctr_gyro.cpp): nothing unless the player switched it on
	{
		// When started from the Homebrew Launcher, the C-stick service can be handed over without its sampling running:
		// then it never reports anything. If its shared memory shows no updates, start the sampling ourselves.
		static int sPolls = 0;
		static bool sKicked = false;
		++sPolls;
		if (irrstSharedMem && (sPolls == 30 || sPolls == 300)) {
			const u64 t0 = *(volatile u64*)&irrstSharedMem[0], t1 = *(volatile u64*)&irrstSharedMem[2];
			printf("[3DS] C-stick service ticks %llx %llx\n", (unsigned long long)t0, (unsigned long long)t1);
			if (t0 == t1 && !sKicked) {
				sKicked = true;
				const Result rc = IRRST_Initialize(10, 0);
				printf("[3DS] C-stick sampling was not running: started it (0x%08lx)\n", (unsigned long)rc);
			}
			fflush(stdout);
		}
	}
	u32 held = hidKeysHeld();
	// SELECT (not used by the game): save a screenshot into watchdog.txt for remote debugging
	if ((hidKeysDown() & KEY_SELECT) && !(held & (KEY_L | KEY_R | KEY_START))) ctr_shot_request();

	if (!aptMainLoop() && !sQuit) {
		sQuit = true;
		printf("[3DS] quit: the system asked the app to close\n");
		ctr_quit_now("HOME menu / system");   // does not return
	}

	if (!pad) // end-of-frame call: only keep the system alive
		return;
	memset(pad, 0, sizeof(PADStatus) * PAD_MAX_CONTROLLERS);
	for (int i = 1; i < PAD_MAX_CONTROLLERS; i++)
		pad[i].err = PAD_ERR_NO_CONTROLLER;
	pad[0].err = PAD_ERR_NONE;

	u16 b = 0;
	if (held & KEY_A) b |= PAD_BUTTON_A;
	if (held & KEY_B) b |= PAD_BUTTON_B;
	if (held & KEY_X) b |= PAD_BUTTON_X;
	if (held & KEY_Y) b |= PAD_BUTTON_Y;
	if (held & KEY_START) b |= PAD_BUTTON_START;
	if (held & KEY_DUP) b |= PAD_BUTTON_UP;
	if (held & KEY_DDOWN) b |= PAD_BUTTON_DOWN;
	if (held & KEY_DLEFT) b |= PAD_BUTTON_LEFT;
	if (held & KEY_DRIGHT) b |= PAD_BUTTON_RIGHT;
	if (held & KEY_L) { b |= PAD_TRIGGER_L; pad[0].triggerLeft = 255; }
	if (held & KEY_R) { b |= PAD_TRIGGER_R; pad[0].triggerRight = 255; }
	if (held & KEY_ZL) b |= PAD_TRIGGER_Z;           // ZL = Z (overhead camera)
	sSwarmHeld = (held & KEY_ZR) != 0;               // ZR = swarm: the whole squad runs to the cursor
	if (hidKeysDown() & KEY_ZR) sSwarmPress = true;
	pad[0].button = b;
	{   // button log (first few hundred changes) so the log shows what was pressed where
		static u16 lastB = 0; static int nlog = 0;
		if (b != lastB && nlog < 60) { ++nlog; printf("[pad] buttons %04x\n", b); fflush(stdout); }
		// The PC port's own menus (captain select, settings ...) read keyboard / SDL controllers / touch buttons,
		// not the GameCube pad: hand them newly pressed buttons through the touch-button entry.
		const u16 pressed = (u16)(b & ~lastB);
		if (pressed) pc_settings_touch_buttons(pressed);
		lastB = b;
	}
	pad[0].analogA = (held & KEY_A) ? 255 : 0;
	pad[0].analogB = (held & KEY_B) ? 255 : 0;

	circlePosition cp;
	hidCircleRead(&cp);
	pad[0].stickX = axis8(cp.dx, 156);
	pad[0].stickY = axis8(cp.dy, 156);

	circlePosition cs;
	irrstScanInput();
	irrstCstickRead(&cs);
	// C-stick = camera (like the PC port's Free Camera): left/right turns the camera around the captain, up/down
	// is kept for the radar zoom. Steering the squad moved to ZR (swarm to the cursor).
	{
		const int dz = 18;
		if (cs.dx > dz || cs.dx < -dz) {
			const float k = (float)cs.dx / 146.0f;
			sCamDrag += -(k > 1.f ? 1.f : (k < -1.f ? -1.f : k)) * 0.03f * pc_settings_get_free_camera_pad_scale();
			if (sCamDrag > 1.f) sCamDrag = 1.f;
			if (sCamDrag < -1.f) sCamDrag = -1.f;
		}
		sCamSubY = (cs.dy > dz || cs.dy < -dz) ? (float)axis8(cs.dy, 156) / 74.0f : 0.0f;
	}
	{   // M79 gyro SWARM mode: the tilt is the GameCube C-stick (squad direction, relative to the camera)
		float gx = 0.f, gy = 0.f;
		// M89: a real C-stick push wins over the tilt
		if (sGameplayActive && pad[0].substickX == 0 && pad[0].substickY == 0 && ctr_gyro_swarm(&gx, &gy)) {
			pad[0].substickX = (s8)(gx * 74.f);
			pad[0].substickY = (s8)(gy * 74.f);
		}
	}
	{   // the first C-stick movements go into the log, to confirm it is read
		static int ncs = 0;
		if ((cs.dx || cs.dy) && ncs < 6) { ++ncs; printf("[pad] C-stick %d,%d -> camera turn %.3f\n", cs.dx, cs.dy, sCamDrag); }
	}

	// SELECT is a handy way out while testing.
	// emergency exit: L + R + START + SELECT together (SELECT alone is a normal button now)
	const u32 kQuitCombo = KEY_L | KEY_R | KEY_START | KEY_SELECT;
	if ((held & kQuitCombo) == kQuitCombo && !sQuit) { sQuit = true; printf("[3DS] quit: L+R+START+SELECT\n"); ctr_quit_now("L+R+START+SELECT"); }

	// Let the PC port's menus and prompts (captain select, new-game questions, settings) run their input. While one
	// of them is open it owns the buttons, so the game underneath does not see them (what pc_window.cpp does on PC).
	if (pc_settings_consume_game_input()) {
		pad[0].button = 0; pad[0].analogA = pad[0].analogB = 0; pad[0].triggerLeft = pad[0].triggerRight = 0;
		pad[0].stickX = pad[0].stickY = pad[0].substickX = pad[0].substickY = 0;
	}
}

bool pc_window_should_close(void) { return sQuit; }
void pc_window_request_close(void) { sQuit = true; printf("[3DS] quit: requested by the game\n"); fflush(stdout); }
void pc_window_swap_buffers(void) { ctr_present_frame(); }
void pc_window_shutdown(void) {}
int pc_window_get_width(void) { return 400; }
int pc_window_get_height(void) { return 240; }
double pc_window_get_refresh_rate(void) { return 60.0; }
bool pc_window_get_vsync_enabled(void) { return true; }
const char* pc_window_get_last_error(void) { return ""; }
SDL_GameController* pc_window_get_controller(void) { return nullptr; }
SDL_GameController* pc_window_get_controller_p2(void) { return nullptr; }
