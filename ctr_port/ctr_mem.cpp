// Memory safety net for the 3DS.
//
// The app memory is split between the regular heap (malloc/new) and linear memory (GPU data). The split is fixed
// at start-up, so if the game ever needs more regular heap than it got, malloc would fail and the game would quit.
// These wrappers (linked with -Wl,--wrap=malloc,...) fall back to linear memory instead, and log it.
#include <3ds.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
extern u32 __ctru_linear_heap;
extern u32 __ctru_linear_heap_size;
void* __real_malloc(size_t n);
void __real_free(void* p);
void* __real_calloc(size_t a, size_t b);
void* __real_realloc(void* p, size_t n);
void* __real_memalign(size_t al, size_t n);

size_t gCtrLinOverflowBytes = 0;
unsigned gCtrLinOverflowCount = 0;

// libctru's linear allocator keeps its bookkeeping in malloc'd nodes. If one of those mallocs overflowed into the linear
// allocator again, it would re-enter itself and corrupt its own lists (that crashed the game when a level loaded).
// So while any linear* call runs, malloc never falls back.
void* __real_linearAlloc(size_t size);
void* __real_linearMemAlign(size_t size, size_t alignment);
void* __real_linearRealloc(void* mem, size_t size);
void __real_linearFree(void* mem);
u32 __real_linearSpaceFree(void);
}

static volatile int sInLinear = 0;

// libctru's linear allocator has no lock of its own. With the render thread (gfx.txt renderthread=1) the game's thread
// makes textures while the worker frees them, so from then on every linear* call takes this lock. Recursive: the
// allocator's own mallocs can come back here (see lin_alloc). Off (the default) nothing changes.
static volatile bool sLinThreaded = false;
static RecursiveLock sLinRLock;
extern "C" void ctr_mem_set_threaded(int on)
{
	if (on && !sLinThreaded) { RecursiveLock_Init(&sLinRLock); sLinThreaded = true; }
}
struct LinGuard {
	bool locked;
	LinGuard() : locked(sLinThreaded) { if (locked) RecursiveLock_Lock(&sLinRLock); }
	~LinGuard() { if (locked) RecursiveLock_Unlock(&sLinRLock); }
};

extern "C" size_t ctr_game_flush_deferred(unsigned minAgeMs);   // sysNew.cpp
extern "C" int ctr_is_main_thread(void) { return threadGetCurrent() == NULL; }
extern "C" unsigned ctr_ms(void) { return (unsigned)osGetTime(); }
// The heap is full: first give back the game's memory of heaps it has already reset (normally handed back a second
// after the reset). Returns true if anything was freed, so the allocation is worth retrying.
static volatile int sInFlush = 0;
static bool reclaim_for(size_t n)
{
	(void)n;
	if (sInFlush || sInLinear) return false;
	++sInFlush;
	const size_t got = ctr_game_flush_deferred(100);
	--sInFlush;
	return got != 0;
}
static void* sHeapReserve = NULL;     // 1 MB of regular heap given back the first time the heap fills up

extern "C" {
void* __wrap_linearAlloc(size_t size) { LinGuard g; ++sInLinear; void* p = __real_linearAlloc(size); --sInLinear; return p; }
void* __wrap_linearMemAlign(size_t size, size_t al) { LinGuard g; ++sInLinear; void* p = __real_linearMemAlign(size, al); --sInLinear; return p; }
void* __wrap_linearRealloc(void* mem, size_t size) { LinGuard g; ++sInLinear; void* p = __real_linearRealloc(mem, size); --sInLinear; return p; }
void __wrap_linearFree(void* mem) { LinGuard g; ++sInLinear; __real_linearFree(mem); --sInLinear; }
u32 __wrap_linearSpaceFree(void) { LinGuard g; return __real_linearSpaceFree(); }   // walks the allocator's lists
void ctr_mem_init_reserve(void) { if (!sHeapReserve) sHeapReserve = __real_malloc(1u << 20); }
}


// ---- memory census: every live block >= 64 KB (size + caller), dumped to the log when memory runs out ----
namespace {
struct Big { void* p; unsigned size; void* ra; };
enum { BIG_MAX = 1024, BIG_MIN = 64 * 1024 };
Big sBig[BIG_MAX];
int sBigN = 0;
LightLock sBigLock;
bool sBigLockInit = false;
inline void big_lock() { if (!sBigLockInit) { LightLock_Init(&sBigLock); sBigLockInit = true; } LightLock_Lock(&sBigLock); }
void big_add(void* p, size_t n, void* ra)
{
	if (!p || n < BIG_MIN) return;
	big_lock();
	if (sBigN < BIG_MAX) { sBig[sBigN].p = p; sBig[sBigN].size = (unsigned)n; sBig[sBigN].ra = ra; ++sBigN; }
	LightLock_Unlock(&sBigLock);
}
void big_del(void* p)
{
	if (!p || !sBigN) return;
	big_lock();
	for (int i = sBigN - 1; i >= 0; --i)
		if (sBig[i].p == p) { sBig[i] = sBig[--sBigN]; break; }
	LightLock_Unlock(&sBigLock);
}
} // namespace

extern "C" void ctr_mem_census(const char* why)
{
	static int dumps = 0;
	if (dumps >= 3) return;
	++dumps;
	big_lock();
	static Big tmp[BIG_MAX];
	const int n = sBigN;
	memcpy(tmp, sBig, sizeof(Big) * (size_t)n);
	LightLock_Unlock(&sBigLock);
	for (int i = 1; i < n; ++i) { Big t = tmp[i]; int j = i - 1; while (j >= 0 && tmp[j].size < t.size) { tmp[j + 1] = tmp[j]; --j; } tmp[j + 1] = t; }
	unsigned long total = 0;
	for (int i = 0; i < n; ++i) total += tmp[i].size;
	const struct mallinfo mi = mallinfo();
	printf("[census] %s: heap in use %u KB, big blocks %d = %lu KB, small blocks %ld KB, linear free %u KB\n", why, (unsigned)(mi.uordblks >> 10), n,
	       total >> 10, ((long)mi.uordblks - (long)total) >> 10, (unsigned)(linearSpaceFree() >> 10));
	for (int i = 0; i < n && i < 60; ++i) printf("[census]   %8u KB  %p  caller %p\n", tmp[i].size >> 10, tmp[i].p, tmp[i].ra);
	fflush(stdout);
}

// One line for the log at every loading screen: lets a log show whether memory slowly runs out over the days.
extern "C" void piki_pc_live(size_t* blocks, size_t* bytes);       // sysNew.cpp
extern "C" void piki_pc_deferred(size_t* blocks, size_t* bytes);   // sysNew.cpp
extern "C" void ctr_mem_report(const char* where)
{
	const struct mallinfo mi = mallinfo();
	size_t blocks = 0, bytes = 0, dblocks = 0, dbytes = 0;
	piki_pc_live(&blocks, &bytes);
	piki_pc_deferred(&dblocks, &dbytes);
	printf("[mem] %s: heap in use %u KB, linear free %u KB, spilled into linear %u KB (%u blocks), game objects %u = %u KB, being handed back %u KB\n",
	       where, (unsigned)(mi.uordblks >> 10), (unsigned)(linearSpaceFree() >> 10), (unsigned)(gCtrLinOverflowBytes >> 10),
	       gCtrLinOverflowCount, (unsigned)blocks, (unsigned)(bytes >> 10), (unsigned)(dbytes >> 10));
	fflush(stdout);
}

// Rough bytes still allocatable: unclaimed heap, free blocks inside the
// claimed heap, and free linear memory (where malloc overflows to).
extern "C" u32 __ctru_heap_size;
extern "C" size_t ctr_mem_free_bytes(void)
{
	const struct mallinfo mi = mallinfo();
	size_t heap = (size_t)mi.fordblks;
	if ((size_t)mi.arena < (size_t)__ctru_heap_size) heap += (size_t)__ctru_heap_size - (size_t)mi.arena;
	return heap + (size_t)linearSpaceFree();
}

// the same without linear memory: what the regular heap alone can still give
extern "C" size_t ctr_mem_heap_free_bytes(void)
{
	const struct mallinfo mi = mallinfo();
	size_t heap = (size_t)mi.fordblks;
	if ((size_t)mi.arena < (size_t)__ctru_heap_size) heap += (size_t)__ctru_heap_size - (size_t)mi.arena;
	return heap;
}

static LightLock sLinLock;
static bool sLinLockInit = false;

static inline bool is_linear(const void* p)
{
	const u32 a = (u32)p;
	return a >= __ctru_linear_heap && a < __ctru_linear_heap + __ctru_linear_heap_size;
}

static void* lin_alloc(size_t n, size_t align)
{
	LinGuard guard;                                // (render thread: only this thread can be inside the allocator now)
	if (sInLinear) return NULL;                    // never re-enter the linear allocator
	if (sHeapReserve) { __real_free(sHeapReserve); sHeapReserve = NULL; }   // headroom for small blocks and the allocator's own nodes
	if (!sLinLockInit) { LightLock_Init(&sLinLock); sLinLockInit = true; }
	LightLock_Lock(&sLinLock);
	++sInLinear;
	void* p = __real_linearMemAlign(n, align < 0x80 ? 0x80 : align);
	--sInLinear;
	if (p) { gCtrLinOverflowBytes += linearGetSize(p); ++gCtrLinOverflowCount; }
	LightLock_Unlock(&sLinLock);
	static bool censused = false;
	if (!censused) { censused = true; ctr_mem_census("regular heap full"); }
	static unsigned logged = 0;
	if (logged < 8) {
		++logged;
		const struct mallinfo mi = mallinfo();
		if (p) printf("[mem] regular heap full (%u KB in use): %u bytes taken from linear memory instead\n", (unsigned)(mi.uordblks >> 10), (unsigned)n);
		else printf("[mem] OUT OF MEMORY: %u bytes (heap in use %u KB, linear free %u KB)\n", (unsigned)n, (unsigned)(mi.uordblks >> 10),
		            (unsigned)(linearSpaceFree() >> 10));
		fflush(stdout);
	}
	return p;
}

static void lin_free(void* p)
{
	LinGuard guard;
	LightLock_Lock(&sLinLock);
	gCtrLinOverflowBytes -= linearGetSize(p);
	++sInLinear;
	__real_linearFree(p);
	--sInLinear;
	LightLock_Unlock(&sLinLock);
}

extern "C" {

void* __wrap_malloc(size_t n)
{
	void* p = __real_malloc(n);
	if (!p && n && reclaim_for(n)) p = __real_malloc(n);
	if (!p && n) p = lin_alloc(n, 0);
	if (n >= BIG_MIN) big_add(p, n, __builtin_return_address(0));
	return p;
}

void __wrap_free(void* p)
{
	if (!p) return;
	big_del(p);
	if (is_linear(p)) lin_free(p);
	else __real_free(p);
}

void* __wrap_calloc(size_t a, size_t b)
{
	void* p = __real_calloc(a, b);
	if (!p && a && b && b <= 0xFFFFFFFFu / a && reclaim_for(a * b)) p = __real_calloc(a, b);
	if (!p && a && b && b <= 0xFFFFFFFFu / a) {
		p = lin_alloc(a * b, 0);
		if (p) memset(p, 0, a * b);
	}
	if (a && b && a * b >= BIG_MIN) big_add(p, a * b, __builtin_return_address(0));
	return p;
}

static void* realloc_impl(void* p, size_t n);
void* __wrap_realloc(void* p, size_t n)
{
	big_del(p);
	void* q = realloc_impl(p, n);
	if (q && n >= BIG_MIN) big_add(q, n, __builtin_return_address(0));
	return q;
}
static void* realloc_impl(void* p, size_t n)
{
	if (!p) return __wrap_malloc(n);
	if (!n) { __wrap_free(p); return NULL; }
	if (is_linear(p)) {
		LinGuard guard;
		const size_t old = linearGetSize(p);
		if (n <= old) return p;
		void* q = __wrap_malloc(n);
		if (!q) return NULL;
		memcpy(q, p, old);
		lin_free(p);
		return q;
	}
	void* q = __real_realloc(p, n);
	if (!q && reclaim_for(n)) q = __real_realloc(p, n);
	if (!q) {
		q = lin_alloc(n, 0);
		if (q) {
			const size_t old = malloc_usable_size(p);
			memcpy(q, p, old < n ? old : n);
			__real_free(p);
		}
	}
	return q;
}

void* __wrap_memalign(size_t al, size_t n)
{
	void* p = __real_memalign(al, n);
	if (!p && n && reclaim_for(n)) p = __real_memalign(al, n);
	if (!p && n) p = lin_alloc(n, al);
	if (n >= BIG_MIN) big_add(p, n, __builtin_return_address(0));
	return p;
}

} // extern "C"
