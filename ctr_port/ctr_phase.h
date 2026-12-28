// Phase marks for the game thread's frame profile (no system headers: included by game files).
#pragma once

// Where the game's thread spends a frame (M48): each mark ends the phase that was running and starts the named one, so
// the phases add up to the whole frame. Printed with the renderer's report every ~2 s ("[main] ms per frame").
enum {
	CTRP_LOOP, CTRP_INPUT, CTRP_UPDATE, CTRP_DRAW, CTRP_SIM, CTRP_AI, CTRP_DONE, CTRP_MSGS, CTRP_RETRACE,
	CTRP_OVERLAY, CTRP_PRESENT, CTRP_POLL, CTRP_COPYDISP, CTRP_AFTER, CTRP_SLEEP,
	// M50: inside the world draw (GameCoreSection::draw); "draw" is then what is left (HUD, renderer setup ...)
	CTRP_W_SOUND, CTRP_W_MAP, CTRP_W_TEKI, CTRP_W_PIKI, CTRP_W_PANIM, CTRP_W_NAVI, CTRP_W_OBJ, CTRP_W_SHADOW, CTRP_W_XLU,
	CTRP_W_WORK, CTRP_W_PELLET, CTRP_W_PLANT,   // M51: "items" split (CTRP_W_OBJ is now the item manager only)
	CTRP_COUNT
};
#ifdef __3DS__
#ifdef __cplusplus
extern "C" {
#endif
void ctr_prof_mark(int phase);
#ifdef __cplusplus
}
#endif
#define CTR_PHASE(p) ctr_prof_mark(p)
#else
#define CTR_PHASE(p) ((void)0)
#endif
