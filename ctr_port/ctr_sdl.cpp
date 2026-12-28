// 3DS: the handful of SDL2 functions the PC support code still calls.
// Most return "nothing there"; timing and RWops (file reading) are real.
#include <SDL2/SDL.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <3ds.h>
#include "ctr_prof.h"

extern "C" {

static char gSdlError[128] = "";
const char* SDL_GetError(void) { return gSdlError; }

Uint32 SDL_GetTicks(void) { return (Uint32)osGetTime(); }
Uint64 SDL_GetPerformanceCounter(void) { return svcGetSystemTick(); }
Uint64 SDL_GetPerformanceFrequency(void) { return SYSCLOCK_ARM11; }

int SDL_InitSubSystem(Uint32) { return 0; }
void SDL_QuitSubSystem(Uint32) {}

int SDL_PushEvent(SDL_Event*) { return 0; }
int SDL_OpenURL(const char*) { return -1; }
char* SDL_GetClipboardText(void) { char* s = (char*)malloc(1); if (s) s[0] = 0; return s; }
int SDL_SetClipboardText(const char*) { return 0; }
void SDL_StartTextInput(void) {}
void SDL_StopTextInput(void) {}
SDL_bool SDL_IsTextInputActive(void) { return SDL_FALSE; }

const Uint8* SDL_GetKeyboardState(int* numkeys)
{
	static Uint8 keys[SDL_NUM_SCANCODES];
	if (numkeys) *numkeys = SDL_NUM_SCANCODES;
	return keys;
}
SDL_Keymod SDL_GetModState(void) { return KMOD_NONE; }
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode) { return SDLK_UNKNOWN; }
const char* SDL_GetKeyName(SDL_Keycode) { return ""; }
Uint32 SDL_GetMouseState(int* x, int* y) { if (x) *x = 0; if (y) *y = 0; return 0; }

int SDL_GetNumDisplayModes(int) { return 0; }
int SDL_GetDisplayMode(int, int, SDL_DisplayMode*) { return -1; }
int SDL_GetDesktopDisplayMode(int, SDL_DisplayMode* m)
{
	if (m) { memset(m, 0, sizeof(*m)); m->w = 400; m->h = 240; m->refresh_rate = 60; }
	return 0;
}
SDL_DisplayOrientation SDL_GetDisplayOrientation(int) { return SDL_ORIENTATION_LANDSCAPE; }

Sint16 SDL_GameControllerGetAxis(SDL_GameController*, SDL_GameControllerAxis) { return 0; }
Uint8 SDL_GameControllerGetButton(SDL_GameController*, SDL_GameControllerButton) { return 0; }
int SDL_GameControllerGetSensorData(SDL_GameController*, SDL_SensorType, float*, int) { return -1; }
SDL_GameControllerType SDL_GameControllerGetType(SDL_GameController*) { return SDL_CONTROLLER_TYPE_UNKNOWN; }
SDL_bool SDL_GameControllerHasSensor(SDL_GameController*, SDL_SensorType) { return SDL_FALSE; }
const char* SDL_GameControllerName(SDL_GameController*) { return "3DS"; }
int SDL_GameControllerRumble(SDL_GameController*, Uint16, Uint16, Uint32) { return -1; }
int SDL_GameControllerSetSensorEnabled(SDL_GameController*, SDL_SensorType, SDL_bool) { return -1; }
int SDL_SensorGetData(SDL_Sensor*, float*, int) { return -1; }

// Audio: one SDL device, played through the 3DS DSP (ndsp). A thread on the
// New 3DS's spare CPU core runs the game's mixer callback in small chunks and
// queues the result; SDL_LockAudioDevice is a recursive lock around that.
// Anything failing (most often a missing sdmc:/3ds/dspfirm.cdc) just leaves the
// game silent.
namespace {
constexpr int kAudBufs = 4;
constexpr int kAudFrames = 1024;   // per ndsp buffer
constexpr int kAudChunk = 128;     // frames mixed per lock hold (4 ms of sound: the longest the game thread can wait)
RecursiveLock sAudLock;
bool sAudLockInit = false;
SDL_AudioCallback sAudCb = nullptr;
void* sAudUser = nullptr;
volatile bool sAudPaused = true;
volatile bool sAudRun = false;
bool sAudOpen = false;
bool sAudFailed = false;
Thread sAudThread = nullptr;
LightEvent sAudEvent;
ndspWaveBuf sAudWb[kAudBufs];
s16* sAudMem = nullptr;

void aud_lock_init() {
	if (!sAudLockInit) { RecursiveLock_Init(&sAudLock); sAudLockInit = true; }
}
void aud_ndsp_cb(void*) { LightEvent_Signal(&sAudEvent); }
// Threads waiting for the sound lock (the game's thread: every sound effect and music step takes it). The mixer took it
// back the moment it let go, chunk after chunk, so the game thread could wait for a whole buffer (10+ ms) at random
// moments: stutter. Now the mixer lets a waiting thread in between chunks.
volatile int sAudWaiters = 0;
volatile u64 sAudBusyTk = 0;   // time spent in the game's mixer (reported by the render thread: it shares the core)

// M51 "idle mode": with the render thread on the same core, the mixer used to run above it and cut 4-10 ms out of the
// middle of every worker frame (the GPU then finished later and the game thread waited for it). Now the mixer runs
// below the worker, in the worker's idle time, with 128 ms of sound queued. It is raised back above the worker when
// the queue runs low (worker checks at every kick / frame) or when the game thread waits for the sound lock the mixer
// holds (no priority inversion), and lowers itself again once all buffers are queued.
bool sAudIdleMode = false;
s32 sAudPrioHi = 0x2F, sAudPrioLo = 0x31;
volatile bool sAudBoosted = false;
volatile unsigned sAudBoosts = 0;
int aud_queued() {
	int q = 0;
	for (int i = 0; i < kAudBufs; i++) {
		const u8 st = sAudWb[i].status;
		if (st == NDSP_WBUF_QUEUED || st == NDSP_WBUF_PLAYING) ++q;
	}
	return q;
}
void aud_boost() {
	if (!sAudIdleMode || sAudBoosted || !sAudThread) return;
	sAudBoosted = true;
	++sAudBoosts;
	svcSetThreadPriority(threadGetHandle(sAudThread), sAudPrioHi);
}

void aud_fill(ndspWaveBuf* wb) {
	s16* out = (s16*)wb->data_vaddr;
	for (int f = 0; f < kAudFrames; f += kAudChunk) {
		Uint8* dst = (Uint8*)(out + f * 2);
		const int bytes = kAudChunk * 2 * (int)sizeof(s16);
		RecursiveLock_Lock(&sAudLock);
		const u64 t0 = svcGetSystemTick();
		if (!sAudPaused && sAudCb) sAudCb(sAudUser, dst, bytes);
		else memset(dst, 0, bytes);
		sAudBusyTk += svcGetSystemTick() - t0;
		RecursiveLock_Unlock(&sAudLock);
		for (int w = 0; w < 40 && sAudWaiters > 0; ++w) svcSleepThread(50 * 1000);   // at most 2 ms
	}
	DSP_FlushDataCache(out, kAudFrames * 2 * sizeof(s16));
	wb->nsamples = kAudFrames;
	ndspChnWaveBufAdd(0, wb);
}

void aud_thread(void*) {
	ctr_enable_ftz(); // fading reverb/filter tails hit denormals, which this FPU handles very slowly
	while (sAudRun) {
		for (int i = 0; i < kAudBufs && sAudRun; i++) {
			if (sAudWb[i].status == NDSP_WBUF_FREE || sAudWb[i].status == NDSP_WBUF_DONE)
				aud_fill(&sAudWb[i]);
		}
		if (sAudIdleMode && sAudBoosted && aud_queued() >= kAudBufs - 1) {
			sAudBoosted = false;
			svcSetThreadPriority(CUR_THREAD_HANDLE, sAudPrioLo);
		}
		if (sAudRun) LightEvent_Wait(&sAudEvent);
	}
}

// M77: the sound loader thread (M73) is stopped and waited for before closing: it was left running (often in the
// middle of a read from the SD card) when the process ended, and closing the game could crash the console.
volatile int sBgQuit = 0;
Thread sBgThread = nullptr;
void bg_stop() {
	if (!sBgThread) return;
	sBgQuit = 1;
	threadJoin(sBgThread, 1500000000ULL);    // it finishes its current wave (a read takes ~15 ms) and leaves
	sBgThread = nullptr;                      // (not freed: harmless at exit, and safe if it did not stop in time)
}
void aud_close() {
	bg_stop();
	if (!sAudOpen) return;
	sAudRun = false;
	LightEvent_Signal(&sAudEvent);
	if (sAudThread) { threadJoin(sAudThread, 1000000000ULL); threadFree(sAudThread); sAudThread = nullptr; }
	ndspSetCallback(nullptr, nullptr);
	ndspChnWaveBufClear(0);
	ndspExit();
	if (sAudMem) { linearFree(sAudMem); sAudMem = nullptr; }
	sAudOpen = false;
}
} // namespace

extern "C" int ctr_gfx_rt_core(void);
extern "C" int gCtrCore1Limit;   // ctr_main.cpp
// M73: a background thread for the game side (the sound loader): on the spare core 1 when the system gives the app
// some of it, else on core 0 below the game thread (it then runs while the game waits for the render thread)
extern "C" int ctr_thread_start(void (*fn)(void*), void* arg, int stackKb)
{
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	Thread t = nullptr;
	if (gCtrCore1Limit > 0) t = threadCreate(fn, arg, (size_t)stackKb * 1024, prio + 1 > 0x3F ? 0x3F : prio + 1, 1, false);
	if (!t) t = threadCreate(fn, arg, (size_t)stackKb * 1024, prio + 2 > 0x3F ? 0x3F : prio + 2, 0, false);
	printf("[3DS] sound loader thread %s\n", t ? "started" : "failed (loading on the game thread)");
	if (t) sBgThread = t;
	return t ? 1 : 0;
}
extern "C" void ctr_sleep_us(unsigned us) { svcSleepThread((s64)us * 1000); }
extern "C" int ctr_bg_quit(void) { return sBgQuit; }
extern "C" int ctr_cfg_int(const char* key, int def);

// closing from the HOME menu (ctr_main.cpp): sound off before the process ends
extern "C" void ctr_audio_shutdown(void) { aud_close(); }

// render thread (core 2): called at every kick and frame start; raises the mixer when less than ~64 ms is queued
extern "C" void ctr_audio_worker_check(void)
{
	if (sAudIdleMode && !sAudBoosted && sAudOpen && aud_queued() <= 2) aud_boost();
}
extern "C" unsigned ctr_audio_take_boosts(void) { const unsigned b = sAudBoosts; sAudBoosts -= b; return b; }

extern "C" uint64_t ctr_audio_take_busy_ticks(void)
{
	const u64 t = sAudBusyTk;
	sAudBusyTk -= t;
	return t;
}

SDL_AudioDeviceID SDL_OpenAudioDevice(const char*, int, const SDL_AudioSpec* want, SDL_AudioSpec* have, int)
{
	if (sAudOpen) { snprintf(gSdlError, sizeof(gSdlError), "audio device busy"); return 0; }
	if (sAudFailed || !want || !want->callback) { snprintf(gSdlError, sizeof(gSdlError), "audio unavailable"); return 0; }
	sAudFailed = true; // cleared on success
	aud_lock_init();
	Result rc = ndspInit();
	if (R_FAILED(rc)) {
		snprintf(gSdlError, sizeof(gSdlError), "ndspInit failed %08lX (need sdmc:/3ds/dspfirm.cdc - run DSP1 once)", (unsigned long)rc);
		printf("[3DS] audio: %s\n", gSdlError);
		return 0;
	}
	sAudMem = (s16*)linearAlloc(kAudBufs * kAudFrames * 2 * sizeof(s16));
	if (!sAudMem) {
		ndspExit();
		snprintf(gSdlError, sizeof(gSdlError), "no linear memory for audio");
		printf("[3DS] audio: %s\n", gSdlError);
		return 0;
	}
	memset(sAudMem, 0, kAudBufs * kAudFrames * 2 * sizeof(s16));
	const int rate = want->freq > 0 ? want->freq : 32000;
	ndspSetOutputMode(NDSP_OUTPUT_STEREO);
	ndspChnReset(0);
	ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
	ndspChnSetRate(0, (float)rate);
	ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
	float mix[12] = {};
	mix[0] = mix[1] = 1.0f;
	ndspChnSetMix(0, mix);
	memset(sAudWb, 0, sizeof(sAudWb));
	for (int i = 0; i < kAudBufs; i++) {
		sAudWb[i].data_vaddr = sAudMem + i * kAudFrames * 2;
		sAudWb[i].nsamples = kAudFrames;
		sAudWb[i].status = NDSP_WBUF_FREE;
	}
	sAudCb = want->callback;
	sAudUser = want->userdata;
	sAudPaused = true;
	if (have) {
		*have = *want;
		have->freq = rate;
		have->format = AUDIO_S16SYS;
		have->channels = 2;
		have->silence = 0;
		have->samples = kAudChunk;
		have->size = kAudChunk * 4;
	}
	LightEvent_Init(&sAudEvent, RESET_ONESHOT);
	ndspSetCallback(aud_ndsp_cb, nullptr);
	sAudRun = true;
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	prio = prio > 0x19 ? prio - 1 : 0x18;
	int core = 2;
	// The render thread (fast mode) also runs on core 2, and the mixer took 11-28 ms of each of its frames (M44 log).
	// Then the mixer goes to core 1, with the app's share of that core raised (gfx.txt audiocore=2 keeps it on core 2).
	// (The core-1 share is set once at startup, ctr_main.cpp: M45 asked for it here a second time, the system refused, and
	// the mixer stayed on core 2.)
	if (ctr_gfx_rt_core() == 2 && ctr_cfg_int("audiocore", 1) == 1) {
		// M68: back to 50 by default: at a 30% share the mixer took 23-34 ms of each ~40 ms frame on core 1 and the sound
		// crackled (M67 log). M67: 30% is enough now (the mixer needs 8-10 ms of a ~42 ms frame in Forest of Hope since M63/M64); on core 2 it
		// took that time straight from the render thread. gfx.txt audiocore1min=N sets the share needed (50 = as before).
		if (gCtrCore1Limit > 0 && gCtrCore1Limit >= ctr_cfg_int("audiocore1min", 50)) {
			sAudThread = threadCreate(aud_thread, nullptr, 32 * 1024, prio, 1, false);
			if (sAudThread) core = 1;
		}
		if (!sAudThread) printf("[3DS] audio: core 1 not available (share %d%%), mixer stays on core 2 with the render thread\n", gCtrCore1Limit);
	}
	if (!sAudThread) sAudThread = threadCreate(aud_thread, nullptr, 32 * 1024, prio, core, false);
	if (!sAudThread) {
		core = 1;
		// core 1 (already granted 30% for the watchdog) as a fallback
		sAudThread = threadCreate(aud_thread, nullptr, 32 * 1024, prio, core, false);
	}
	if (!sAudThread) {
		core = 0;
		sAudThread = threadCreate(aud_thread, nullptr, 32 * 1024, prio, -2, false);
	}
	// M51: mixer below the render thread on core 2, raised only when needed (see sAudIdleMode). off by default since M52 (it made the game thread wait for sound); gfx.txt audioidle=1 = on.
	if (sAudThread && core == 2 && ctr_gfx_rt_core() == 2 && ctr_cfg_int("audioidle", 0) == 1) {
		sAudPrioHi = prio;
		s32 mainPrio = 0x30;
		svcGetThreadPriority(&mainPrio, CUR_THREAD_HANDLE);
		sAudPrioLo = mainPrio + 1 <= 0x3F ? mainPrio + 1 : 0x3F;   // the render thread runs at the game thread's priority
		if (R_SUCCEEDED(svcSetThreadPriority(threadGetHandle(sAudThread), sAudPrioLo))) {
			sAudIdleMode = true;
			printf("[3DS] audio: mixer runs in the render thread's idle time (raised when the queue runs low)\n");
		}
	}
	if (!sAudThread) {
		sAudRun = false;
		ndspSetCallback(nullptr, nullptr);
		ndspExit();
		linearFree(sAudMem);
		sAudMem = nullptr;
		snprintf(gSdlError, sizeof(gSdlError), "could not start audio thread");
		printf("[3DS] audio: %s\n", gSdlError);
		return 0;
	}
	sAudOpen = true;
	sAudFailed = false;
	static bool atexitSet = false;
	if (!atexitSet) { atexitSet = true; atexit(aud_close); }
	printf("[3DS] audio: ndsp running, %d Hz, mixer on core %d\n", rate, core);
	return 1;
}
void SDL_CloseAudioDevice(SDL_AudioDeviceID id) { if (id == 1) aud_close(); }
void SDL_PauseAudioDevice(SDL_AudioDeviceID id, int pause_on) { if (id == 1) sAudPaused = pause_on != 0; }
void SDL_LockAudioDevice(SDL_AudioDeviceID id)
{
	if (id != 1 || !sAudOpen) return;
	__atomic_add_fetch(&sAudWaiters, 1, __ATOMIC_SEQ_CST);
	if (sAudIdleMode && RecursiveLock_TryLock(&sAudLock) != 0) {
		// (TryLock returns 0 when it got the lock) the mixer holds it: lift it above the worker so it lets go now
		aud_boost();
		RecursiveLock_Lock(&sAudLock);
	} else if (!sAudIdleMode) {
		RecursiveLock_Lock(&sAudLock);
	}
	__atomic_sub_fetch(&sAudWaiters, 1, __ATOMIC_SEQ_CST);
}
void SDL_UnlockAudioDevice(SDL_AudioDeviceID id) { if (id == 1 && sAudOpen) RecursiveLock_Unlock(&sAudLock); }
SDL_AudioStream* SDL_NewAudioStream(const SDL_AudioFormat, const Uint8, const int, const SDL_AudioFormat, const Uint8, const int) { return NULL; }
int SDL_AudioStreamPut(SDL_AudioStream*, const void*, int) { return -1; }
int SDL_AudioStreamGet(SDL_AudioStream*, void*, int) { return -1; }
int SDL_AudioStreamAvailable(SDL_AudioStream*) { return 0; }
int SDL_AudioStreamFlush(SDL_AudioStream*) { return 0; }
void SDL_FreeAudioStream(SDL_AudioStream*) {}

void SDL_free(void* p) { free(p); }
void* SDL_memset(void* dst, int c, size_t len) { return memset(dst, c, len); }

// File reading through SDL_RWops, backed by stdio.
static Sint64 rw_size(SDL_RWops* c)
{
	FILE* f = (FILE*)c->hidden.unknown.data1;
	long cur = ftell(f);
	fseek(f, 0, SEEK_END);
	long end = ftell(f);
	fseek(f, cur, SEEK_SET);
	return end;
}
static Sint64 rw_seek(SDL_RWops* c, Sint64 off, int whence)
{
	FILE* f = (FILE*)c->hidden.unknown.data1;
	if (fseek(f, (long)off, whence) != 0) return -1;
	return ftell(f);
}
static size_t rw_read(SDL_RWops* c, void* p, size_t sz, size_t n)
{
	return fread(p, sz, n, (FILE*)c->hidden.unknown.data1);
}
static size_t rw_write(SDL_RWops* c, const void* p, size_t sz, size_t n)
{
	return fwrite(p, sz, n, (FILE*)c->hidden.unknown.data1);
}
static int rw_close(SDL_RWops* c)
{
	if (c->hidden.unknown.data1) fclose((FILE*)c->hidden.unknown.data1);
	free(c);
	return 0;
}
SDL_RWops* SDL_RWFromFile(const char* file, const char* mode)
{
	FILE* f = fopen(file, mode);
	if (!f) return NULL;
	SDL_RWops* c = (SDL_RWops*)calloc(1, sizeof(SDL_RWops));
	if (!c) { fclose(f); return NULL; }
	c->size = rw_size;
	c->seek = rw_seek;
	c->read = rw_read;
	c->write = rw_write;
	c->close = rw_close;
	c->type = SDL_RWOPS_STDFILE;
	c->hidden.unknown.data1 = f;
	return c;
}
int SDL_RWclose(SDL_RWops* c) { return c->close(c); }
size_t SDL_RWread(SDL_RWops* c, void* p, size_t sz, size_t n) { return c->read(c, p, sz, n); }
Sint64 SDL_RWsize(SDL_RWops* c) { return c->size(c); }

} // extern "C"
