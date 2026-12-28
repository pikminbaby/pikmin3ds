// Pikmin for the New 3DS: startup. Opens the disc image from the SD card,
// hands it to the game's file layer, then runs the game's own startup.
// libctru has its own "MemInfo" type, which collides with the game's MemInfo class.
#define MemInfo CtruMemInfo
#include <3ds.h>
#include <3ds/allocator/mappable.h>
#undef MemInfo
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <stdarg.h>
#include "gc_iso.h"
#include "ctr_trace.h"
#include <signal.h>
#include <malloc.h>
#include <exception>
#include "ctr_prof.h"

#define DISC_DIR "sdmc:/pikmin"
#include "system.h"
#include "App.h"
#include "sysNew.h"
#include "settings/pc_settings.h"
#include "settings/pc_settings_p2d.h"

extern "C" {
// Memory split. libctru calls __system_allocateHeaps() before main(); this replaces its default
// (which would split the memory 50/50 with a small cap). The game needs a regular heap of about
// 40 MB; everything else goes to linear memory (GPU command buffer, vertex data and textures).
extern char* fake_heap_start;
extern char* fake_heap_end;
extern u32 __ctru_heap;
extern u32 __ctru_linear_heap;
extern u32 __ctru_heap_size;
extern u32 __ctru_linear_heap_size;
u32 gCtrRemaining = 0;

#define HEAP_MIN_BYTES   (40u << 20)
#define LINEAR_MAX_BYTES (30u << 20)   // M62: was 24 MB (6 MB moved over from the game heaps, see newPikiGame.cpp)
#define LINEAR_MIN_BYTES (6u << 20)

void __system_allocateHeaps(void)
{
	Handle reslimit = 0;
	if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE))) svcBreak(USERBREAK_PANIC);
	s64 maxCommit = 0, currentCommit = 0;
	ResourceLimitType type = RESLIMIT_COMMIT;
	svcGetResourceLimitLimitValues(&maxCommit, reslimit, &type, 1);
	svcGetResourceLimitCurrentValues(&currentCommit, reslimit, &type, 1);
	svcCloseHandle(reslimit);

	u32 remaining = (u32)(maxCommit - currentCommit) & ~0xFFFu;
	gCtrRemaining = remaining;

	u32 heap = remaining > HEAP_MIN_BYTES + LINEAR_MAX_BYTES ? remaining - LINEAR_MAX_BYTES : HEAP_MIN_BYTES;
	if (heap + LINEAR_MIN_BYTES > remaining) heap = remaining - LINEAR_MIN_BYTES;
	heap &= ~0xFFFu;
	u32 linear = remaining - heap;
	if (heap > (OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN)) {
		linear += heap - (OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN);
		heap = OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN;
	}
	__ctru_heap_size = heap;
	__ctru_linear_heap_size = linear;

	if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0, heap, MEMOP_ALLOC, (MemPerm)(MEMPERM_READ | MEMPERM_WRITE))))
		svcBreak(USERBREAK_PANIC);
	if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0x0, 0x0, linear, MEMOP_ALLOC_LINEAR, (MemPerm)(MEMPERM_READ | MEMPERM_WRITE))))
		svcBreak(USERBREAK_PANIC);

	mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);

	fake_heap_start = (char*)__ctru_heap;
	fake_heap_end = fake_heap_start + heap;
}

// The game was written for a PC with megabytes of stack; libctru's default is 32 KB.
u32 __stacksize__ = 1024 * 1024;

volatile unsigned gCtrFrame = 0;
static char sRing[64][112];
static volatile unsigned sRingIdx = 0;

void ctr_trace(const char* fmt, ...)
{
	unsigned i = __sync_fetch_and_add(&sRingIdx, 1u) & 63u;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(sRing[i], sizeof(sRing[i]), fmt, ap);
	va_end(ap);
}
}

// The log. Line buffering wrote every line to the SD card at once, from whichever thread printed it: the 2-second reports
// (40+ lines) then cost the game thread and the render thread tens of ms in one go, a visible hitch every 2 s (M45).
// Now the log is collected in a 32 KB buffer and written once a second by the watchdog thread (core 1); fflush(stdout)
// elsewhere only marks it as due. gfx.txt logflush=1 brings back the old line-by-line writing (for chasing a crash).
static bool sLogFast = false;
static volatile bool sLogDue = false;
extern "C" int __real_fflush(FILE* f);
extern "C" int __wrap_fflush(FILE* f)
{
	if (sLogFast && f == stdout) { sLogDue = true; return 0; }
	return __real_fflush(f);
}
extern "C" void ctr_log_flush_now(void) { sLogDue = false; __real_fflush(stdout); }

// Closing. M43-M46 hung on "closing software": after the HOME menu's Close the game ran on and stalled somewhere in its
// last frame or its shutdown (the log showed no frame after the close and nothing of the shutdown). Now, the moment the
// system says close (ctr_window.cpp), ctr_quit_now stops drawing and sound, writes the log and leaves through _exit:
// libctru's own exit (APT close, services) without the game's teardown or C++ destructors. The watchdog thread forces the
// same exit if that has not happened 3 seconds later.
static volatile bool sQuitting = false;
static volatile u64 sQuitTick = 0;
extern "C" int ctr_gfx_quit_fast(void);
extern "C" void ctr_audio_shutdown(void);
extern "C" void ctr_log_flush_now(void);
extern "C" void ctr_quit_now(const char* why)
{
	static bool once = false;
	if (once) return;
	once = true;
	sQuitTick = svcGetSystemTick();
	sQuitting = true;
	printf("[3DS] closing (%s)\n", why);
	ctr_log_flush_now();
	const bool idle = ctr_gfx_quit_fast() != 0;
	ctr_audio_shutdown();
	printf("[3DS] closed%s\n", idle ? "" : " (GPU still busy)");
	ctr_log_flush_now();
	if (idle) gfxExit();
	_exit(0);
}

// set once at startup (the system accepts the core-1 share only once): 80 when the sound mixer goes to core 1
extern "C" { int gCtrCore1Limit = 0; }

// Runs on the system core. If the game stops drawing frames, or SELECT is held,
// it writes the recent event trace to watchdog.txt (own file, so it cannot be
// blocked by the game's log) and, for SELECT, ends the program.
static void dump_trace(const char* why, unsigned frame)
{
	FILE* f = stdout;                      // into pikmin_log.txt (watchdog.txt holds the screenshots)
	fprintf(f, "[watchdog] %s at frame %u, last steps:\n", why, frame);
	unsigned end = sRingIdx;
	for (unsigned k = 0; k < 64; k++) {
		unsigned i = (end + k) & 63u;
		if (sRing[i][0]) fprintf(f, "%s\n", sRing[i]);
	}
	ctr_log_flush_now();
}

static void watchdog_thread(void*)
{
	unsigned last = 0xFFFFFFFFu;
	int stalled = 0;
	unsigned beat = 0;
	for (;;) {
		svcSleepThread(250 * 1000 * 1000LL);
		if ((++beat & 3) == 0 && sLogDue) ctr_log_flush_now();   // the log, once a second
		if (sQuitting && svcGetSystemTick() - sQuitTick > (u64)SYSCLOCK_ARM11 * 3) {
			printf("[3DS] closing did not finish in 3 s: forced exit\n");
			ctr_log_flush_now();
			_exit(0);
		}
		// (no button handling here: SELECT is a normal game button; quit with HOME as usual)
		unsigned now = gCtrFrame;
		if (now == last) {
			if (++stalled == 16) // about 4 seconds without a new frame
				dump_trace("STALLED", now);
		} else {
			stalled = 0;
			last = now;
		}
	}
}
void ctr_dvd_attach(GcIso* iso);


static GcIso gIso;

static int has_iso_extension(const char* name)
{
	size_t n = strlen(name);
	if (n < 5) return 0;
	const char* e = name + n - 4;
	return e[0] == '.' && (e[1] | 32) == 'i' && (e[2] | 32) == 's' && (e[3] | 32) == 'o';
}

static int is_supported(const GcIso* iso)
{
	return (strcmp(iso->game_id, "GPIE01") == 0 && iso->revision == 1) ||
	       (strcmp(iso->game_id, "GPIP01") == 0 && iso->revision == 0);
}

static int open_disc(void)
{
	DIR* d = opendir(DISC_DIR);
	if (!d) {
		fprintf(stderr, "Cannot open %s\n  %s\n", DISC_DIR, strerror(errno));
		return 0;
	}
	struct dirent* e;
	while ((e = readdir(d)) != NULL) {
		char path[512];
		if (e->d_type == DT_DIR || !has_iso_extension(e->d_name)) continue;
		snprintf(path, sizeof(path), "%s/%s", DISC_DIR, e->d_name);
		if (gciso_open(&gIso, path) != 0) continue;
		if (is_supported(&gIso)) {
			closedir(d);
			return 1;
		}
		gciso_close(&gIso);
	}
	closedir(d);
	fprintf(stderr, "No supported disc image in %s\n", DISC_DIR);
	return 0;
}

static void wait_for_start(void)
{
	fprintf(stderr, "\nPress START to exit.\n");
	while (aptMainLoop()) {
		hidScanInput();
		if (hidKeysDown() & KEY_START) break;
		gspWaitForVBlank();
	}
}

extern "C" int ctr_cfg_int(const char* key, int def);
// If the game quits by itself, say how in the log (otherwise it just drops back to the Homebrew Launcher).
extern "C" void ctr_shot_reset_file(void);
extern "C" void ctr_mem_init_reserve(void);
extern "C" void ctr_mem_census(const char* why);
extern "C" void ctr_dspfirm_ensure(void);
extern "C" void ctr_splash_show(PrintConsole* con);
extern "C" const char kCtrCredit[];
static void on_abort(int)
{
	ctr_mem_census("abort");
	const struct mallinfo mi = mallinfo();
	printf("[3DS] abort() - the game stopped itself (heap in use %u KB, linear free %u KB)\n", (unsigned)(mi.uordblks >> 10),
	       (unsigned)(linearSpaceFree() >> 10));
	ctr_log_flush_now();
	CTR_TRACE("abort()");
}
static void on_terminate()
{
	printf("[3DS] C++ terminate (uncaught exception, e.g. out of memory)\n");
	ctr_log_flush_now();
	abort();
}
extern "C" void ctr_gfx_shutdown(void);
static void on_exit_log(void)
{
	printf("[3DS] exit() called\n");
	ctr_log_flush_now();
}

int main(int argc, char** argv)
{
	(void)argc;
	(void)argv;

	osSetSpeedupEnable(true); // New 3DS: 804 MHz
	ctr_enable_ftz();         // denormals are very slow on the ARM11 FPU
	gfxInitDefault();
	PrintConsole* con = consoleInit(GFX_BOTTOM, NULL);   // only for errors before the game starts (see ctr_splash.cpp)
	// the top screen is double-buffered (game picture); keep the bottom text screen single-buffered
	// so the log text does not flicker when the picture buffers are swapped
	gfxSetDoubleBuffering(GFX_BOTTOM, false);

	fprintf(stderr, "Pikmin 3DS - build M91 (GPU renderer + render thread)\n");
	fprintf(stderr, "memory: app %lu MB = heap %lu + linear %lu MB\n", (unsigned long)(gCtrRemaining >> 20),
	        (unsigned long)(__ctru_heap_size >> 20), (unsigned long)(__ctru_linear_heap_size >> 20));
	fprintf(stderr, "linear free: %lu KB\n", (unsigned long)(linearSpaceFree() / 1024));

	if (!open_disc()) {
		wait_for_start();
		gfxExit();
		return 1;
	}
	fprintf(stderr, "Disc: %s rev %d\n", gIso.game_id, gIso.revision);
	ctr_splash_show(con);   // title card + publisher card; the console stops drawing on the bottom screen

	// Everything the game prints goes to a log file on the SD card.
	chdir(DISC_DIR);
	// Core 1 (the system core): the app may use a share of it, and the system takes that setting only once. With fast
	// mode on, the sound mixer goes there (ctr_sdl.cpp) and needs the larger share; otherwise only the watchdog runs there.
	{
		// M46 asked for 80 and was refused (the share allowed depends on how the game was started): try smaller shares
		// down to the 30 the watchdog has always had
		const bool big = ctr_cfg_int("renderthread", 1) == 1 && ctr_cfg_int("audiocore", 1) == 1;
		static const int kTry[] = { 80, 70, 60, 55, 50, 45, 40, 35, 30 };
		for (int t : kTry) {
			if (!big && t != 30) continue;
			if (R_SUCCEEDED(APT_SetAppCpuTimeLimit(t))) { gCtrCore1Limit = t; break; }
		}
		if (gCtrCore1Limit) threadCreate(watchdog_thread, NULL, 16 * 1024, 0x18, 1, true);
	}
	freopen(DISC_DIR "/pikmin_log.txt", "w", stdout);
	sLogFast = gCtrCore1Limit != 0 && ctr_cfg_int("logflush", 0) != 1;   // (the watchdog thread writes it out)
	setvbuf(stdout, NULL, sLogFast ? _IOFBF : _IOLBF, sLogFast ? 32 * 1024 : 0);
	ctr_shot_reset_file();
	ctr_mem_init_reserve();
	signal(SIGABRT, on_abort);
	std::set_terminate(on_terminate);
	atexit(on_exit_log);

	ctr_dvd_attach(&gIso);

	fprintf(stderr, "Starting game...\n");
	printf("[3DS] startup (build M91 GPU renderer + render thread)\n");
	printf("[3DS] %s\n", kCtrCredit);
	printf("[3DS] core 1 share %d%%, log written %s\n", gCtrCore1Limit, sLogFast ? "once a second" : "line by line");
	printf("[mem] app memory %lu KB: heap %lu KB, linear %lu KB, linear free %lu KB\n", (unsigned long)(gCtrRemaining >> 10),
	       (unsigned long)(__ctru_heap_size >> 10), (unsigned long)(__ctru_linear_heap_size >> 10),
	       (unsigned long)(linearSpaceFree() >> 10));
	ctr_dspfirm_ensure(); // sound needs the DSP firmware file; make it if it is missing
	fflush(stdout);

	// The game's own tick profiler (update / render split of the game thread, printed every 2 s). Off again by default:
	// its report sorts every sample since boot and printed 35 lines, a hitch every 2 s (M45). gfx.txt tickstats=1.
	{
		if (ctr_cfg_int("tickstats", 0) == 1) setenv("PIKMIN_TICK_STATS", "1", 1);
	}
	pc_settings_init();
	gsys->Initialise();
	fprintf(stderr, "System up.\n");
	pc_settings_p2d_init();
	nodeMgr = new NodeMgr();
	fprintf(stderr, "Running game.\n");
	gsys->run(new PlugPikiApp());

	fprintf(stderr, "Game exited.\n");
	ctr_gfx_shutdown();   // the render thread ends before the screens and the GPU are shut down
	ctr_log_flush_now();
	wait_for_start();
	gciso_close(&gIso);
	gfxExit();
	return 0;
}

// M55: distance culling of small decoration (ctr_detail.h). Read once.
extern "C" float ctr_far_cull_dist2(int kind)
{
	static float sD2[2] = { -1.f, -1.f };
	if (kind < 0 || kind > 1) return 0.f;
	if (sD2[kind] < 0.f) {
		const bool on = ctr_cfg_int("farcull", 1) != 0;   // (M82: distances 550 / 750, were 650 / 850)
		const int d = kind == 0 ? ctr_cfg_int("farcull_small", 550) : ctr_cfg_int("farcull_plant", 750);
		sD2[kind] = (on && d > 0) ? (float)d * (float)d : 0.f;
		printf("[3DS] far decoration culling (%s): %s, %d units\n", kind == 0 ? "pebbles/grass" : "plants", on && d > 0 ? "on" : "off", d);
	}
	return sD2[kind];
}
