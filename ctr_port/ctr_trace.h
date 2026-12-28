// Tiny event trace for hang hunting on the 3DS. The last 64 events are written
// to sdmc:/pikmin/watchdog.txt if the game stalls or SELECT is held.
#pragma once
#ifdef __3DS__
#ifdef __cplusplus
extern "C" {
#endif
void ctr_trace(const char* fmt, ...);
extern volatile unsigned gCtrFrame;
#ifdef __cplusplus
}
#endif
#define CTR_TRACE(...) ctr_trace(__VA_ARGS__)
#else
#define CTR_TRACE(...) ((void)0)
#endif
