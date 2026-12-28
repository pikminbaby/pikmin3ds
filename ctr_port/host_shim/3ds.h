// Host-only stand-in for <3ds.h> so 3DS code can be compile/link-tested on a PC.
#pragma once
#include <stdint.h>
#include <time.h>
typedef uint64_t u64; typedef uint32_t u32; typedef uint16_t u16; typedef uint8_t u8;
#define SYSCLOCK_ARM11 268111856ull
static inline u64 osGetTime(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static inline u64 svcGetSystemTick(void) { return osGetTime() * (SYSCLOCK_ARM11 / 1000); }
#define BIT(n) (1u<<(n))
enum { KEY_A=BIT(0),KEY_B=BIT(1),KEY_SELECT=BIT(2),KEY_START=BIT(3),KEY_DRIGHT=BIT(4),KEY_DLEFT=BIT(5),KEY_DUP=BIT(6),KEY_DDOWN=BIT(7),KEY_R=BIT(8),KEY_L=BIT(9),KEY_X=BIT(10),KEY_Y=BIT(11),KEY_ZL=BIT(14),KEY_ZR=BIT(15) };
typedef struct { int16_t dx, dy; } circlePosition;
static inline void hidScanInput(void) {}
static inline u32 hidKeysHeld(void) { return 0; }
static inline u32 hidKeysDown(void) { return 0; }
static inline void hidCircleRead(circlePosition* p) { p->dx = p->dy = 0; }
static inline void irrstScanInput(void) {}
static inline void irrstCstickRead(circlePosition* p) { p->dx = p->dy = 0; }
static inline int aptMainLoop(void) { return 1; }
static inline void gfxFlushBuffers(void) {}
static inline void gfxSwapBuffers(void) {}
static inline void gspWaitForVBlank(void) {}
static inline void osSetSpeedupEnable(int) {}
static inline void gfxInitDefault(void) {}
static inline void gfxExit(void) {}
#define GFX_BOTTOM 1
static inline void consoleInit(int, void*) {}
static inline u32 linearSpaceFree(void) { return 0; }
#define KEY_SELECT_ KEY_SELECT

enum { GFX_TOP = 0, GFX_LEFT = 0 };
inline unsigned char* gfxGetFramebuffer(int, int, unsigned short*, unsigned short*) { static unsigned char buf[400*240*3]; return buf; }
