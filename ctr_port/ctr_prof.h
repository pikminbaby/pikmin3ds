// Tiny stopwatch used by the renderer's self-profile (printed into pikmin_log.txt).
#pragma once
#include <stdint.h>
#ifdef __3DS__
#include <3ds.h>
static inline uint64_t prof_now(void) { return svcGetSystemTick(); }
#define PROF_HZ 268111856.0
#else
#include <time.h>
static inline uint64_t prof_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
#define PROF_HZ 1.0e9
#endif
#define PROF_MS(t) ((double)(t) * 1000.0 / PROF_HZ)

// Flush-to-zero + default-NaN on the ARM11 VFP ("RunFast"): denormal numbers are
// very slow on this FPU, and a decaying value in game code can produce them.
static inline void ctr_enable_ftz(void)
{
#ifdef __3DS__
	unsigned f;
	__asm__ volatile("vmrs %0, fpscr" : "=r"(f));
	f |= (1u << 24) | (1u << 25);
	__asm__ volatile("vmsr fpscr, %0" : : "r"(f));
#endif
}

#include "ctr_phase.h"
