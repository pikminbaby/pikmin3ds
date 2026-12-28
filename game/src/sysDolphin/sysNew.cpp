#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX // libstdc++ on MinGW already defines it
#define NOMINMAX
#endif
#include <windows.h>
#undef ERROR
#undef near
#undef far
#undef small
#endif
#include "sysNew.h"

#include "DebugLog.h"
#include "MemStat.h"
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#ifndef _WIN32
#ifndef __3DS__
#include <sys/mman.h>
#endif
#endif

/**
 * @todo: Documentation
 * @note UNUSED Size: 00009C
 */
DEFINE_ERROR(4)

/**
 * @todo: Documentation
 * @note UNUSED Size: 0000F0
 */
DEFINE_PRINT("sysNew");

#if defined(PIKI_PC_PORT)
// Tracks allocations made through the PC operator new so delete can match
// them. The fixed bucket table and intrusive headers never allocate through
// operator new, avoiding recursion during boot and static initialisation.
//
// Why everything goes to the C heap: the game's AyuHeap arenas are reset by
// moving a cursor, which requires every allocation between resets to die at
// once. Native secondary threads (DVD worker, SDL audio, card worker) would
// allocate into whatever heap the main thread has active, and a concurrent
// reset would corrupt them. Until allocation carries per-thread heap
// context, routing global new into arenas is unsafe; game systems that need
// arena lifetimes go through System::alloc explicitly.
struct alignas(std::max_align_t) BootBlockHeader {
	u32 mMagic;
	u32 mPad;
	BootBlockHeader* mNext;
	size_t mSize;
	size_t mPad2;
};

static const u32 BOOT_MAGIC = 0x50694B31; // "PiK1"
static constexpr size_t kMapThreshold = 64u << 20;

#ifdef _WIN32
static void* map_zero_pages(size_t bytes) { return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
static void unmap_pages(void* p, size_t) { VirtualFree(p, 0, MEM_RELEASE); }
#elif defined(__3DS__)
static void* map_zero_pages(size_t bytes) { return std::calloc(1, bytes); }
static void unmap_pages(void* p, size_t) { std::free(p); }
#else
static void* map_zero_pages(size_t bytes)
{
	void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	return p == MAP_FAILED ? nullptr : p;
}
static void unmap_pages(void* p, size_t bytes) { munmap(p, bytes); }
#endif
static constexpr size_t BOOT_BUCKET_COUNT = 4096;

// Constructed on first use and never destroyed. A static std::mutex is torn
// down at exit, but static destructors in other translation units still free
// through piki_pc_free after that (the DVD map in dvd_stubs.cpp) and lock it.
// The first allocation can come from another file's static initialiser, so a
// namespace-scope object is not safe either.
static std::mutex& allocMutex()
{
	alignas(std::mutex) static unsigned char storage[sizeof(std::mutex)];
	static std::mutex& mutex = *new (storage) std::mutex;
	return mutex;
}

static BootBlockHeader* sBootBuckets[BOOT_BUCKET_COUNT] = {};
static size_t sLiveAllocations = 0;
static size_t sLiveBytes = 0;
static size_t sPeakAllocations = 0;
static size_t sPeakBytes = 0;
static size_t sTotalAllocations = 0;
static size_t sTotalFrees = 0;
static size_t sUnknownFrees = 0;
static bool sDumpRegistered = false;
// Where the bytes are, by block size. 810 MB across twelve thousand blocks is
// not a game object leak; it is a small number of very large ones, and the
// totals alone cannot say which.
static const size_t SIZE_CLASS_COUNT = 8;
static size_t sClassBytes[SIZE_CLASS_COUNT] = {};
static size_t sClassCount[SIZE_CLASS_COUNT] = {};
static size_t sLargestBlock = 0;

static size_t sizeClassOf(size_t bytes)
{
    if (bytes < 1024) return 0;
    if (bytes < 16 * 1024) return 1;
    if (bytes < 64 * 1024) return 2;
    if (bytes < 256 * 1024) return 3;
    if (bytes < 1024 * 1024) return 4;
    if (bytes < 8 * 1024 * 1024) return 5;
    if (bytes < 64 * 1024 * 1024) return 6;
    return 7;
}

static size_t allocationBucket(const void* ptr)
{
	uintptr_t value = reinterpret_cast<uintptr_t>(ptr);
	value >>= 4;
	value ^= value >> 17;
	return value & (BOOT_BUCKET_COUNT - 1);
}

void piki_pc_dump_alloc_stats(void)
{
	std::lock_guard<std::mutex> lock(allocMutex());
	static const char* kClassNames[SIZE_CLASS_COUNT] = {
		"<1K", "1K-16K", "16K-64K", "64K-256K", "256K-1M", "1M-8M", "8M-64M", ">64M"
	};
	fprintf(stderr, "[PC Alloc] largest single block %zu bytes\n", sLargestBlock);
	for (size_t i = 0; i < SIZE_CLASS_COUNT; ++i) {
		if (sClassCount[i] == 0) continue;
		fprintf(stderr, "[PC Alloc]   %-8s %zu live, %zu MB\n",
		        kClassNames[i], sClassCount[i], sClassBytes[i] >> 20);
	}
	fprintf(stderr,
	        "[PC Alloc] live=%zu bytes=%zu peak=%zu/%zu total=%zu frees=%zu unknown-frees=%zu\n",
	        sLiveAllocations, sLiveBytes, sPeakAllocations, sPeakBytes,
	        sTotalAllocations, sTotalFrees, sUnknownFrees);
}

#if defined(__3DS__)
extern "C" void piki_pc_live(size_t* blocks, size_t* bytes)
{
	std::lock_guard<std::mutex> lock(allocMutex());
	*blocks = sLiveAllocations;
	*bytes  = sLiveBytes;
}
#endif

void* piki_pc_alloc(size_t size)
{
	if (size == 0) {
		size = 1;
	}
	if (size & 0x3) {
		if (size > std::numeric_limits<size_t>::max() - 3) {
			throw std::bad_alloc();
		}
		size = (size + 3) & ~static_cast<size_t>(0x3);
	}
	if (size > std::numeric_limits<size_t>::max() - sizeof(BootBlockHeader)) {
		throw std::bad_alloc();
	}

	// Zeroed memory is part of the contract (the console heaps zeroed every
	// block). For big blocks calloc keeps it without touching the pages: a
	// fresh mapping is already zero and stays non-resident until written.
	// memset here made the unused 253 MB "ovl" and 245 MB "app" heap buffers
	// resident on Android (500 MB of PSS for nothing).
	// scudo (Android's malloc) still touches huge calloc blocks, so those go
	// to mmap directly: the kernel hands out zero pages lazily. The header
	// remembers the mapping so piki_pc_free can munmap it.
	const bool bigBlock = size >= (256u << 10);
	const bool mapped = size >= kMapThreshold;
	const size_t mappedBytes = mapped ? ((sizeof(BootBlockHeader) + size + 4095) & ~size_t(4095)) : 0;
	void* raw = nullptr;
	if (mapped) {
		raw = map_zero_pages(mappedBytes);
	} else {
		raw = bigBlock ? std::calloc(1, sizeof(BootBlockHeader) + size)
		               : std::malloc(sizeof(BootBlockHeader) + size);
	}
	if (!raw) {
		ERROR("allocation of %zu bytes failed", size);
		throw std::bad_alloc();
	}

	BootBlockHeader* header = static_cast<BootBlockHeader*>(raw);
	header->mMagic          = BOOT_MAGIC;
	header->mNext           = nullptr;
	header->mSize           = size;
	header->mPad2           = mappedBytes; // non-zero: whole block is one mapping
	header->mPad            = 0;           // 3DS: section tag, see ctr_game_new_array

	void* result = header + 1;
	{
		std::lock_guard<std::mutex> lock(allocMutex());
		const size_t bucket = allocationBucket(result);
		header->mNext = sBootBuckets[bucket];
		sBootBuckets[bucket] = header;
		sLiveAllocations++;
		sLiveBytes += size;
		{
			const size_t cls = sizeClassOf(size);
			sClassBytes[cls] += size;
			sClassCount[cls]++;
			if (size > sLargestBlock) sLargestBlock = size;
			// Fase 7: name the big ones as they happen so the log around them
			// says what was loading. Reported once per size class step.
			// getenv here, not once: the first big blocks predate env.txt.
			if (size >= (4u << 20) && getenv("PIKMIN_ALLOC_TRACE")) {
				fprintf(stderr, "[PC Alloc] big block %zu MB (live now %zu MB in %zu blocks)\n",
				        size >> 20, (sLiveBytes) >> 20, sLiveAllocations);
			}
		}
		sTotalAllocations++;
		if (sLiveAllocations > sPeakAllocations) sPeakAllocations = sLiveAllocations;
		if (sLiveBytes > sPeakBytes) sPeakBytes = sLiveBytes;
		if (!sDumpRegistered) {
			std::atexit(piki_pc_dump_alloc_stats);
			sDumpRegistered = true;
		}
	}
	if (!bigBlock) std::memset(result, 0, size);
	return result;
}

void piki_pc_free(void* ptr)
{
	if (!ptr) {
		return;
	}

	std::lock_guard<std::mutex> lock(allocMutex());
	const size_t bucket = allocationBucket(ptr);
	for (BootBlockHeader** link = &sBootBuckets[bucket]; *link; link = &(*link)->mNext) {
		BootBlockHeader* header = *link;
		if (header->mMagic == BOOT_MAGIC && header + 1 == ptr) {
			*link = header->mNext;
			header->mMagic = 0;
			sLiveAllocations--;
			sLiveBytes -= header->mSize;
			{
				const size_t cls = sizeClassOf(header->mSize);
				sClassBytes[cls] -= header->mSize;
				sClassCount[cls]--;
			}
			sTotalFrees++;
			if (header->mPad2) unmap_pages(header, header->mPad2);
			else std::free(header);
			return;
		}
	}
	sUnknownFrees++;
}

void* operator new(size_t size)
{
	return piki_pc_alloc(size);
}

#if defined(__3DS__)
// ---------------------------------------------------------------------------------------------------------------------
// Game arrays live as long as the console heap they were made in.
//
// On the console every `new` of the game came out of whichever heap was active (the section's "app" heap, the "teki"
// heap, the "movie" heap, ...) and a heap reset took all of it back at once: that is how a day's map, enemies, models
// and cutscenes went away at the end of the day. Here every `new` is a C-heap block that nothing ever gave back, so
// each day and each cutscene left its memory behind until the heap ran out (the freeze after the first day).
//
// The game's own `new[]` (the build renames the game objects' operator new[] to this function) now remembers which
// heap was active, and when the game resets or re-creates that heap the blocks go with it, as on the console. Only:
//   - the main thread (other threads were never tied to the game's heaps),
//   - arrays (std containers never use new[], so the port's lists and caches can never be caught by this),
//   - and never the persistent "sys" heap.
// The memory is not handed back at the reset itself: the console left a reset heap's bytes in place until something new
// was allocated there, and the game may still look at them until then (see the deferred lists below).
extern "C" int ctr_is_main_thread(void);   // ctr_mem.cpp
extern "C" unsigned ctr_ms(void);          // ctr_mem.cpp
static int sUntagDepth = 0;
void piki_pc_untagged_push(void) { ++sUntagDepth; }
void piki_pc_untagged_pop(void) { --sUntagDepth; }
static const u32 kTagOn = 0x80000000u;
extern "C" int ctr_cfg_int(const char* key, int def);   // ctr_gfx.cpp (sdmc:/pikmin/gfx.txt)
static inline u32 gameTag(void)
{
	static int sEnabled = -1;   // gfx.txt "memreclaim=0" switches this off (the M40 behaviour: nothing given back)
	if (sUntagDepth > 0 || !gsys || !ctr_is_main_thread()) return 0;
	if (sEnabled < 0) sEnabled = ctr_cfg_int("memreclaim", 1) ? 1 : 0;
	if (!sEnabled) return 0;
	const int idx = gsys->mActiveHeapIdx;
	if (idx <= SYSHEAP_Sys || idx >= SYSHEAP_COUNT) return 0;
	const u32 side = static_cast<u32>(gsys->mHeaps[idx].mAllocType) & 3u;
	if (side != AYU_STACK_GROW_UP && side != AYU_STACK_GROW_DOWN) return 0;
	return kTagOn | (static_cast<u32>(idx) << 8) | side;
}


// Blocks of reset heaps, kept per heap side and linked through the header (the bytes behind it stay as they were).
// On the console a reset heap's old contents stayed in place until that heap handed out memory again, and the game can
// still look at them until then: so they are freed when the game next allocates in the same heap side, when the heap
// is re-created, or right away if memory runs out.
static std::mutex& deferMutex()
{
	alignas(std::mutex) static unsigned char storage[sizeof(std::mutex)];
	static std::mutex& mutex = *new (storage) std::mutex;
	return mutex;
}
enum { DEFER_LISTS = SYSHEAP_COUNT * 2 };
static BootBlockHeader* sDeferHead[DEFER_LISTS];
static BootBlockHeader* sDeferTail[DEFER_LISTS];
static size_t sDeferBytes = 0;
static unsigned sDeferCount = 0;
static inline int deferList(int heapIdx, u32 side) { return heapIdx * 2 + (side == AYU_STACK_GROW_DOWN ? 1 : 0); }

// frees the blocks of one list (list < 0: all lists, only blocks reset at least minAgeMs ago); returns the bytes
static size_t flushDeferred(int list, unsigned minAgeMs)
{
	BootBlockHeader* out = nullptr;
	size_t bytes = 0;
	{
		std::lock_guard<std::mutex> lock(deferMutex());
		const unsigned now = ctr_ms();
		for (int l = (list < 0 ? 0 : list); l < (list < 0 ? DEFER_LISTS : list + 1); ++l) {
			while (sDeferHead[l] && (list >= 0 || now - sDeferHead[l]->mPad >= minAgeMs)) {
				BootBlockHeader* h = sDeferHead[l];
				sDeferHead[l] = h->mNext;
				if (!sDeferHead[l]) sDeferTail[l] = nullptr;
				sDeferBytes -= h->mSize;
				--sDeferCount;
				bytes += h->mSize;
				h->mNext = out;
				out = h;
			}
		}
	}
	while (out) {
		BootBlockHeader* h = out;
		out = h->mNext;
		std::free(h);
	}
	return bytes;
}

// memory ran out (ctr_mem.cpp): give back everything already reset, except the last moment's
extern "C" size_t ctr_game_flush_deferred(unsigned minAgeMs) { return flushDeferred(-1, minAgeMs); }

static bool sAnyDeferred = false;
extern "C" void* ctr_game_new_array(size_t size)
{
	const u32 tag = gameTag();
	if (tag && sAnyDeferred) {
		// the game allocates in this heap side again: what was reset there is overwritten now on the console
		const int l = deferList(static_cast<int>((tag >> 8) & 0xFF), tag & 3u);
		if (sDeferHead[l]) flushDeferred(l, 0);
	}
	void* p = piki_pc_alloc(size);
	if (tag) (static_cast<BootBlockHeader*>(p) - 1)->mPad = tag;
	return p;
}

static size_t countTagged(int heapIdx, u32 sides)
{
	size_t n = 0;
	std::lock_guard<std::mutex> lock(allocMutex());
	for (size_t b = 0; b < BOOT_BUCKET_COUNT; ++b)
		for (BootBlockHeader* h = sBootBuckets[b]; h; h = h->mNext)
			if ((h->mPad & kTagOn) && static_cast<int>((h->mPad >> 8) & 0xFF) == heapIdx && (h->mPad & sides)) ++n;
	return n;
}

static void releaseTagged(int heapIdx, u32 sides, const char* why)
{
	size_t n = 0, bytes = 0;
	const unsigned now = ctr_ms();
	{
		std::lock_guard<std::mutex> lock(allocMutex());
		std::lock_guard<std::mutex> lock2(deferMutex());
		for (size_t b = 0; b < BOOT_BUCKET_COUNT; ++b) {
			for (BootBlockHeader** link = &sBootBuckets[b]; *link;) {
				BootBlockHeader* h = *link;
				if (h->mMagic == BOOT_MAGIC && (h->mPad & kTagOn) && static_cast<int>((h->mPad >> 8) & 0xFF) == heapIdx && (h->mPad & sides)) {
					*link      = h->mNext;
					h->mMagic  = 0;
					sLiveAllocations--;
					sLiveBytes -= h->mSize;
					const size_t cls = sizeClassOf(h->mSize);
					sClassBytes[cls] -= h->mSize;
					sClassCount[cls]--;
					sTotalFrees++;
					++n;
					bytes += h->mSize;
					const int l = deferList(heapIdx, h->mPad & 3u);
					h->mPad  = now;
					h->mNext = nullptr;
					if (sDeferTail[l]) sDeferTail[l]->mNext = h; else sDeferHead[l] = h;
					sDeferTail[l] = h;
					sDeferBytes += h->mSize;
					++sDeferCount;
					sAnyDeferred = true;
				} else {
					link = &h->mNext;
				}
			}
		}
	}
	static int logged = 0;
	if (n && logged < 40) {
		++logged;
		printf("[mem] %s heap %d: %u game blocks (%u KB) handed back\n", why, heapIdx, (unsigned)n, (unsigned)(bytes >> 10));
	}
}

// StdSystem::resetHeap: the given side(s) of that heap were reset
void piki_pc_heap_reset(int heapIdx, int sides)
{
	if (heapIdx <= SYSHEAP_Sys || heapIdx >= SYSHEAP_COUNT) return;
	releaseTagged(heapIdx, static_cast<u32>(sides) & 3u, "reset");
}

// AyuHeap::init on one of the system heaps: the heap is being re-created, everything that was made in it is dead
void piki_pc_heap_recreated(int heapIdx)
{
	if (heapIdx <= SYSHEAP_Sys || heapIdx >= SYSHEAP_COUNT || !gsys) return;
	if (countTagged(heapIdx, 3u)) {
		gsys->invalidateObjsForHeap(heapIdx);   // the model registry must not hand out what is about to go
		releaseTagged(heapIdx, 3u, "re-created");
	}
}

extern "C" void piki_pc_deferred(size_t* blocks, size_t* bytes)
{
	std::lock_guard<std::mutex> lock(deferMutex());
	*blocks = sDeferCount;
	*bytes  = sDeferBytes;
}

u8* ctr_heap_buffer(int heapIdx, int size)
{
	static u8* sBuffers[16];
	if (heapIdx < 0 || heapIdx >= 16) return new u8[size];
	delete[] sBuffers[heapIdx];   // the game is re-creating this heap: nothing can still be using the old one
	sBuffers[heapIdx] = nullptr;
	sBuffers[heapIdx] = new u8[size];
	return sBuffers[heapIdx];
}
#endif

void* operator new[](size_t size)
{
	return piki_pc_alloc(size);
}

void operator delete(void* ptr) noexcept
{
	piki_pc_free(ptr);
}

void operator delete[](void* ptr) noexcept
{
	piki_pc_free(ptr);
}

void operator delete(void* ptr, size_t) noexcept
{
	piki_pc_free(ptr);
}

void operator delete[](void* ptr, size_t) noexcept
{
	piki_pc_free(ptr);
}
#endif

/**
 * @todo: Documentation
 */
void* System::alloc(size_t size)
{
	void* result = nullptr;
	System* system = gsys;
	if (!system) {
		fprintf(stderr, "[PC Port Fatal] System::alloc(%zu) called without an active System instance\n", size);
		abort();
	}
	if (size & 0x3) {
		size = (size + 3) & ~0x3;
	}

	if (system->mActiveHeapIdx >= 0) {
		AyuHeap* heap = &system->mHeaps[system->mActiveHeapIdx];
		if (size == 0) {
			PRINT("trying to allocate %d bytes on heap\n", 0);
		}
		result = heap->push(size);
		if (!result) {
			ERROR("new[] %d failed in heap '%s'", size, heap->mName);
		}

		if (size == 0 || system->mForcePrint) {
			bool print             = system->mTogglePrint;
			system->mTogglePrint = TRUE;
			system->mTogglePrint = print;
		}

		MemInfo* info = system->mCurrMemInfo;
		while (info) {
			info->mMemorySize += size;
			info = static_cast<MemInfo*>(info->mParent);
		}

		if ((u32)(uintptr_t)result & 0x3) {
			ERROR("acquired memory not long aligned %08x!!\n", (u32)(uintptr_t)result);
		}

		u32* resPtr = (u32*)result;
		int length  = size / 4;
		for (int i = 0; i < length; i++) {
			resPtr[i] = 0;
		}
	} else {
#if defined(WIN32)
		// The DLL uses `GlobalAlloc` here and has an ERROR if that fails.  This branch of code is probably DLL exclusive,
		// since the GCN can't just ask WinAPI for unlimited memory.  We'll see once JPN Demo version matching begins.
		if (!result) {
			ERROR("new[] %d failed", size);
		}
#else
		ERROR("no heap specified\n");
#endif
	}

	return result;
}

/**
 * @todo: Documentation
 * @note UNUSED Size: 000044 (Matching by size)
 */
#if defined(PIKI_PC_PORT)
void* operator new(size_t size, PikiAlignment requestedAlignment)
#else
void* operator new(size_t size, int requestedAlignment)
#endif
{
	int alignment =
#if defined(PIKI_PC_PORT)
	    requestedAlignment.value;
#else
	    requestedAlignment;
#endif
	uintptr_t alloc  = reinterpret_cast<uintptr_t>(System::alloc(size + alignment));
	uintptr_t result = (alloc + (alignment - 1)) & ~static_cast<uintptr_t>(alignment - 1);
	return (void*)result;
}

/**
 * @todo: Documentation
 */
#if defined(PIKI_PC_PORT)
void* operator new[](size_t size, PikiAlignment requestedAlignment)
#else
void* operator new[](size_t size, int requestedAlignment)
#endif
{
	int alignment =
#if defined(PIKI_PC_PORT)
	    requestedAlignment.value;
#else
	    requestedAlignment;
#endif
	uintptr_t alloc  = reinterpret_cast<uintptr_t>(System::alloc(size + alignment));
	uintptr_t result = (alloc + (alignment - 1)) & ~static_cast<uintptr_t>(alignment - 1);
	return (void*)result;
}

/**
 * @todo: Documentation
 */
void dummy_delete(void*)
{
}

/**
 * @todo: Documentation
 */
void dummy_delete_arr(void*)
{
}
