/*
 * Copyright (C)2005-2016 Haxe Foundation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#include "hl.h"
#include "hlprof.h"
#include "gc_inline.h"
// Diagnostics (census, dumps, measurement, verification, logs) and setup, which run seldom or only when asked for: built
// for size, and kept out of the collector's hot code. An executable compiled ahead of time carries all of them.
#if defined(HL_GCC) || defined(HL_CLANG)
#	define GC_COLD __attribute__((cold))
#else
#	define GC_COLD
#endif
#include <limits.h>
#if defined(__GLIBC__)
#	include <malloc.h>
#elif defined(__APPLE__)
#	include <malloc/malloc.h>
#elif defined(HL_WIN)
#	include <malloc.h>
#endif
#if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
extern char **environ;
#endif
static bool gc_env_has_hl = true;
GC_COLD static void gc_env_scan( void ) {
#if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
	bool found = false;
	if( environ ) {
		for( char **e = environ; *e; e++ ) {
			if( (*e)[0] == 'H' && (*e)[1] == 'L' && (*e)[2] == '_' ) {
				found = true;
				break;
			}
		}
	}
	gc_env_has_hl = found;
#else
	gc_env_has_hl = true;
#endif
}
static inline const char *gc_getenv( const char *name ) {
	return gc_env_has_hl ? getenv(name) : NULL;
}
HL_API double hl_sys_time( void );
#ifdef HL_WIN
#	undef _GUID
#	include <windows.h>
#	include <intrin.h>
#else
#	include <errno.h>
#	include <sys/types.h>
#	include <sys/mman.h>
#	include <sched.h>
#	include <time.h>
#	include <unistd.h>
#endif
#include "gc_sync.h"

#if defined(HL_ANDROID)
#	include <android/log.h>
#	include <pthread.h>
#	include <stdint.h>
#	include <unistd.h>
#endif

#if defined(HL_EMSCRIPTEN)
#	include <emscripten/heap.h>
#endif

#if defined(HL_VCC)
#define DRAM_PREFETCH(addr) _mm_prefetch((const char*)(addr), 1)
#elif defined(HL_CLANG) || defined (HL_GCC)
#define DRAM_PREFETCH(addr) __builtin_prefetch(addr)
#else
#define DRAM_PREFETCH(addr)
#endif

#define MZERO(ptr,size)		memset(ptr,0,size)

// GC

#define GC_PAGE_BITS	16
#define GC_PAGE_SIZE	(1 << GC_PAGE_BITS)

#ifndef HL_64
#	define gc_hash(ptr)			((unsigned int)(ptr))
#	define GC_LEVEL0_BITS		8
#	define GC_LEVEL1_BITS		8
#else
#	define GC_LEVEL0_BITS		10
#	define GC_LEVEL1_BITS		10

// we currently discard the higher bits
// we should instead have some special handling for them
// in x86-64 user space grows up to 0x8000-00000000 (16 bits base + 31 bits page id)

#ifdef HL_WIN
#	define gc_hash(ptr)			((int_val)(ptr)&0x0000000FFFFFFFFF)
#else
// Linux gives addresses using the following patterns (X=any,Y=small value - can be 0):
//		0x0000000YXXX0000
//		0x0007FY0YXXX0000
static HL_INLINE int_val gc_hash( void *ptr ) {
	int_val v = (int_val)ptr;
	return (v ^ ((v >> 33) << 28)) & 0x0000000FFFFFFFFF;
}
#endif

#endif

#define GC_MASK_BITS		16
#define GC_GET_LEVEL1(ptr)	hl_gc_page_map[gc_hash(ptr)>>(GC_MASK_BITS+GC_LEVEL1_BITS)]
#define GC_GET_PAGE(ptr)	GC_GET_LEVEL1(ptr)[(gc_hash(ptr)>>GC_MASK_BITS)&GC_LEVEL1_MASK]
#define GC_LEVEL1_MASK		((1 << GC_LEVEL1_BITS) - 1)

#define PAGE_KIND_BITS		2
#define PAGE_KIND_MASK		((1 << PAGE_KIND_BITS) - 1)

// Allocation owners (patchable modules) get their own pages, see allocator.c. Class 0 is unowned memory, classes
// 1..GC_OWNER_CLASSES belong to one registered owner each, and the overflow class is shared by every owner that
// registered while all the others were taken. A shared class can only over-count an owner's live blocks, which delays
// that owner's retirement and never allows it early.
#define GC_OWNER_CLASSES	16
#define GC_OVERFLOW_CLASS	(GC_OWNER_CLASSES + 1)
// Lifetime groups (docs/adr/0037) take the classes after the overflow class: a program names the group of a type whose
// instances die together, so their pages empty together. They are never retired and never counted for an owner.
#define GC_LIFETIME_CLASSES	8
#define GC_LIFETIME_FIRST	(GC_OWNER_CLASSES + 2)
// Segregated class for unowned unrewritable MEM_KIND_DYNAMIC blocks (HVIRTUAL, mode-2) so pre-mark pinning scans only them.
#define GC_UNREWRITABLE_CLASS	(GC_LIFETIME_FIRST + GC_LIFETIME_CLASSES)
#define GC_PAGE_CLASSES		(GC_UNREWRITABLE_CLASS + 1)

#if defined(HL_DEBUG) && !defined(HL_CONSOLE)
#	define GC_DEBUG
#	define GC_MEMCHK
#endif

#include "gc_platform.h"

#define GC_INTERIOR_POINTERS
#define GC_PRECISE

#ifndef HL_THREADS
#	define GC_MAX_MARK_THREADS 1
#else
#	ifndef GC_MAX_MARK_THREADS
#	define GC_MAX_MARK_THREADS 8 // as many as the bits of mark_threads_active
#	endif
#endif

#define out_of_memory(reason)		hl_fatal("Out of Memory (" reason ")")

typedef struct _gc_pheader gc_pheader;

// page + private total reserved data per page
typedef void (*gc_page_iterator)( gc_pheader *, int );
// block-ptr + size
typedef void (*gc_block_iterator)( void *, int );

// The allocator (allocator.c, included below) owns the page lists, free lists and block layout; its interface is at the
// end of that file.
#include "allocator.h"

struct _gc_pheader {
	// const
	unsigned char *base;
	// the mark bits the collector reads: mark_bmp
	unsigned char *bmp;
	// the page's mark bits, kept from one collection to the next
	unsigned char *mark_bmp;
	// The marks of a concurrent mark under way (gc_concurrent.c), which become mark_bmp at its remark; NULL without it.
	unsigned char *cm_bmp;
	void *measure;
	void *cards;
	// HL_GC_YOUNG_VERIFY's: a bit per block that a stale word marked while it was free
	unsigned char *young_revived;
	// HL_GC_YOUNG_VERIFY's: a bit per block free before the mark under way
	unsigned char *young_free;
	// Lazy 2-bit per-block identity-hash state (gc_move.c); NULL until a block on this page is hashed.
	unsigned char *id_hash_state;
	// Transient 2-bit per-block evacuation state (gc_move.c); allocated only for candidate pages during evacuating mark.
	unsigned char *evac_state;
	int page_size;
	int page_kind;
#ifdef HL_GC_LIFETIME
	struct lifetime_slot *lifetime;
#endif
	// The owner class whose lists hold the page (see allocator.c).
	int owner_class;
	// The page's blocks, as many as its mark bits: the page layer's and the collector's as much as the allocator's.
	int block_count;
	// Zero while in use, GC_PAGE_DISCARDED or GC_PAGE_LAZY_FREE while released.
	unsigned char released;
	// Marked as an evacuation source page during single-pass evacuating mark / HL_GC_MOVE_STRESS (gc_move.c).
	unsigned char evac_cand;
	// Set at allocation time when a MEM_KIND_DYNAMIC page receives an HVIRTUAL or unlayouted/conservative block.
	unsigned char has_unrewritable;
	gc_allocator_page_data alloc;
	gc_pheader *next_page;
	// The allocator's page lists are doubly linked; a free page header uses next_page only.
	gc_pheader *prev_page;
#ifdef GC_DEBUG
	int page_id;
#endif
};

#ifdef HL_64
#	define INPAGE(ptr,page) ((unsigned char*)(ptr) >= (page)->base && (unsigned char*)(ptr) < (page)->base + (page)->page_size)
#else
#	define INPAGE(ptr,page) true
#endif

#define GC_PROFILE		HL_GC_FLAG_PROFILE
#define GC_DUMP_MEM		2
#define GC_NO_THREADS	4
#define GC_FORCE_MAJOR	HL_GC_FLAG_FORCE_MAJOR
#define GC_PROFILE_MEM  16
// HL_GC_STRESS: every allocation takes the full path, where the collection it asks for is counted down.
#define GC_STRESS		HL_GC_FLAG_STRESS

static int gc_flags = 0;
hl_alloc_block_state hl_alloc_blocked = {{0}};
// Call after every change of gc_flags.
static void gc_flags_changed( void ) {
	hl_alloc_blocked.why[HL_ALLOC_BLOCKED_FLAGS] = (gc_flags & (HL_GC_FLAG_PROFILE|HL_GC_FLAG_FORCE_MAJOR|HL_GC_FLAG_STRESS)) != 0;
}
static gc_pheader *gc_level1_null[1<<GC_LEVEL1_BITS] = {NULL};
static gc_pheader **hl_gc_page_map[1<<GC_LEVEL0_BITS] = {NULL};
static gc_pheader *gc_free_pheaders = NULL;

/* Opt-in diagnostics: no per-phase clocks when disabled. */
static bool gc_latency_trace;
static double gc_latency_finalizers;
// gc_measure.c: HL_GC_MEASURE's level, and the clocks the allocator and the collection read for it.
static int gc_measure_level;
static double gc_measure_stamps[8];
static double gc_measure_release, gc_measure_lazy_flush;
static int gc_measure_lazy_flushes;
static int64 gc_measure_allocated_before;
static double gc_measure_now( void );
static void gc_measure_free_page( gc_pheader *ph );
static void gc_measure_store( void *address, size_t bytes );
// gc_cards.c: the card barrier of HL_GC_CARDS, its checker, and HL_GC_STRESS.
static bool gc_cards_enabled;
static void gc_cards_record( void *address, size_t bytes );
static void gc_cards_free_page( gc_pheader *ph );
static bool gc_stress_due( void );
// gc_young.c: collections of the blocks allocated since the last one (HL_GC_YOUNG).
static bool gc_young_enabled;
static bool gc_young_delay;
static size_t gc_young_history_size( gc_pheader *ph );
static void gc_young_record( void *address, size_t bytes );
static void gc_young_free_page( gc_pheader *ph );
static void gc_young_note_old( void *block, int size );
static void gc_young_before_full_mark( void );
static void gc_young_after_full_mark( void );
static void gc_young_init( void );
// gc_young.c: turning young collections on and off at run time, where they pay (gc_young_auto).
static bool gc_young_auto, gc_young_auto_on, gc_young_auto_want_off, gc_young_auto_kept, gc_young_static, gc_young_forbidden;
static void gc_young_auto_init( void );
static void gc_young_auto_before_full( void );
static void gc_young_auto_note_full( double started, double ended );
static int64 gc_young_auto_limit( int64 limit );
// gc_move.c: stable identity hash, native pin table, and movability classification.
static void gc_move_free_page( gc_pheader *ph );
// Concurrent marking (gc_concurrent.c): on for the process, and a mark under way.
static bool gc_cm_enabled = false;
static volatile int gc_cm_marking = 0;
// The old marks are being cleared after a remark: no page may be freed (gc_cm_wait_cleared).
static volatile int gc_cm_clear_state = 0;
static void gc_cm_wait_cleared( void );
static void gc_cm_taken( gc_pheader *ph, int bid, int count );
static bool gc_is_active_now( void );
static bool gc_young_collecting;
// allocation between two young collections when HL_GC_YOUNG_TRIGGER sets it; 0: at the collector's own trigger
static int64 gc_young_trigger = 0;
// An optional, measured young allocation limit. Zero leaves the normal triggers alone.
static int64 gc_young_budget;
static int gc_young_auto_barred; // natives that may store without the barrier were loaded
static int64 gc_young_old_growth;
static void gc_young_collect( bool automatic );
static bool gc_young_full_due( void );
static int64 gc_min_trigger( void );
static void gc_young_add_finalizer( void *block );
static void gc_young_call_finalizers( void );
static int gc_young_verify;
static void gc_young_note_unused( hl_thread_info *t );
static void gc_young_taken( gc_pheader *ph, int bid, int count );
static void gc_cards_taken( gc_pheader *ph, int bid, int count );
static bool gc_plausible_type( hl_type *t );


static gc_pheader *gc_alloc_page( int size, int kind, int block_count );
static void gc_free_page( gc_pheader *page );
// Enabled by default (HL_GC_SWEEPER=0 sweeps in the pause); spawned lazily on first gc_wake_sweeper().
static bool gc_sweeper_enabled = false;
static void gc_wake_sweeper( void );
// Set by hl_gc_major: a collection asked for explicitly gives the empty pages back before it returns.
static bool gc_sweep_in_pause = false;
// Set under the GC lock for automatic collections eligible for lazy page release.
static bool gc_allocation_triggered = false;
// How long after a sweep, with no collection since, the sweeper gives back the memory of the empty pages kept for reuse
// (gc_release_page_memory). HL_GC_IDLE_SECONDS sets it; 0 leaves them to the next collection, offered to the OS (MADV_FREE).
static double gc_idle_seconds = 1;
enum { GC_PAGE_DISCARDED = 1, GC_PAGE_LAZY_FREE = 2 };
static void gc_release_page_memory( gc_pheader *ph, bool lazy );
static void gc_return_malloc_memory( void );
static int64 gc_total_allocated_bytes( void );
static void gc_page_attach( gc_pheader *ph );
static void gc_page_detach( gc_pheader *ph );

/*
	Fences for the handshakes between threads that take no lock: a thread blocking or resuming against a collector stopping
	the world, the page map read by the concurrent mark's workers, the old marks' clearing. A release fence orders the
	writes before it ahead of a later flag store, an acquire fence the reads after it behind an earlier flag load, and a
	full fence also a flag store ahead of a later flag load (gc_stop_world and hl_blocking each store theirs, then read the
	other's). x86 orders all but the last in hardware, so MSVC's x64 needs only the compiler barrier there; ARM64 needs the
	instruction.
*/
#if defined(__GNUC__)
#	define gc_release_fence() __atomic_thread_fence(__ATOMIC_RELEASE)
#	define gc_acquire_fence() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#	define gc_full_fence() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#elif defined(HL_VCC) && defined(_M_ARM64)
#	define gc_release_fence() __dmb(_ARM64_BARRIER_ISH)
#	define gc_acquire_fence() __dmb(_ARM64_BARRIER_ISH)
#	define gc_full_fence() __dmb(_ARM64_BARRIER_ISH)
#elif defined(HL_VCC)
#	define gc_release_fence() _ReadWriteBarrier()
#	define gc_acquire_fence() _ReadWriteBarrier()
#	define gc_full_fence() MemoryBarrier()
#else
#	error "gc.c needs memory fences for this compiler"
#endif

// Reads a flag another thread sets without the reader's lock, with what that thread wrote before it.
static HL_INLINE int gc_load_acquire( volatile int *flag ) {
	int value = *flag;
	gc_acquire_fence();
	return value;
}

#include "allocator.c"
// The allocator's state is its own: past here, only its interface (the end of allocator.c) reaches it.
#define alloc			alloc_is_private_to_allocator_c
#define gc_pages		gc_pages_is_private_to_allocator_c
#define gc_free_pages		gc_free_pages_is_private_to_allocator_c
#define gc_allocator_page_data	gc_allocator_page_data_is_private_to_allocator_c

#ifdef GC_TLAB
// Allocation buffers. Each thread reserves a run of consecutive free blocks of one size class and then hands them
// out without taking the global lock or touching shared counters. A slot is only written by its own thread while it
// runs, and by the collector once the thread is blocked, so no atomic is needed.
#ifdef HL_GC_LINES
// On line pages, small sizes of one kind share a single bump-pointer slot per owner class.
#	define GC_TLAB_SLOTS	(1 << PAGE_KIND_BITS)
#else
#	define GC_TLAB_SLOTS	(GC_FIXED_PARTS << PAGE_KIND_BITS)
#endif
// One group of slots per owner class: the unowned class and each registered one take part in the fast path. The shared
// overflow class has none: its owners allocate through the locked path.
#	define GC_TLAB_ALL_SLOTS	(GC_PAGE_CLASSES * GC_TLAB_SLOTS)
// The bytes a refill reserves. Blocks freed before a collection leave the free lists in shorter runs; a larger buffer
// keeps the refills that take the lock as rare.
#ifdef HL_GC_LINES
#	define GC_TLAB_RUN		16384
#else
#	define GC_TLAB_RUN		4096
#endif
// The largest object compiled code allocates inline (five words on 64 bits).
#	define GC_JIT_INLINE_MAX	(5 * (int)sizeof(void*))
static bool gc_alloc_fast = true;
/*
	Free blocks are found in runs, and after a few collections most runs are short: one run per refill made a thread take
	the global lock for every few allocations. A refill that gets a short run also reserves further runs of pages that
	already exist, up to a buffer's worth, in its slot's stash; the slot then moves to the next run without the lock.
	The stashes follow the slots in the thread's buffer allocation (so the JIT's slot layout is unchanged), are made on
	a slot's first short refill, and are emptied with the slots, by moving to a new epoch.
*/
#	define GC_TLAB_STASH	8
/*
	A buffer that had to wait for the lock at its refill takes twice as much, up to 1 << GC_TLAB_GROW_MAX times GC_TLAB_RUN,
	and up to GC_TLAB_STASH_GROWN further runs, so threads that allocate together come back for the lock less often the more
	they get in each other's way. A thread that finds the lock free, as a program's only one does, keeps to the small
	buffers. A size grows only once a buffer is used up, so what a thread holds and has not handed out stays under twice
	what it did hand out, and under 64 KB for a size; the next collection takes it back and starts over from the small
	buffers (gc_tlab_reset), and a thread that ends gives it back (gc_tlab_return_unused).
*/
#	define GC_TLAB_GROW_MAX		4
#	define GC_TLAB_STASH_GROWN	32
typedef struct {
	int epoch;
	int next;
	int count;
	unsigned char *start[GC_TLAB_STASH_GROWN];
	unsigned char *end[GC_TLAB_STASH_GROWN];
} gc_tlab_stash;
#	define GC_TLAB_STASHES(th)	((gc_tlab_stash**)((gc_tlab_slot*)(th)->gc_tlab + GC_TLAB_ALL_SLOTS))
static int gc_tlab_epoch = 0;

/*
	The blocks a thread frees (hl_gc_free_block) wait in a batch of its own and go back to the free lists together, under
	one take of the global lock, so a free costs about what an allocation does. The batch goes in when it is full, when
	the thread takes the lock to allocate (before the trigger is checked), when the world stops (before any mark, census
	or sweep reads the heap), when the thread asks the heap's size or the bytes since the last collection, and when it
	leaves. Until then a freed block only stays allocated: nothing reaches it. HL_GC_FREE_VERIFY frees at once. The batch
	follows the stashes in the thread's buffer allocation.
*/
#	define GC_FREE_BATCH	64
typedef struct {
	int count;
	void *blocks[GC_FREE_BATCH];
} gc_free_batch;
#	define GC_TLAB_FREES(th)	((gc_free_batch*)(GC_TLAB_STASHES(th) + GC_TLAB_ALL_SLOTS))

/*
	The slots a thread has given blocks since the last collection, which emptied them all. A slot gets blocks only on a
	refill under the lock or when a freed block is taken back, never on the bump-pointer paths, so those two record it.
	The reserved-bytes total, the concurrent mark's unused runs and the stop's reset then visit these few slots instead
	of every slot of every owner class. Written by the thread itself, or by the collector while the thread is stopped.
	Follows the free batch in the thread's buffer allocation.
*/
typedef struct {
	int count;
	unsigned short index[GC_TLAB_ALL_SLOTS];
	unsigned char listed[GC_TLAB_ALL_SLOTS];
	// how often the slot's buffer was doubled since the last collection (GC_TLAB_GROW_MAX)
	unsigned char grown[GC_TLAB_ALL_SLOTS];
} gc_tlab_used;
typedef char gc_tlab_used_index_fits[GC_TLAB_ALL_SLOTS <= 65536 ? 1 : -1];
#	define GC_TLAB_USED(th)	((gc_tlab_used*)(GC_TLAB_FREES(th) + 1))
#	define GC_TLAB_STATE_BYTES	(GC_TLAB_ALL_SLOTS * (sizeof(gc_tlab_slot) + sizeof(gc_tlab_stash*)) + sizeof(gc_free_batch) + sizeof(gc_tlab_used))
// Last in the block: how many allocations the thread makes up to and including the next one allocation profiling samples.
// Only meaningful while a callback is installed. Compiled code counts it down too (hl_jit_alloc_data.sample_offset).
#	define GC_TLAB_SAMPLE_OFFSET	((GC_TLAB_STATE_BYTES + sizeof(int64) - 1) & ~(sizeof(int64) - 1))
#	define GC_TLAB_SAMPLE(th)	((int64*)((unsigned char*)(th)->gc_tlab + GC_TLAB_SAMPLE_OFFSET))
#	define GC_TLAB_BYTES	(GC_TLAB_SAMPLE_OFFSET + sizeof(int64))
static void gc_free_batch_flush( hl_thread_info *t );

static HL_INLINE void gc_tlab_note_used( hl_thread_info *t, int index ) {
	gc_tlab_used *used = GC_TLAB_USED(t);
	if( used->listed[index] ) return;
	used->listed[index] = 1;
	used->index[used->count++] = (unsigned short)index;
}

// Empties every slot of thread `t`; its stashes are emptied by the caller moving to a new epoch.
static void gc_tlab_reset( hl_thread_info *t ) {
	gc_tlab_slot *slots = (gc_tlab_slot*)t->gc_tlab;
	gc_tlab_used *used = GC_TLAB_USED(t);
	for(int k=0;k<used->count;k++) {
		int i = used->index[k];
		slots[i].cur = slots[i].end = NULL;
		used->listed[i] = used->grown[i] = 0;
	}
	used->count = 0;
}

static void gc_tlab_return_unused( hl_thread_info *t );

// Calls `each` with every run of blocks thread `t` has reserved in its buffers and not handed out: free blocks that are on
// no free list, and hold the words they held before they were reserved.
static void gc_tlab_each_unused( hl_thread_info *t, void (*each)( gc_pheader *ph, int bid, int count ) ) {
	if( t == NULL || t->gc_tlab == NULL ) return;
	gc_tlab_slot *slots = (gc_tlab_slot*)t->gc_tlab;
	gc_tlab_stash **stashes = GC_TLAB_STASHES(t);
	gc_tlab_used *used = GC_TLAB_USED(t);
	for(int k=0;k<used->count;k++) {
		int i = used->index[k];
		gc_tlab_stash *stash = stashes[i];
		int next = stash && stash->epoch == gc_tlab_epoch ? stash->next : 0;
		int runs = stash && stash->epoch == gc_tlab_epoch ? stash->count : 0;
		for(int j=next-1;j<runs;j++) {
			// the run being handed out first, then the stashed ones
			unsigned char *start = j < next ? slots[i].cur : stash->start[j];
			unsigned char *end = j < next ? slots[i].end : stash->end[j];
			if( start >= end ) continue;
			gc_pheader *ph = GC_GET_PAGE(start);
			if( !ph ) continue;
			int bid = gc_allocator_block_index(ph,(size_t)(start - ph->base));
			each(ph,bid,gc_allocator_block_index(ph,(size_t)(end - ph->base)) - bid);
		}
	}
}

// The blocks thread `t` has reserved in its buffers and not handed out yet. A refill counts a whole run as allocated, so
// the totals subtract these to count only what was handed out.
static void gc_tlab_unused( hl_thread_info *t, int64 *bytes, int64 *count ) {
	*bytes = 0;
	*count = 0;
	if( t == NULL || t->gc_tlab == NULL ) return;
	gc_tlab_slot *slots = (gc_tlab_slot*)t->gc_tlab;
	gc_tlab_stash **stashes = GC_TLAB_STASHES(t);
	gc_tlab_used *used = GC_TLAB_USED(t);
	int j;
	for(int k=0;k<used->count;k++) {
		int i = used->index[k];
		int64 left = (int64)(slots[i].end - slots[i].cur);
		gc_tlab_stash *stash = stashes[i];
		if( stash && stash->epoch == gc_tlab_epoch )
			for(j=stash->next;j<stash->count;j++)
				left += (int64)(stash->end[j] - stash->start[j]);
		*bytes += left;
#ifdef HL_GC_LINES
		*count += left >> (GC_ALIGN_BITS + 2);
#else
		int block = GC_SIZES[(i % GC_TLAB_SLOTS) >> PAGE_KIND_BITS];
		*count += left / block;
#endif
	}
}
#endif

// Owner classes. The table is written under the global lock and read without it: an entry only ever says "this owner
// has this class", the class itself being nothing but static page lists, so a stale read just takes the locked path.
static void * volatile gc_owner_table[GC_OWNER_CLASSES + 1];
static volatile int gc_owner_hint = 1;
static void **gc_overflow_owners = NULL;
static int gc_overflow_count = 0, gc_overflow_capacity = 0;
static bool gc_overflow_warned = false;
// Marks the class of an owner that was released while some of its blocks were alive. No owner matches it, so nothing
// allocates there again, and the class is given back once its last block dies.
static char gc_retired_owner_marker;
#define GC_RETIRED_OWNER	((void*)&gc_retired_owner_marker)

// A lifetime group's owner is its token (hl_gc_lifetime); its class follows from the token's place.
static char gc_lifetime_tokens[GC_LIFETIME_CLASSES];
static char *gc_lifetime_names[GC_LIFETIME_CLASSES];
static int gc_lifetime_count = 0;

// The class of a registered owner or a lifetime group, or -1 when this owner has no class of its own (it must register,
// or is shared).
static HL_INLINE int gc_owner_class_lookup( void *owner ) {
	if( (char*)owner >= gc_lifetime_tokens && (char*)owner < gc_lifetime_tokens + GC_LIFETIME_CLASSES )
		return GC_LIFETIME_FIRST + (int)((char*)owner - gc_lifetime_tokens);
	int hint = gc_owner_hint;
	if( gc_owner_table[hint] == owner ) return hint;
	for(int i=1;i<=GC_OWNER_CLASSES;i++)
		if( gc_owner_table[i] == owner ) {
			gc_owner_hint = i;
			return i;
		}
	return -1;
}

// Locked. The class of an owner that has one, or 0.
static int gc_owner_class_find( void *owner ) {
	int oc = gc_owner_class_lookup(owner);
	if( oc > 0 ) return oc;
	for(int i=0;i<gc_overflow_count;i++)
		if( gc_overflow_owners[i] == owner ) return GC_OVERFLOW_CLASS;
	return 0;
}

// Locked. Gives an owner a class of its own, or the shared overflow class when they are all taken.
static int gc_owner_class_register( void *owner ) {
	int oc = gc_owner_class_find(owner);
	if( oc > 0 ) return oc;
	for(int i=1;i<=GC_OWNER_CLASSES;i++)
		if( gc_owner_table[i] == NULL ) {
			gc_owner_table[i] = owner;
			return i;
		}
	// A retired class gets no new blocks, so its count from the last collection is current: reuse one that is empty.
	for(int i=1;i<=GC_OWNER_CLASSES;i++)
		if( gc_owner_table[i] == GC_RETIRED_OWNER && gc_allocator_class_live_blocks(i) == 0 ) {
			gc_allocator_release_class(i);
			gc_owner_table[i] = owner;
			return i;
		}
	if( gc_overflow_count == gc_overflow_capacity ) {
		int capacity = gc_overflow_capacity ? gc_overflow_capacity * 2 : 8;
		void **owners = (void**)realloc(gc_overflow_owners,sizeof(void*) * capacity);
		if( owners == NULL ) out_of_memory("allocation owners");
		gc_overflow_owners = owners;
		gc_overflow_capacity = capacity;
	}
	gc_overflow_owners[gc_overflow_count++] = owner;
	if( !gc_overflow_warned ) {
		gc_overflow_warned = true;
		fprintf(stderr,"HL warning: more than %d allocation owners are live; the extra ones share pages, so they retire only when all of them are unreferenced\n",GC_OWNER_CLASSES);
	}
	return GC_OVERFLOW_CLASS;
}

static hl_threads_info gc_threads;

/*
	`hl_gc_sole_tlab` is a one-way latch, written with the global lock held. No second thread runs program code before
	`hl_register_thread` returns, and it clears the pointer before that. A first thread still holding the old value holds
	its own buffers. It is never set again, so no reader can get another thread's.
*/
void *hl_gc_sole_tlab = NULL;
#ifdef GC_TLAB
static bool gc_sole_tlab_disabled = false;

static void gc_sole_tlab_store( void *tlab ) {
#	ifdef HL_VCC
	InterlockedExchangePointer((PVOID volatile*)&hl_gc_sole_tlab,tlab);
#	else
	__atomic_store_n(&hl_gc_sole_tlab,tlab,__ATOMIC_RELEASE);
#	endif
}

static void gc_sole_tlab_disable( void ) {
	gc_sole_tlab_disabled = true;
	gc_sole_tlab_store(NULL);
}
#endif

#if defined(HL_THREADS) && defined(__linux__) && !defined(__ANDROID__) && defined(__GNUC__)
// The VM is linked in at startup, so the cheap initial-exec TLS model applies and each allocation skips __tls_get_addr.
__attribute__((visibility("default"), tls_model("initial-exec"))) HL_THREAD_VAR hl_thread_info *hl_gc_current_thread;
#elif !defined(HL_WIN) && (defined(HL_GCC) || defined(HL_CLANG))
__attribute__((visibility("default"))) HL_THREAD_VAR hl_thread_info *hl_gc_current_thread;
#else
HL_THREAD_VAR hl_thread_info *hl_gc_current_thread;
#endif
#define current_thread hl_gc_current_thread

#ifdef GC_TLAB
// Takes the calling thread's batch of freed blocks in; the caller holds the global lock.
static void gc_free_batch_flush_own( void ) {
	hl_thread_info *t = current_thread;
	if( t && t->gc_tlab && GC_TLAB_FREES(t)->count ) gc_free_batch_flush(t);
}
#else
#	define gc_free_batch_flush_own()
#endif

static struct {
	int64 total_requested;
	int64 total_allocated;
	int64 last_mark;
	int64 last_mark_allocs;
	int64 pages_total_memory;
	int64 allocation_count;
	int64 free_memory;
	int pages_count;
	int pages_allocated;
	int pages_blocks;
	int mark_bytes;
	int mark_time;
	double mark_duration_ms;
	double last_mark_ms;
	double max_mark_ms;
	int mark_count;
	int alloc_time; // only measured if gc_profile active
	// Blocks counted as allocated when a thread reserved them in a buffer, and dropped by a collection before it handed
	// them out: the reported totals leave them out.
	int64 discarded_bytes;
	int64 discarded_count;
} gc_stats = {0};

static int64 gc_total_allocated_bytes( void ) {
	return gc_stats.total_allocated;
}

static struct {
	int64 total_allocated;
	int64 allocation_count;
	int alloc_time;
} last_profile;

#ifdef HL_WIN
#	define TIMESTAMP() ((int)GetTickCount())
#else
#	define TIMESTAMP() 0
#endif

// -------------------------  ROOTS ----------------------------------------------------------

static void ***gc_roots = NULL;
static void **gc_root_owners = NULL;
static int gc_roots_count = 0;
static int gc_roots_max = 0;
// Root addresses are indexed so temporary FFI roots do not require a linear scan on release.
static int *gc_root_buckets = NULL, *gc_root_next = NULL, *gc_root_previous = NULL;

HL_API hl_thread_info *hl_get_thread() {
	return current_thread;
}

static void gc_save_context(hl_thread_info *t, void *prev_stack ) {
	setjmp(t->gc_regs);
#	ifdef HL_DEBUG
	t->stack_cur = &prev_stack;
#	else
	// The stack is scanned from `prev_stack`, a local of the collector's entry point, upward: the frames of the collector
	// itself, below it, are reused by its later calls, whose own words would otherwise be read as roots (they kept a
	// dropped closure alive). Callee-saved registers that some compilers (such as clang) push between the entry point
	// and here may hold the caller's values: those frames are copied now, before they are reused, to extra_stack_data.
	void* stack_cur = &t;
	// prev_stack may be a bool's address: align it down so the scan and the copy see whole pointers.
	uintptr_t aligned_prev_stack = ((uintptr_t)prev_stack) & ~(sizeof(void*) - 1);
	prev_stack = (void*)aligned_prev_stack;
	t->stack_cur = prev_stack;
	int size = (int)((char*)prev_stack - (char*)stack_cur) / sizeof(void*);
	// negative: the caller's frame was already popped (a tail call), so there is nothing valid to copy
	if( size < 0 || size > HL_MAX_EXTRA_STACK ) hl_fatal("GC_SAVE_CONTEXT");
	t->extra_stack_size = size;
	memcpy(t->extra_stack_data, stack_cur, size*sizeof(void*));
#	endif
}

#ifndef HL_THREADS
#	define gc_global_lock(_)
#else
// The threads waiting for the global lock: the sweeper lets them have it between its slices (gc_sweeper_main).
// Changed atomically; also read by a waiter that spins.
static volatile int gc_lock_waiters = 0;
static HL_INLINE void gc_lock_waiters_add( int n ) {
#	ifdef HL_VCC
	InterlockedExchangeAdd((volatile LONG*)&gc_lock_waiters,n);
#	else
	__atomic_add_fetch(&gc_lock_waiters,n,__ATOMIC_RELAXED);
#	endif
}

static HL_INLINE void gc_cpu_pause( void ) {
#	if defined(HL_VCC)
	YieldProcessor();
#	elif defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#	elif defined(__aarch64__)
	__asm__ __volatile__("yield");
#	endif
}

/*
	A refill holds the lock for a fraction of a microsecond, and going to sleep and being woken takes many: a waiter tries
	again this often, pausing twice as long each time, a few microseconds together, before it sleeps. Not while a collection
	runs, which takes milliseconds.
*/
#	define GC_LOCK_TRIES 7

// Takes the global lock. Returns whether another thread held it.
static bool gc_global_lock_take( void ) {
	hl_thread_info *t = current_thread;
	bool mt = (gc_flags & GC_NO_THREADS) == 0;
	if( !t && gc_threads.count == 0 ) return false;
	if( !t )
		hl_fatal("Can't lock GC in unregistered thread");
	// Another thread can only be collecting while it holds this lock, and it then needs our registers and stack
	// to scan before we block. When the lock is free nobody is: skip the context save, which is a setjmp and a
	// stack copy on every allocation. A thread that goes on to collect saves its own context in gc_stop_world.
	if( !mt || hl_mutex_try_acquire(gc_threads.global_lock) ) {
		t->gc_blocking++;
		return false;
	}
	bool taken = false;
	gc_save_context(t,&taken);
	gc_release_fence();
	t->gc_blocking++; // from here a collection can stop the world without this thread, spinning or asleep
	gc_lock_waiters_add(1);
	for(int i=0;i<GC_LOCK_TRIES && !taken && !gc_threads.stopping_world;i++) {
		for(int k=0;k<(4<<i);k++) gc_cpu_pause();
		taken = hl_mutex_try_acquire(gc_threads.global_lock);
	}
	if( !taken ) hl_mutex_acquire(gc_threads.global_lock);
	gc_lock_waiters_add(-1);
	return true;
}

static void gc_global_lock( bool lock ) {
	if( lock ) {
		gc_global_lock_take();
		return;
	}
	hl_thread_info *t = current_thread;
	if( !t && gc_threads.count == 0 ) return;
	t->gc_blocking--;
	if( (gc_flags & GC_NO_THREADS) == 0 ) hl_mutex_release(gc_threads.global_lock);
}
#endif

HL_PRIM void hl_global_lock( bool lock ) {
	if( lock )
		hl_mutex_acquire(gc_threads.exclusive_lock);
	else
		hl_mutex_release(gc_threads.exclusive_lock);
}

static unsigned int gc_root_bucket( void *r ) {
	size_t value = (size_t)r;
	value ^= value >> 16;
	value *= 2654435761u;
	value ^= value >> 16;
	return (unsigned int)value & (gc_roots_max * 2 - 1);
}

static void gc_root_link( int index ) {
	unsigned int bucket = gc_root_bucket(gc_roots[index]);
	int head = gc_root_buckets[bucket];
	gc_root_previous[index] = -1;
	gc_root_next[index] = head;
	if( head >= 0 ) gc_root_previous[head] = index;
	gc_root_buckets[bucket] = index;
}

static void gc_root_unlink( int index ) {
	int previous = gc_root_previous[index], next = gc_root_next[index];
	if( previous >= 0 ) gc_root_next[previous] = next;
	else gc_root_buckets[gc_root_bucket(gc_roots[index])] = next;
	if( next >= 0 ) gc_root_previous[next] = previous;
}

/* Makes room for `count` roots. The caller holds the global lock. */
static void gc_roots_reserve( int count ) {
	if( count <= gc_roots_max ) return;
	int nroots = gc_roots_max ? gc_roots_max : 16;
	while( nroots < count ) nroots <<= 1;
	void ***roots = (void***)malloc(sizeof(void*)*nroots);
	void **owners = (void**)malloc(sizeof(void*)*nroots);
	int *buckets = (int*)malloc(sizeof(int)*nroots*2);
	int *next = (int*)malloc(sizeof(int)*nroots);
	int *previous = (int*)malloc(sizeof(int)*nroots);
	if( roots == NULL || owners == NULL || buckets == NULL || next == NULL || previous == NULL )
		out_of_memory("roots");
	memcpy(roots,gc_roots,sizeof(void*)*gc_roots_count);
	memcpy(owners,gc_root_owners,sizeof(void*)*gc_roots_count);
	free(gc_roots); free(gc_root_owners);
	free(gc_root_buckets); free(gc_root_next); free(gc_root_previous);
	gc_roots = roots; gc_root_owners = owners;
	gc_root_buckets = buckets; gc_root_next = next; gc_root_previous = previous;
	gc_roots_max = nroots;
	for(int i=0;i<nroots*2;i++) buckets[i] = -1;
	for(int i=0;i<gc_roots_count;i++) gc_root_link(i);
}

static void gc_root_push( void **r, void *owner ) {
	gc_roots[gc_roots_count] = r;
	gc_root_owners[gc_roots_count] = owner;
	gc_root_link(gc_roots_count++);
}

HL_API void hl_add_root_owner( void *r, void *owner ) {
	gc_global_lock(true);
	gc_roots_reserve(gc_roots_count + 1);
	gc_root_push((void**)r,owner);
	gc_global_lock(false);
}

HL_API void hl_add_roots_owner( void **const *slots, int count, void *owner ) {
	gc_global_lock(true);
	gc_roots_reserve(gc_roots_count + count);
	for(int i=0;i<count;i++)
		gc_root_push(slots[i],owner);
	gc_global_lock(false);
}

HL_PRIM void hl_add_root( void *r ) {
	hl_add_root_owner(r,NULL);
}

HL_PRIM void hl_remove_root( void *v ) {
	int found = -1;
	gc_global_lock(true);
	if( gc_roots_count > 0 ) {
		for(int i=gc_root_buckets[gc_root_bucket(v)];i>=0;i=gc_root_next[i])
			// Preserve the old reverse-array lookup for duplicate registrations.
			if( gc_roots[i] == (void**)v && i > found ) found = i;
	}
	if( found >= 0 ) {
		gc_root_unlink(found);
		int last = --gc_roots_count;
		if( found != last ) {
			gc_roots[found] = gc_roots[last];
			gc_root_owners[found] = gc_root_owners[last];
			int previous = gc_root_previous[last], next = gc_root_next[last];
			gc_root_previous[found] = previous;
			gc_root_next[found] = next;
			if( previous >= 0 ) gc_root_next[previous] = found;
			else gc_root_buckets[gc_root_bucket(gc_roots[found])] = found;
			if( next >= 0 ) gc_root_previous[next] = found;
		}
	}
	gc_global_lock(false);
}

/*
 * Arrays of objects every collection marks (`hl_gc_live_instances`). They are linked in while the world is stopped, so no
 * collection can run between finding the objects and keeping them.
 */
typedef struct gc_pinned_list {
	void **values;
	int count;
	struct gc_pinned_list *next;
} gc_pinned_list;
static gc_pinned_list *gc_pinned_lists = NULL;

HL_API int hl_gc_owner_root_count( void *owner ) {
	int count = 0;
	if( owner == NULL ) return 0;
	gc_global_lock(true);
	for(int i=0;i<gc_roots_count;i++)
		if( gc_root_owners[i] == owner ) count++;
	gc_global_lock(false);
	return count;
}

HL_PRIM gc_pheader *hl_gc_get_page( void *v ) {
	gc_pheader *page = GC_GET_PAGE(v);
	if( page && !INPAGE(v,page) )
		page = NULL;
	return page;
}

// -------------------------  THREADS ----------------------------------------------------------

// Allocation profiling samples every Nth allocation of each thread: N, or 0 while it is off.
static volatile int gc_profile_sample_interval = 0;

HL_API int hl_thread_id();

HL_API void hl_register_thread( void *stack_top ) {
	if( hl_get_thread() )
		hl_fatal("Thread already registered");

	hl_thread_info *t = (hl_thread_info*)malloc(sizeof(hl_thread_info));
	memset(t, 0, sizeof(hl_thread_info));
#	ifdef GC_TLAB
#	if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
	{
		void *mem = mmap(NULL,GC_TLAB_BYTES,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
		t->gc_tlab = mem == MAP_FAILED ? NULL : mem;
	}
#	else
	t->gc_tlab = calloc(1,GC_TLAB_BYTES);
#	endif
	if( t->gc_tlab == NULL ) out_of_memory("thread allocation buffers");
#	endif
	t->thread_id = hl_thread_id();
	#ifdef HL_MAC
	t->mach_thread_id = mach_thread_self();
	#endif
	#if defined(HL_THREADS) && !defined(HL_WIN)
	t->pthread_id = (pthread_t)hl_thread_current();
	#endif
	t->stack_top = stack_top;
	t->flags = HL_TRACK_MASK << HL_TREAD_TRACK_SHIFT;
	current_thread = t;
#	ifdef GC_TLAB
	// Another thread is registered: stop sharing its buffers before this thread can run anything that allocates.
	gc_global_lock(true);
	if( gc_threads.count > 0 ) gc_sole_tlab_disable();
	gc_global_lock(false);
#	endif
	if( hl_setup.thread_registered ) hl_setup.thread_registered();
	hl_add_root(&t->exc_value);
	hl_add_root(&t->exc_handler);

	gc_global_lock(true);
	hl_thread_info **all = (hl_thread_info**)malloc(sizeof(void*) * (gc_threads.count + 1));
	memcpy(all,gc_threads.threads,sizeof(void*)*gc_threads.count);
	gc_threads.threads = all;
	all[gc_threads.count++] = t;
#	ifdef GC_TLAB
	*GC_TLAB_SAMPLE(t) = gc_profile_sample_interval;
	// Checked again under the lock that appends: two first threads may have registered at once.
	if( gc_threads.count == 1 && !gc_sole_tlab_disabled )
		gc_sole_tlab_store(t->gc_tlab);
	else
		gc_sole_tlab_disable();
#	endif
	gc_global_lock(false);
}

HL_API void hl_unregister_thread() {
	int i;
	hl_thread_info *t = hl_get_thread();
	if( !t )
		hl_fatal("Thread not registered");
	if( hl_setup.thread_unregistered ) hl_setup.thread_unregistered();
	hl_prof_thread_exit();
	hl_remove_root(&t->exc_value);
	hl_remove_root(&t->exc_handler);
	gc_global_lock(true);
	for(i=0;i<gc_threads.count;i++)
		if( gc_threads.threads[i] == t ) {
			memmove(gc_threads.threads + i, gc_threads.threads + i + 1, sizeof(void*) * (gc_threads.count - i - 1));
			gc_threads.count--;
			break;
		}
#	ifdef GC_TLAB
	if( t->gc_tlab ) {
		if( hl_gc_sole_tlab == t->gc_tlab ) gc_sole_tlab_disable();
		gc_free_batch_flush(t);
		gc_tlab_return_unused(t);
		gc_young_note_unused(t);
		gc_tlab_stash **stashes = GC_TLAB_STASHES(t);
		for(i=0;i<GC_TLAB_ALL_SLOTS;i++)
			free(stashes[i]);
	}
#	if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
	if( t->gc_tlab ) munmap(t->gc_tlab,GC_TLAB_BYTES);
#	else
	free(t->gc_tlab);
#	endif
#	endif
	free(t);
	current_thread = NULL;
	// don't use gc_global_lock(false)
	hl_mutex_release(gc_threads.global_lock);
}

HL_API void hl_gc_threads_lock( bool lock ) {
	gc_global_lock(lock);
}

HL_API bool hl_gc_threads_try_lock( void ) {
#	ifdef HL_THREADS
	hl_thread_info *t = current_thread;
	if( t == NULL ) return false;
	if( (gc_flags & GC_NO_THREADS) == 0 && !hl_mutex_try_acquire(gc_threads.global_lock) ) return false;
	t->gc_blocking++;
#	endif
	return true;
}

HL_API hl_threads_info *hl_gc_threads_info() {
	return &gc_threads;
}

/*
	GC timeline: with HL_GC_TIMELINE naming a file, every stop-the-world pause writes `S <ticks>` when it begins and
	`s <ticks>` when it ends. On Windows the ticks are QueryPerformanceCounter values, the clock NativeKit's input-latency
	trace and an external input hook use, so pauses line up with input on one timeline. A %p in the name is the process id,
	and a `# process,cmd=...` line names the program.
*/
#ifndef HL_WIN
#	include <time.h>
#endif
static FILE *gc_timeline;

static FILE *gc_cards_open( const char *path );
static void gc_cards_print_process( FILE *out, const char *tag );
GC_COLD static void gc_timeline_open() {
	const char *path = gc_getenv("HL_GC_TIMELINE");
	if( !path || !*path ) return;
	gc_timeline = gc_cards_open(path);
	if( !gc_timeline ) return;
#	ifdef HL_WIN
	LARGE_INTEGER frequency;
	QueryPerformanceFrequency(&frequency);
	fprintf(gc_timeline,"# hashlink gc timeline clock=qpc frequency=%lld\n",(long long)frequency.QuadPart);
#	else
	fprintf(gc_timeline,"# hashlink gc timeline clock=steady frequency=1000000000\n");
#	endif
	gc_cards_print_process(gc_timeline,"# process");
	fflush(gc_timeline);
}

static void gc_timeline_mark( char kind ) {
	long long ticks;
	if( !gc_timeline ) return;
#	ifdef HL_WIN
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	ticks = now.QuadPart;
#	else
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC,&now);
	ticks = (long long)now.tv_sec * 1000000000LL + now.tv_nsec;
#	endif
	fprintf(gc_timeline,"%c %lld 0 0\n",kind,ticks);
	fflush(gc_timeline);
}

// Depth of `hl_gc_exclusive_begin` sections; only the thread holding the global lock changes it.
static int gc_exclusive_depth = 0;
static void gc_cm_note_unused( hl_thread_info *t );

#ifdef HL_THREADS
// Spins a stopping collector makes on a thread before it gives up its core.
#define GC_STOP_SPINS 1024

static void gc_stop_yield() {
#	ifdef HL_WIN
	SwitchToThread();
#	elif defined(__APPLE__)
	// POSIX sched_yield() on macOS calls Mach swtch_pri(0), which depresses the
	// calling thread's priority for ~10 ms under contention. Sleep briefly instead
	// of depressing priority so a preempted mutator reaches its safepoint without
	// parking the collector for a full scheduler quantum behind concurrent mark
	// workers or sweepers.
	struct timespec ts = {0, 50000};
	nanosleep(&ts, NULL);
#	else
	sched_yield();
#	endif
}
#endif

/*
	Where the collecting thread's stack scan starts: the frame of gc_stop_world's caller. gc_stop_world's own frame is dead
	once it returns and the collector's next calls reuse it, so a mark scanning it would read their words as roots, and
	two marks in one pause (a young collection and its check) different ones. Its words, with the caller's registers it
	saved, are copied with gc_save_context's frame below it. Not inlined, so that frame is gc_stop_world's alone.
*/
#if defined(HL_VCC)
#	include <intrin.h>
#	define GC_STOP_NOINLINE __declspec(noinline)
#	define GC_KEEP_FRAME() _ReadWriteBarrier()
#	define GC_CALLER_FRAME(local) ((void*)_AddressOfReturnAddress())
#elif defined(HL_GCC) || defined(HL_CLANG)
#	define GC_STOP_NOINLINE __attribute__((noinline))
#	define GC_KEEP_FRAME() __asm__ __volatile__("" ::: "memory")
#	define GC_CALLER_FRAME(local) __builtin_frame_address(0)
#else
#	define GC_STOP_NOINLINE
#	define GC_KEEP_FRAME()
#	define GC_CALLER_FRAME(local) ((void*)(local))
#endif

static GC_STOP_NOINLINE void gc_stop_world( bool b ) {
	if( b ) gc_timeline_mark('S');
#	ifdef HL_THREADS
	if( b ) {
		int i;
		// The profiler's consumer can be waiting for the GC lock: a collection holding it must not wait for the consumer.
		hl_prof_no_wait(true);
		// the collecting thread publishes its own context here: gc_global_lock does not on the uncontended path
		if( current_thread ) gc_save_context(current_thread,GC_CALLER_FRAME(&b));
		gc_threads.stopping_world = true;
		hl_alloc_blocked.why[HL_ALLOC_BLOCKED_WORLD] = 1;
		// The flag is stored before a thread's count is read, as hl_blocking stores the count before it reads the flag:
		// then one of the two sees the other's store, and no thread leaves a blocking section unseen.
		gc_full_fence();
		for(i=0;i<gc_threads.count;i++) {
			hl_thread_info *t = gc_threads.threads[i];
			// A thread notices the stop only when it allocates or blocks, which code that does neither can put off for
			// long: spin for the common short wait, then yield, so a long one costs neither a core nor the instructions
			// of the spin.
			int spins = 0;
			while( t->gc_blocking == 0 ) {
				gc_cpu_pause();
				if( ++spins >= GC_STOP_SPINS ) {
					gc_stop_yield();
					spins = 0;
				}
			}
		}
		// What each thread wrote before it blocked (its saved context, its objects) is read from here, by this thread and
		// the concurrent mark's workers.
		gc_acquire_fence();
#		ifdef GC_TLAB
		// The blocks reserved in allocation buffers and not handed out are unmarked, so the sweep frees them. The
		// buffers must be empty before that, or they would hand out blocks the free lists have again.
		for(i=0;i<gc_threads.count;i++) {
			hl_thread_info *t = gc_threads.threads[i];
			int64 unused_bytes, unused_count;
			gc_tlab_unused(t,&unused_bytes,&unused_count);
			gc_cm_note_unused(t);
			gc_young_note_unused(t);
			gc_stats.discarded_bytes += unused_bytes;
			gc_stats.discarded_count += unused_count;
			if( t->gc_tlab ) {
				gc_tlab_reset(t);
				gc_free_batch_flush(t);
			}
		}
		gc_tlab_epoch++; // and every stash with them
#		endif
	} else {
		// releasing global lock will release all threads; a collection inside an exclusive section leaves them stopped. A
		// thread leaving a blocking section reads the flag without the lock: what the pause wrote is published first.
		gc_release_fence();
		if( gc_exclusive_depth == 0 ) {
			gc_threads.stopping_world = false;
			hl_alloc_blocked.why[HL_ALLOC_BLOCKED_WORLD] = 0;
		}
		// The caller releases the lock right after; only GC_PROFILE output, a debug build's, can wait in between.
		hl_prof_no_wait(false);
	}
#	else
	if( b ) {
		gc_save_context(current_thread,GC_CALLER_FRAME(&b));
		// Not a tail call: the stack is scanned from this frame, which holds the callee-saved registers pushed here and
		// must stay below gc_save_context's. Popped first, the copy it makes runs off the top of the stack (AArch64,
		// where the frame address is at the bottom of the frame).
		GC_KEEP_FRAME();
	}
#	endif
	if( !b ) gc_timeline_mark('s');
}

// -------------------------  ALLOCATOR ----------------------------------------------------------

#ifdef GC_DEBUG
static int PAGE_ID = 0;
#endif

HL_API void hl_gc_dump_memory( const char *filename );
static void gc_major( void );

static void *gc_will_collide( void *p, int size ) {
#	ifdef HL_64
	int i;
	for(i=0;i<size>>GC_MASK_BITS;i++) {
		void *ptr = (unsigned char*)p + (i<<GC_MASK_BITS);
		if( GC_GET_PAGE(ptr) )
			return ptr;
	}
#	endif
	return NULL;
}

static void gc_free_page_memory( void *ptr, int page_size );
static bool gc_unmap_deferring;
static void gc_unmap_deferred( void );
static void *gc_alloc_page_memory( int size );

static gc_pheader *gc_alloc_page( int size, int kind, int block_count ) {
	unsigned char *base = (unsigned char*)gc_alloc_page_memory(size);
	if( !base ) {
		int pages = gc_stats.pages_allocated;
		gc_major();
		if( pages != gc_stats.pages_allocated )
			return gc_alloc_page(size, kind, block_count);
		// big block : report stack trace - we should manage to handle it
		if( size >= (8 << 20) ) {
			gc_global_lock(false);
			hl_error("Failed to alloc %d KB",size>>10);
		}
		if( gc_flags & GC_DUMP_MEM ) hl_gc_dump_memory("hlmemory.dump");
		out_of_memory("pages");
	}

	gc_pheader *p = gc_free_pheaders;
	if( !p ) {
		// alloc pages by chunks so we get good memory locality
		int i, count = 100;
		gc_pheader *head = (gc_pheader*)malloc(sizeof(gc_pheader)*count);
		p = head;
		for(i=1;i<count-1;i++) {
			p->next_page = head + i;
			p = p->next_page;
		}
		p->next_page = NULL;
		p = gc_free_pheaders = head;
	}
	gc_free_pheaders = p->next_page;
	memset(p,0,sizeof(gc_pheader));
	p->base = (unsigned char*)base;
	p->page_size = size;

#	ifdef HL_64
	void *ptr = gc_will_collide(p->base,size);
	if( ptr ) {
#		ifdef HL_VCC
		printf("GC Page HASH collide %IX %IX\n",(int_val)GC_GET_PAGE(ptr),(int_val)ptr);
#		else
		printf("GC Page HASH collide %lX %lX\n",(int_val)GC_GET_PAGE(ptr),(int_val)ptr);
#		endif
		return gc_alloc_page(size, kind, block_count);
	}
#endif

#	if defined(GC_DEBUG)
	memset(base,0xDD,size);
	p->page_id = PAGE_ID++;
#	else
	// prevent false positive to access invalid type
#	if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
	// Pages come straight from a fresh mapping, which the OS already zeroed.
#	else
	if( kind == MEM_KIND_DYNAMIC ) memset(base, 0, size);
#	endif
#	endif
	if( ((int_val)base) & ((1<<GC_MASK_BITS) - 1) )
		hl_fatal("Page memory is not correctly aligned");
	p->page_size = size;
	p->page_kind = kind;
	p->block_count = block_count;
	gc_stats.pages_allocated++;
	return p;
}

// Makes a page's memory part of the heap: counted, given mark bits at the next collection, found by the page map.
static void gc_page_attach( gc_pheader *p ) {
	int block_count = p->block_count;
	size_t mark_bytes = (block_count + 7) >> 3;
	if( gc_young_delay ) mark_bytes += gc_young_history_size(p);
	p->mark_bmp = (unsigned char*)calloc(mark_bytes,1);
	if( !p->mark_bmp ) out_of_memory("mark bits");
	p->bmp = p->mark_bmp;
	if( gc_cm_enabled ) {
		p->cm_bmp = (unsigned char*)calloc((block_count + 7) >> 3,1);
		if( !p->cm_bmp ) out_of_memory("mark bits");
	}

	// update stats
	gc_stats.pages_count++;
	gc_stats.pages_blocks += block_count;
	gc_stats.pages_total_memory += p->page_size;
	gc_stats.mark_bytes += (block_count + 7) >> 3;

	// register page in page map
	int i;
	for(i=0;i<p->page_size>>GC_MASK_BITS;i++) {
		void *ptr = p->base + (i<<GC_MASK_BITS);
		if( GC_GET_LEVEL1(ptr) == gc_level1_null ) {
			gc_pheader **level = (gc_pheader**)malloc(sizeof(void*) * (1<<GC_LEVEL1_BITS));
			MZERO(level,sizeof(void*) * (1<<GC_LEVEL1_BITS));
			// the concurrent mark's workers read the page map without the lock: the table, then the page, are published
			// after what they hold
#if defined(__GNUC__)
			__atomic_store_n(&GC_GET_LEVEL1(ptr),level,__ATOMIC_RELEASE);
#else
			gc_release_fence();
			GC_GET_LEVEL1(ptr) = level;
#endif
		}
#if defined(__GNUC__)
		__atomic_store_n(&GC_GET_PAGE(ptr),p,__ATOMIC_RELEASE);
#else
		gc_release_fence();
		GC_GET_PAGE(ptr) = p;
#endif
	}
}

// The inverse of gc_page_attach: the memory stays mapped, but nothing finds or counts it as the heap's.
static void gc_page_detach( gc_pheader *ph ) {
	int i;
	for(i=0;i<ph->page_size>>GC_MASK_BITS;i++) {
		void *ptr = ph->base + (i<<GC_MASK_BITS);
		GC_GET_PAGE(ptr) = NULL;
	}
	gc_stats.pages_count--;
	gc_stats.pages_blocks -= ph->block_count;
	gc_stats.pages_total_memory -= ph->page_size;
	gc_allocator_block_space -= gc_allocator_page_block_bytes(ph);
	gc_stats.mark_bytes -= (ph->block_count + 7) >> 3;
	free(ph->mark_bmp);
	ph->mark_bmp = NULL;
	ph->bmp = NULL;
	free(ph->cm_bmp);
	ph->cm_bmp = NULL;
	gc_young_free_page(ph);
	// a page that leaves the heap holds no old block when it comes back
	gc_cards_free_page(ph);
	gc_move_free_page(ph);
}

static void gc_free_page( gc_pheader *ph ) {
	gc_cm_wait_cleared();
	gc_page_detach(ph);
	gc_free_page_memory(ph->base,ph->page_size);
	gc_measure_free_page(ph);
#ifdef HL_GC_LIFETIME
	free(ph->lifetime);
#endif
	ph->next_page = gc_free_pheaders;
	gc_free_pheaders = ph;
}

static void gc_check_mark();
static void (* volatile gc_profile_allocation_callback)(hl_type*,int,int,void*);

// ------------------------- ALLOCATION CENSUS ------------------------------------------
// Optional accounting of every allocation by type, plus sampled call stacks. Off unless started with hl_gc_census_start.

HL_API uchar *hl_resolve_symbol( void *addr, uchar *out, int *outSize );

#define CENSUS_FRAMES 6

typedef struct {
	hl_type *t;
	int64 count;
	int64 bytes;
} gc_census_type;

typedef struct {
	hl_type *t;
	void *frames[CENSUS_FRAMES];
	int nframes;
	int64 samples;
	int64 bytes;
} gc_census_stack;

static bool gc_census_on = false;
static int gc_census_every = 0;
static int64 gc_census_budget = 0;
static unsigned int gc_census_rng = 2463534242u;
static int64 gc_census_total = 0;
static gc_census_type *gc_census_types = NULL;
static int gc_census_type_cap = 0, gc_census_type_count = 0;
static gc_census_stack *gc_census_stacks = NULL;
static int gc_census_stack_cap = 0, gc_census_stack_count = 0;

static unsigned int gc_census_hash( void *a, void **frames, int nframes ) {
	uint64 h = ((uint64)(int_val)a) * 0x9E3779B97F4A7C15ULL;
	int i;
	for(i=0;i<nframes;i++)
		h = (h ^ (uint64)(int_val)frames[i]) * 0x100000001B3ULL;
	return (unsigned int)(h >> 32);
}

GC_COLD static void gc_census_grow_types( void ) {
	int cap = gc_census_type_cap ? gc_census_type_cap * 2 : 1024, i;
	gc_census_type *next = (gc_census_type*)calloc(cap,sizeof(gc_census_type));
	if( next == NULL ) return;
	for(i=0;i<gc_census_type_cap;i++) {
		gc_census_type *e = gc_census_types + i;
		unsigned int k;
		if( e->count == 0 ) continue;
		k = gc_census_hash(e->t,NULL,0) & (cap - 1);
		while( next[k].count ) k = (k + 1) & (cap - 1);
		next[k] = *e;
	}
	free(gc_census_types);
	gc_census_types = next;
	gc_census_type_cap = cap;
}

static void gc_census_count( hl_type *t, int bytes ) {
	unsigned int k;
	gc_census_total++;
	if( gc_census_type_count * 2 >= gc_census_type_cap ) gc_census_grow_types();
	if( gc_census_type_cap == 0 ) return;
	k = gc_census_hash(t,NULL,0) & (gc_census_type_cap - 1);
	while( gc_census_types[k].count && gc_census_types[k].t != t ) k = (k + 1) & (gc_census_type_cap - 1);
	if( gc_census_types[k].count == 0 ) {
		gc_census_types[k].t = t;
		gc_census_type_count++;
	}
	gc_census_types[k].count++;
	gc_census_types[k].bytes += bytes;
}

GC_COLD static void gc_census_grow_stacks( void ) {
	int cap = gc_census_stack_cap ? gc_census_stack_cap * 2 : 1024, i;
	gc_census_stack *next = (gc_census_stack*)calloc(cap,sizeof(gc_census_stack));
	if( next == NULL ) return;
	for(i=0;i<gc_census_stack_cap;i++) {
		gc_census_stack *e = gc_census_stacks + i;
		unsigned int k;
		if( e->samples == 0 ) continue;
		k = gc_census_hash(e->t,e->frames,e->nframes) & (cap - 1);
		while( next[k].samples ) k = (k + 1) & (cap - 1);
		next[k] = *e;
	}
	free(gc_census_stacks);
	gc_census_stacks = next;
	gc_census_stack_cap = cap;
}

GC_COLD static void gc_census_sample( hl_type *t, void **frames, int nframes, int weight ) {
	unsigned int k;
	if( gc_census_stack_count * 2 >= gc_census_stack_cap ) gc_census_grow_stacks();
	if( gc_census_stack_cap == 0 ) return;
	k = gc_census_hash(t,frames,nframes) & (gc_census_stack_cap - 1);
	while( gc_census_stacks[k].samples ) {
		gc_census_stack *e = &gc_census_stacks[k];
		if( e->t == t && e->nframes == nframes && memcmp(e->frames,frames,nframes*sizeof(void*)) == 0 ) break;
		k = (k + 1) & (gc_census_stack_cap - 1);
	}
	gc_census_stack *e = &gc_census_stacks[k];
	if( e->samples == 0 ) {
		e->t = t;
		e->nframes = nframes;
		memcpy(e->frames,frames,nframes*sizeof(void*));
		gc_census_stack_count++;
	}
	e->samples += weight;
	e->bytes += (int64)weight * gc_census_every;
}

GC_COLD HL_PRIM void hl_gc_census_reset( void ) {
	gc_global_lock(true);
	if( gc_census_types ) memset(gc_census_types,0,gc_census_type_cap*sizeof(gc_census_type));
	if( gc_census_stacks ) memset(gc_census_stacks,0,gc_census_stack_cap*sizeof(gc_census_stack));
	gc_census_type_count = gc_census_stack_count = 0;
	gc_census_total = 0;
	gc_census_budget = 0;
	gc_global_lock(false);
}

/** Starts counting every allocation by type; when `every` > 0 also samples call stacks once per `every` allocated bytes (jittered). */
GC_COLD HL_PRIM void hl_gc_census_start( int every ) {
	gc_global_lock(true);
	gc_census_every = every < 0 ? 0 : every;
	gc_census_on = true;
	hl_alloc_blocked.why[HL_ALLOC_BLOCKED_CENSUS] = 1;
	gc_global_lock(false);
}

GC_COLD HL_PRIM void hl_gc_census_stop( void ) {
	gc_global_lock(true);
	gc_census_on = false;
	hl_alloc_blocked.why[HL_ALLOC_BLOCKED_CENSUS] = 0;
	gc_global_lock(false);
}

/* Dump paths are UTF-8. Windows fopen takes the ANSI code page instead, so a non-ASCII name would name another file there. */
static FILE *gc_fopen_utf8( const char *path, const char *mode ) {
#	ifdef HL_WIN
	wchar_t wide_mode[8];
	wchar_t *wide_path;
	FILE *f;
	int i, size = MultiByteToWideChar(CP_UTF8,0,path,-1,NULL,0);
	if( size <= 0 ) return NULL;
	for(i=0;mode[i] && i<7;i++) wide_mode[i] = (wchar_t)mode[i];
	wide_mode[i] = 0;
	wide_path = (wchar_t*)malloc(sizeof(wchar_t) * size);
	if( wide_path == NULL ) return NULL;
	MultiByteToWideChar(CP_UTF8,0,path,-1,wide_path,size);
	f = _wfopen(wide_path,wide_mode);
	free(wide_path);
	return f;
#	else
	return fopen(path,mode);
#	endif
}

GC_COLD static void gc_census_write_string( FILE *f, const uchar *s ) {
	fputc('"',f);
	while( s && *s ) {
		uchar c = *s++;
		if( c == '"' || c == '\\' ) { fputc('\\',f); fputc((char)c,f); }
		else if( c < 32 || c > 126 ) fputc('?',f);
		else fputc((char)c,f);
	}
	fputc('"',f);
}

GC_COLD static void gc_census_write_frame( FILE *f, void *addr ) {
	uchar out[512];
	int size = 512;
	uchar *name = hl_resolve_symbol(addr,out,&size);
	if( name == NULL ) {
		fprintf(f,"\"?\"");
		return;
	}
	gc_census_write_string(f,name);
}

#ifdef HL_GC_LIFETIME
#include "gc_lifetime.c"
#endif

/** Writes the census as JSON: exact per-type counts and sampled stacks (symbols resolved). Counting continues afterwards. */
GC_COLD HL_PRIM void hl_gc_census_dump( const char *filename ) {
	gc_census_type *types;
	gc_census_stack *stacks;
	int ntypes = 0, nstacks = 0, i, every;
	int64 total;
	FILE *f;
	gc_global_lock(true);
	types = (gc_census_type*)malloc(sizeof(gc_census_type) * (gc_census_type_count + 1));
	stacks = (gc_census_stack*)malloc(sizeof(gc_census_stack) * (gc_census_stack_count + 1));
	for(i=0;i<gc_census_type_cap;i++)
		if( gc_census_types[i].count && ntypes < gc_census_type_count ) types[ntypes++] = gc_census_types[i];
	for(i=0;i<gc_census_stack_cap;i++)
		if( gc_census_stacks[i].samples && nstacks < gc_census_stack_count ) stacks[nstacks++] = gc_census_stacks[i];
	every = gc_census_every;
	total = gc_census_total;
	gc_global_lock(false);
	f = gc_fopen_utf8(filename,"wb");
	if( f == NULL ) {
		free(types);
		free(stacks);
		hl_error("Failed to open file");
		return;
	}
	fprintf(f,"{\"every\":%d,\"allocations\":%lld,\"types\":[",every,(long long)total);
	for(i=0;i<ntypes;i++) {
		fprintf(f,"%s{\"type\":",i ? "," : "");
		gc_census_write_string(f,types[i].t ? hl_type_str(types[i].t) : USTR("(untyped)"));
		fprintf(f,",\"count\":%lld,\"bytes\":%lld}",(long long)types[i].count,(long long)types[i].bytes);
	}
	fprintf(f,"],\"stacks\":[");
	for(i=0;i<nstacks;i++) {
		int j;
		fprintf(f,"%s{\"type\":",i ? "," : "");
		gc_census_write_string(f,stacks[i].t ? hl_type_str(stacks[i].t) : USTR("(untyped)"));
		fprintf(f,",\"samples\":%lld,\"bytes\":%lld,\"frames\":[",(long long)stacks[i].samples,(long long)stacks[i].bytes);
		for(j=0;j<stacks[i].nframes;j++) {
			if( j ) fputc(',',f);
			gc_census_write_frame(f,stacks[i].frames[j]);
		}
		fprintf(f,"]}");
	}
	fprintf(f,"]}\n");
	fclose(f);
	free(types);
	free(stacks);
}

// Calls `callback` for every `interval`th allocation of each thread. The others stay in the thread's buffers, without a lock.
HL_API void hl_gc_set_profile_allocation_callback( void (*callback)(hl_type*,int,int,void*), int interval ) {
	gc_global_lock(true);
	gc_profile_sample_interval = callback ? interval : 0;
#	ifdef GC_TLAB
	// A thread allocating meanwhile may lose its own write or this one, which moves its first sample.
	for(int i=0;i<gc_threads.count;i++)
		*GC_TLAB_SAMPLE(gc_threads.threads[i]) = gc_profile_sample_interval;
#	endif
	gc_profile_allocation_callback = callback;
	hl_alloc_blocked.why[HL_ALLOC_BLOCKED_CALLBACK] = callback != NULL;
	gc_global_lock(false);
}

// Counts an allocation on the full path, and says whether it is the one to sample.
static bool gc_profile_sample_due( void ) {
	int interval = gc_profile_sample_interval;
#	ifdef GC_TLAB
	hl_thread_info *t = current_thread;
	if( t && t->gc_tlab ) {
		int64 *left = GC_TLAB_SAMPLE(t);
		if( --*left > 0 ) return false;
		*left = interval;
		return true;
	}
#	endif
	static HL_THREAD_VAR int count;
	if( ++count < interval ) return false;
	count = 0;
	return true;
}

// Bytes and blocks each owner class allocated since the last collection. Kept with allocation buffers or without.
static int64 gc_class_allocated[GC_PAGE_CLASSES];
static int64 gc_class_allocations[GC_PAGE_CLASSES];

#ifndef GC_TLAB
// Without allocation buffers (GC_DEBUG, GC_MEMCHK, no threads) compiled code always allocates through the collector.
HL_API bool hl_jit_alloc_supported( void ) { return false; }
HL_API bool hl_jit_alloc_prepare(hl_type *type, hl_jit_alloc_data *data) { (void)type; (void)data; return false; }
HL_API bool hl_c_alloc_supported( void ) { return false; }
HL_API bool hl_c_alloc_prepare(hl_type *type, hl_jit_alloc_data *data) { (void)type; (void)data; return false; }
#endif
#ifdef GC_TLAB
// Whether the thread may allocate from its buffers now.
static HL_INLINE bool gc_tlab_open( hl_thread_info *th ) {
	if( !hl_alloc_blocked.any ) return true;
	if( hl_alloc_blocked.why[HL_ALLOC_BLOCKED_FLAGS] | hl_alloc_blocked.why[HL_ALLOC_BLOCKED_CENSUS]
		| hl_alloc_blocked.why[HL_ALLOC_BLOCKED_TRACK] ) return false;
	// A blocking thread is not waited for, so a stopping world alone does not hold it.
	if( hl_alloc_blocked.why[HL_ALLOC_BLOCKED_WORLD] && !th->gc_blocking ) return false;
	// Allocation profiling holds back only the allocation it samples, which takes the full path to its callback.
	return !hl_alloc_blocked.why[HL_ALLOC_BLOCKED_CALLBACK] || *GC_TLAB_SAMPLE(th) > 1;
}

// Counts an allocation served from the buffers towards the next sample.
static HL_INLINE void gc_tlab_count_sample( hl_thread_info *th ) {
	if( hl_alloc_blocked.why[HL_ALLOC_BLOCKED_CALLBACK] ) --*GC_TLAB_SAMPLE(th);
}

// Shared policy for the ordinary allocator and its thin, ready-slot entry.
static HL_INLINE hl_thread_info *gc_tlab_thread( int size, int flags ) {
#ifdef HL_GC_LINES
	if( size <= 2048 && (flags & PAGE_KIND_MASK) != MEM_KIND_FINALIZER ) {
#else
	if( size <= GC_SIZES[GC_FIXED_PARTS-1] && (flags & PAGE_KIND_MASK) != MEM_KIND_FINALIZER ) {
#endif
		hl_thread_info *th = current_thread;
		// While a collection stops the world, a thread that allocates blocks on the slow path's lock, as compiled code's
		// inline allocation does on the same flag, rather than at its next buffer refill. The collecting thread holds the
		// lock and keeps its buffers.
		if( th && th->gc_tlab && gc_tlab_open(th) ) return th;
	}
	return NULL;
}

// GC_JIT_INLINE_ALLOC is centralized in gc_platform.h.

static void gc_tlab_describe_guards( hl_jit_alloc_data *data ) {
	// Every descriptor comes through here: compiled code counts allocations for profiling with it.
	data->sample_offset = (int)GC_TLAB_SAMPLE_OFFSET;
#define ADD_GUARD(value,bits,T) { \
	hl_jit_alloc_guard *g = &data->guards[data->nguards++]; \
	g->address = (void*)&(value); g->mask = (bits); g->bytes = sizeof(T); }
	HL_TLAB_COMPILED(ADD_GUARD)
#undef ADD_GUARD
}

static bool gc_tlab_alloc_prepare( hl_type *type, hl_jit_alloc_data *data, bool require_static_tls ) {
	if(type->kind != HOBJ) return false;
	hl_runtime_obj *rt = hl_get_obj_rt(type); // Layout only: methods remain lazy.
	// Compiled code zeroes the block word by word, so only the original classes (up to five words) are allocated inline.
	if(rt->nbindings || rt->size <= 0 || rt->size > GC_JIT_INLINE_MAX) return false;
	int rounded = rt->size + ((-rt->size) & (GC_ALIGN-1));
	memset(data,0,sizeof(*data));
	data->type = type; data->runtime = rt;
#ifdef HL_GC_LINES
	data->block = rounded;
	data->line_bitmap_bytes = GC_LINES_BITMAP_BYTES;
#else
	int part = GC_FIXED_PART(rounded);
	data->block = GC_SIZES[part];
#endif
#ifdef HL_TLAB_STATIC_TLS
	{
		intptr_t tls = (intptr_t)((uintptr_t)&current_thread - (uintptr_t)__builtin_thread_pointer());
		if(tls < (-2147483647-1) || tls > 2147483647) return false;
		data->tls_offset = (int)tls;
	}
#else
	if( require_static_tls ) return false;
#endif
	// An owner's objects live in the owner's pages, so they use that owner's slots. The class is fixed when the module
	// registers, before it is compiled. Without a class of its own the type allocates through the helper.
	int oc = 0;
	if( type->gc_owner != NULL ) {
		oc = gc_owner_class_lookup(type->gc_owner);
		if( oc < 0 ) return false;
	}
#ifdef HL_GC_LINES
	data->slot_offset = (oc * GC_TLAB_SLOTS + (rt->hasPtr ? MEM_KIND_DYNAMIC : MEM_KIND_NOPTR)) * sizeof(gc_tlab_slot);
#else
	data->slot_offset = (oc * GC_TLAB_SLOTS + ((part << PAGE_KIND_BITS) | (rt->hasPtr ? MEM_KIND_DYNAMIC : MEM_KIND_NOPTR))) * sizeof(gc_tlab_slot);
#endif
	gc_tlab_describe_guards(data);
	return true;
}

/* macOS ARM64 has no static TLS offset, so its JIT reads `hl_gc_sole_tlab` instead: objects are allocated inline while
   the program has one thread. */
#if defined(GC_TLAB) && !defined(HL_TLAB_STATIC_TLS) && defined(__APPLE__) && defined(__aarch64__)
#	define GC_JIT_SOLE_ALLOC
#endif

/** Whether JIT-compiled code can allocate objects and integer boxes inline on any thread (see GC_JIT_INLINE_ALLOC). */
HL_API bool hl_jit_alloc_supported( void ) {
#ifdef GC_JIT_INLINE_ALLOC
	return true;
#else
	return false;
#endif
}

HL_API bool hl_jit_alloc_prepare(hl_type *type, hl_jit_alloc_data *data) {
#if defined(GC_JIT_INLINE_ALLOC)
	return gc_tlab_alloc_prepare(type, data, true);
#elif defined(GC_JIT_SOLE_ALLOC)
	return gc_tlab_alloc_prepare(type, data, false);
#else
	(void)type; (void)data;
	return false;
#endif
}

/** Whether C/AOT code can allocate inline from thread-local buffers (see gc_inline.h). */
HL_API bool hl_c_alloc_supported( void ) {
	return true;
}

HL_API bool hl_c_alloc_prepare(hl_type *type, hl_jit_alloc_data *data) {
	return gc_tlab_alloc_prepare(type, data, false);
}

static HL_INLINE void gc_tlab_clear( unsigned char *ptr, int size, int flags, int block ) {
	if( flags & MEM_ZERO ) {
#ifdef GC_ALLOC_FAST_SUPPORTED
		if( gc_alloc_fast && block <= 5 * (int)sizeof(uintptr_t) ) {
			// The fixed classes contain at most five words. Explicit stores keep the compiler from turning a tiny loop into a memset call.
			uintptr_t *words = (uintptr_t*)ptr;
			words[0] = 0;
			if( block > (int)sizeof(uintptr_t) ) words[1] = 0;
			if( block > 2 * (int)sizeof(uintptr_t) ) words[2] = 0;
			if( block > 3 * (int)sizeof(uintptr_t) ) words[3] = 0;
			if( block > 4 * (int)sizeof(uintptr_t) ) words[4] = 0;
		} else
#endif
		{
			MZERO(ptr,block);
		}
	} else if( MEM_HAS_PTR(flags) && block != size ) {
		MZERO(ptr+size,block-size); // erase possible pointers after data
	}
}

// A small allocation out of the thread's buffer; an empty buffer is refilled under the global lock, which is also
// where the collection trigger is checked and where the reserved bytes are counted.
static void *gc_tlab_alloc( hl_thread_info *th, int size, int flags, int oc ) {
	int kind = flags & PAGE_KIND_MASK;
	int rounded = size + ((-size) & (GC_ALIGN - 1));
#ifdef HL_GC_LINES
	int block = rounded;
	int index = oc * GC_TLAB_SLOTS + kind;
	gc_tlab_slot *slot = (gc_tlab_slot*)th->gc_tlab + index;
	if( slot->cur > slot->end )
		hl_fatal("GC allocation buffer overran its run");
	if( (size_t)(slot->end - slot->cur) < (size_t)block ) {
		gc_tlab_stash **stashes = GC_TLAB_STASHES(th);
		gc_tlab_stash *stash = stashes[index];
		int found = -1;
		if( stash && stash->epoch == gc_tlab_epoch ) {
			for(int i=stash->next;i<stash->count;i++) {
				if( (size_t)(stash->end[i] - stash->start[i]) >= (size_t)block ) {
					found = i;
					break;
				}
			}
		}
		if( found >= 0 ) {
			slot->cur = stash->start[found];
			slot->end = stash->end[found];
			if( found != stash->next ) {
				stash->start[found] = stash->start[stash->next];
				stash->end[found] = stash->end[stash->next];
			}
			stash->next++;
		} else {
			int min_units = ((block >> GC_ALIGN_BITS) + GC_LINE_GRANULES - 1) & ~(GC_LINE_GRANULES - 1);
			int want_units = GC_TLAB_RUN >> GC_ALIGN_BITS;
			unsigned char *rstart[GC_TLAB_STASH + 1], *rend[GC_TLAB_STASH + 1];
			int total_units = 0;
			gc_global_lock(true);
			if( GC_TLAB_FREES(th)->count ) gc_free_batch_flush(th);
			gc_check_mark();
			gc_tlab_note_used(th,index);
			int nruns = gc_allocator_alloc_line_runs(oc,kind,min_units,want_units,GC_TLAB_STASH + 1,rstart,rend,&total_units);
			int64 got_bytes = (int64)total_units << GC_ALIGN_BITS;
			gc_stats.allocation_count += total_units >> 2;
			gc_stats.total_requested += got_bytes;
			gc_stats.total_allocated += got_bytes;
			gc_class_allocations[oc] += total_units >> 2;
			gc_class_allocated[oc] += got_bytes;
			slot->cur = rstart[0];
			slot->end = rend[0];
			if( nruns > 1 ) {
				if( stash == NULL ) {
					stash = (gc_tlab_stash*)calloc(1,sizeof(gc_tlab_stash));
					if( stash == NULL ) out_of_memory("thread allocation buffers");
					stashes[index] = stash;
				}
				stash->epoch = gc_tlab_epoch;
				stash->next = 0;
				stash->count = nruns - 1;
				for(int i=1;i<nruns;i++) {
					stash->start[i - 1] = rstart[i];
					stash->end[i - 1] = rend[i];
				}
			} else if( stash != NULL )
				stash->next = stash->count = 0;
			gc_global_lock(false);
		}
	}
	unsigned char *ptr = slot->cur;
	slot->cur = ptr + block;
	gc_lines_mark_extent(ptr,block);
	gc_tlab_clear(ptr,size,flags,block);
	return ptr;
#else
	int part = GC_FIXED_PART(rounded);
	int block = GC_SIZES[part];
	int index = oc * GC_TLAB_SLOTS + ((part << PAGE_KIND_BITS) | kind);
	gc_tlab_slot *slot = (gc_tlab_slot*)th->gc_tlab + index;
	if( !gc_tlab_fixed_available(slot) ) {
		// A buffer is refilled only once it is exactly used up (or emptied by a collection); a cursor past its end
		// means blocks were handed out that the free lists never reserved.
		if( slot->cur != slot->end )
			hl_fatal("GC allocation buffer overran its run");
		gc_tlab_stash **stashes = GC_TLAB_STASHES(th);
		gc_tlab_stash *stash = stashes[index];
		if( stash && stash->epoch == gc_tlab_epoch && stash->next < stash->count ) {
			slot->cur = stash->start[stash->next];
			slot->end = stash->end[stash->next];
			stash->next++;
		} else {
			int got;
			unsigned char *run;
			unsigned char *grown = &GC_TLAB_USED(th)->grown[index];
			bool waited = gc_global_lock_take();
			if( GC_TLAB_FREES(th)->count ) gc_free_batch_flush(th);
			gc_check_mark();
			gc_tlab_note_used(th,index);
			if( waited && *grown < GC_TLAB_GROW_MAX ) (*grown)++;
			int want = (GC_TLAB_RUN << *grown) / block, stashed = *grown ? GC_TLAB_STASH_GROWN : GC_TLAB_STASH;
			run = (unsigned char*)gc_allocator_alloc_run(oc,part,kind,want,&got,true);
			gc_stats.allocation_count += got;
			gc_stats.total_requested += (int64)got * block;
			gc_stats.total_allocated += (int64)got * block;
			gc_class_allocations[oc] += got;
			gc_class_allocated[oc] += (int64)got * block;
			slot->cur = run;
			slot->end = run + got * block;
			if( got < want ) {
				if( stash == NULL ) {
					stash = (gc_tlab_stash*)calloc(1,sizeof(gc_tlab_stash));
					if( stash == NULL ) out_of_memory("thread allocation buffers");
					stashes[index] = stash;
				}
				stash->epoch = gc_tlab_epoch;
				stash->next = stash->count = 0;
				int total = got;
				while( total < want && stash->count < stashed ) {
					unsigned char *more = (unsigned char*)gc_allocator_alloc_run(oc,part,kind,want - total,&got,false);
					if( more == NULL )
						break;
					gc_stats.allocation_count += got;
					gc_stats.total_requested += (int64)got * block;
					gc_stats.total_allocated += (int64)got * block;
					gc_class_allocations[oc] += got;
					gc_class_allocated[oc] += (int64)got * block;
					stash->start[stash->count] = more;
					stash->end[stash->count] = more + got * block;
					stash->count++;
					total += got;
				}
			} else if( stash != NULL )
				stash->next = stash->count = 0;
			gc_global_lock(false);
		}
	}
	unsigned char *ptr = slot->cur;
	slot->cur += block;
	gc_tlab_clear(ptr,size,flags,block);
	return ptr;
#endif
}
#endif

// Keeps a function out of its callers' frames: the allocation slow path, and the census's stack wipe on every target.
#if defined(HL_VCC)
# define GC_ALLOC_NOINLINE __declspec(noinline)
#elif defined(HL_GCC) || defined(HL_CLANG)
# define GC_ALLOC_NOINLINE __attribute__((noinline))
#else
# define GC_ALLOC_NOINLINE
#endif

static const uchar gc_stack_overflow_msg[] = USTR("Stack overflow");
static vdynamic gc_stack_overflow_exn_val;
static vdynamic *gc_stack_overflow_exn = NULL;

HL_NO_RETURN( void hl_throw_stack_overflow( void ) );
void hl_throw_stack_overflow( void ) {
	if( gc_stack_overflow_exn != NULL )
		hl_throw(gc_stack_overflow_exn);
	hl_error("Stack overflow");
}

#if defined(HL_WIN_DESKTOP) && defined(HL_THREADS)
/*
	An allocation that needs the global lock starts only with this much stack left (clamped to a quarter of the thread's
	stack so small-stack threads keep most of their depth). A stack overflow inside the collector or the allocator would
	leave the lock held (the exception unwinds past gc_global_lock(false)) and its structures half updated: every other
	thread then blocks at its next allocation. Below the margin the allocation fails first with the pre-allocated
	immortal "Stack overflow" exception, without allocating or taking any lock.
*/
#define GC_STACK_MARGIN (256 << 10)
HL_THREAD_STATIC_VAR uintptr_t gc_stack_floor = 0;
static void gc_check_stack( void ) {
	char here;
	if( !gc_stack_overflow_exn ) return;
	if( !gc_stack_floor ) {
		ULONG_PTR low, high;
		GetCurrentThreadStackLimits(&low,&high);
		size_t stack_size = (uintptr_t)high > (uintptr_t)low ? (size_t)((uintptr_t)high - (uintptr_t)low) : 0;
		size_t margin = stack_size / 4;
		if( margin > (size_t)GC_STACK_MARGIN ) margin = (size_t)GC_STACK_MARGIN;
		gc_stack_floor = (uintptr_t)low + margin;
	}
	if( (uintptr_t)&here >= gc_stack_floor ) return;
	hl_throw(gc_stack_overflow_exn);
}
#else
#define gc_check_stack()
#endif

static HL_INLINE bool gc_type_is_unrewritable( hl_type *t ) {
	if( !t ) return true;
	if( t->kind == HVIRTUAL ) return true;
	if( t->mark_bits && t->kind != HFUN ) return false;
	if( t == &hlt_array_storage ) return false;
	if( t->kind == HFUN ) return false;
	if( t->kind == HBYTES || t->kind == HDYN || t->kind == HTYPE || t->kind == HREF ||
		t->kind == HABSTRACT || t->kind == HNULL || t->kind == HMETHOD ) return false;
	return true;
}

static HL_INLINE void gc_note_alloc_type( void *ptr, hl_type *t, int kind ) {
	if( kind != MEM_KIND_DYNAMIC ) return;
	if( gc_type_is_unrewritable(t) ) {
		gc_pheader *ph = GC_GET_PAGE(ptr);
		if( ph && !ph->has_unrewritable )
			ph->has_unrewritable = 1;
	}
}

// Zeroes a block just allocated. A block over many system pages has their memory asked for at once: touching it instead takes
// a fault for every page, which costs more than the zeroing. Every byte is about to be written, so this maps nothing unused.
static void gc_zero_block( void *ptr, int size ) {
	if( size >= GC_PAGE_SIZE && gc_vm_prefault(ptr,(size_t)size) ) {
		// A large block has a new mapping to itself, which the system zeroed.
		if( size >= GC_LARGE_BLOCK ) return;
	}
	MZERO(ptr,size);
}

#ifdef GC_ALLOC_FAST_SUPPORTED
// Keep special allocation modes and refill bookkeeping out of the small-allocation entry's stack frame.
static GC_ALLOC_NOINLINE void *gc_alloc_gen_owner_full( hl_type *t, int size, int flags, void *owner ) {
#else
void *hl_gc_alloc_gen_owner( hl_type *t, int size, int flags, void *owner ) {
#endif
	void *ptr;
	int time = 0;
	int allocated = 0;
	int census_sample = 0;
	if( size == 0 )
		return NULL;
	if( size < 0 )
		hl_error_kind(HL_ERROR_INVALID_LENGTH, "Invalid allocation size");
	gc_check_stack();
	// Owned allocations take the same paths as unowned ones, in their owner's pages. An owner that is not
	// registered yet (-1) registers under the lock below.
	int oc = owner == NULL
		? (((flags & PAGE_KIND_MASK) == MEM_KIND_DYNAMIC && gc_type_is_unrewritable(t)) ? GC_UNREWRITABLE_CLASS : 0)
		: gc_owner_class_lookup(owner);
#	ifdef GC_TLAB
	hl_thread_info *th = oc < 0 ? NULL : gc_tlab_thread(size,flags);
	if( th ) {
		ptr = gc_tlab_alloc(th,size,flags,oc);
		gc_tlab_count_sample(th);
		gc_note_alloc_type(ptr,t,flags & PAGE_KIND_MASK);
		return ptr;
	}
#	endif
	gc_global_lock(true);
	gc_free_batch_flush_own();
	gc_check_mark();
	if( oc < 0 ) oc = gc_owner_class_register(owner);
#	ifdef GC_MEMCHK
	size += HL_WSIZE;
#	endif
	if( gc_flags & GC_PROFILE ) time = TIMESTAMP();
	{
		allocated = size;
		gc_stats.allocation_count++;
		gc_stats.total_requested += size;
#		ifdef GC_PRINT_ALLOCS_SIZES
#		define MAX_WORDS 16
		static int SIZE_CATEGORIES[MAX_WORDS] = {0};
		static int LARGE_BLOCKS[33] = {0};
		int wsize = (size + sizeof(void*) - 1) & ~(sizeof(void*)-1);
		if( wsize < MAX_WORDS * sizeof(void*) )
			SIZE_CATEGORIES[wsize/sizeof(void*)]++;
		else {
			int k = 0;
			while( size > (1<<k) && k < 20 ) {
				k++;
			}
			LARGE_BLOCKS[k]++;
		}
		if( (gc_stats.allocation_count & 0xFFFF) == 0 ) {
			int i;
			for(i=0;i<MAX_WORDS;i++)
				if( SIZE_CATEGORIES[i] )
					printf("%d=%.1f ",i*sizeof(void*),(SIZE_CATEGORIES[i] * 100.) / gc_stats.allocation_count);
			for(i=0;i<33;i++)
				if( LARGE_BLOCKS[i] )
					printf("%d=%.2f ",1<<i,(LARGE_BLOCKS[i] * 100.) / gc_stats.allocation_count);
			printf("%d\n",gc_stats.allocation_count);
		}
#		endif
		ptr = gc_allocator_alloc(&allocated,flags & PAGE_KIND_MASK,oc);
		if( ptr == NULL ) {
			if( allocated < 0 ) {
				gc_global_lock(false);
				hl_error_kind(HL_ERROR_INVALID_LENGTH, "Required memory allocation too big");
			}
			hl_fatal("TODO");
		}
		gc_stats.total_allocated += allocated;
		gc_class_allocations[oc]++;
		gc_class_allocated[oc] += allocated;
#ifdef HL_GC_LIFETIME
		lifetime_record(ptr);
#endif
		if( gc_census_on ) {
			gc_census_count(t,allocated);
			if( gc_census_every > 0 ) {
				// sample by allocated bytes with a jittered interval so periodic allocation patterns cannot alias
				gc_census_budget -= allocated;
				while( gc_census_budget <= 0 ) {
					gc_census_rng ^= gc_census_rng << 13;
					gc_census_rng ^= gc_census_rng >> 17;
					gc_census_rng ^= gc_census_rng << 5;
					gc_census_budget += gc_census_every / 2 + (gc_census_rng % (unsigned int)gc_census_every) + 1;
					census_sample++;
				}
			}
		}
	}
	if( gc_flags & GC_PROFILE ) gc_stats.alloc_time += TIMESTAMP() - time;
#	ifdef GC_DEBUG
	memset(ptr,0xCD,allocated);
#	endif
	if( flags & MEM_ZERO )
		gc_zero_block(ptr,allocated);
	else if( MEM_HAS_PTR(flags) && allocated != size )
		MZERO((char*)ptr+size,allocated-size); // erase possible pointers after data
#	ifdef GC_MEMCHK
	memset((char*)ptr+(allocated - HL_WSIZE),0xEE,HL_WSIZE);
#	endif
	gc_global_lock(false);
	if( census_sample && hl_get_thread() != NULL ) {
		void *frames[CENSUS_FRAMES + 4];
		int n = hl_setup.capture_stack ? hl_setup.capture_stack(frames,CENSUS_FRAMES + 4) : 0;
		int skip = 0;
		if( n - skip > CENSUS_FRAMES ) n = skip + CENSUS_FRAMES;
		gc_global_lock(true);
		if( gc_census_on ) gc_census_sample(t,frames + skip,n - skip,census_sample);
		gc_global_lock(false);
	}
	void (*allocation_callback)(hl_type*,int,int,void*) = gc_profile_allocation_callback;
	if( allocation_callback && gc_profile_sample_due() ) {
#if defined(HL_WIN) && !defined(__GNUC__)
		allocation_callback(t,size,allocated,_ReturnAddress());
#else
		allocation_callback(t,size,allocated,__builtin_return_address(0));
#endif
	}
	hl_track_call(HL_TRACK_ALLOC, on_alloc(t,size,flags,ptr));
	gc_note_alloc_type(ptr,t,flags & PAGE_KIND_MASK);
	return ptr;
}

#ifdef GC_ALLOC_FAST_SUPPORTED
void *hl_gc_alloc_gen_owner( hl_type *t, int size, int flags, void *owner ) {
	if( gc_alloc_fast && size > 0 ) {
		int oc = owner == NULL
			? (((flags & PAGE_KIND_MASK) == MEM_KIND_DYNAMIC && gc_type_is_unrewritable(t)) ? GC_UNREWRITABLE_CLASS : 0)
			: gc_owner_class_lookup(owner);
		hl_thread_info *th = oc < 0 ? NULL : gc_tlab_thread(size,flags);
		if( th ) {
			int kind = flags & PAGE_KIND_MASK;
			int rounded = size + ((-size) & (GC_ALIGN - 1));
#ifdef HL_GC_LINES
			int block = rounded;
			int index = oc * GC_TLAB_SLOTS + kind;
			gc_tlab_slot *slot = (gc_tlab_slot*)th->gc_tlab + index;
			unsigned char *ptr = slot->cur;
			if( (size_t)(slot->end - ptr) >= (size_t)block ) {
				slot->cur = ptr + block;
				gc_lines_mark_extent(ptr,block);
				gc_tlab_clear(ptr,size,flags,block);
				gc_tlab_count_sample(th);
				gc_note_alloc_type(ptr,t,kind);
				return ptr;
			}
			gc_tlab_stash *stash = GC_TLAB_STASHES(th)[index];
			if( stash && stash->epoch == gc_tlab_epoch && stash->next < stash->count ) {
				unsigned char *s = stash->start[stash->next];
				unsigned char *e = stash->end[stash->next];
				if( (size_t)(e - s) >= (size_t)block ) {
					slot->cur = s + block;
					slot->end = e;
					stash->next++;
					gc_lines_mark_extent(s,block);
					gc_tlab_clear(s,size,flags,block);
					gc_tlab_count_sample(th);
					gc_note_alloc_type(s,t,kind);
					return s;
				}
			}
#else
			int part = GC_FIXED_PART(rounded);
			int block = GC_SIZES[part];
			int index = oc * GC_TLAB_SLOTS + ((part << PAGE_KIND_BITS) | kind);
			gc_tlab_slot *slot = (gc_tlab_slot*)th->gc_tlab + index;
			unsigned char *ptr = slot->cur;
			if( gc_tlab_fixed_available(slot) ) {
				slot->cur = ptr + block;
				gc_tlab_clear(ptr,size,flags,block);
				gc_tlab_count_sample(th);
				gc_note_alloc_type(ptr,t,kind);
				return ptr;
			}
			// A used-up buffer moves to its next stashed run without the lock: on a fragmented heap most refills are these.
			gc_tlab_stash *stash = GC_TLAB_STASHES(th)[index];
			if( ptr == slot->end && stash && stash->epoch == gc_tlab_epoch && stash->next < stash->count ) {
				ptr = stash->start[stash->next];
				slot->end = stash->end[stash->next];
				stash->next++;
				slot->cur = ptr + block;
				gc_tlab_clear(ptr,size,flags,block);
				gc_tlab_count_sample(th);
				gc_note_alloc_type(ptr,t,kind);
				return ptr;
			}
#endif
		}
	}
	// Empty runs, profiling/census/tracking, unregistered owners, finalizers and invalid sizes use the full path.
	return gc_alloc_gen_owner_full(t,size,flags,owner);
}

#endif

void *hl_gc_alloc_gen( hl_type *t, int size, int flags ) {
	return hl_gc_alloc_gen_owner(t,size,flags,t == NULL ? NULL : t->gc_owner);
}


/* The owner whose pages hold `block`, or NULL for the collector's own pages and the shared overflow class. */
HL_API void *hl_gc_owner_of( void *block ) {
	gc_pheader *ph = GC_GET_PAGE(block);
	if( !ph || !INPAGE(block,ph) || ph->owner_class == 0 || ph->owner_class > GC_OWNER_CLASSES ) return NULL;
	void *owner = gc_owner_table[ph->owner_class];
	return owner == GC_RETIRED_OWNER ? NULL : owner;
}

// -------------------------  MARKING ----------------------------------------------------------

typedef struct {
	void **cur;
	void **end;
	int size;
} gc_mstack;

typedef struct {
	gc_mstack stack;
	bool has_work;
	int mark_count;
	hl_thread *tid;
} gc_mthread;

static float gc_mark_threshold = 0.2f;

// A major collection also waits for at least this much allocation, so a small live heap is not re-marked after every
// few megabytes of garbage. Large heaps are unaffected: 20% of them is already above it.
static int64 gc_min_trigger_bytes = 64 << 20;

// Until the program or HL_GC_MIN_TRIGGER sets that least trigger, a compiled or JIT program (gc_small_program) scales its
// floor with what the last full collection found alive instead of holding 64 MB of garbage around a tiny live set:
// it starts at GC_SMALL_FLOOR (4 MB) and rises by GC_SMALL_LIVE_MULT (6) bytes per byte alive so full marks stay amortized.
// Where young collections can take over once marks cost much (gc_young_small_triggers), it plateaus at GC_SMALL_TRIGGER
// (24 MB) from 4 MB through GC_SMALL_LIVE (32 MB) alive so a passing structure does not raise the peak after it, then
// rises by two bytes per byte alive to gc_min_trigger_bytes. Without young collections it rises straight to
// gc_min_trigger_bytes (~10.7 MB alive) so medium live heaps do not pay extra full marks.
#define GC_SMALL_FLOOR (4 << 20)
#define GC_SMALL_TRIGGER (24 << 20)
#define GC_SMALL_LIVE (32 << 20)
#define GC_SMALL_LIVE_MULT 6
static bool gc_min_trigger_adapts = true;
static bool gc_small_program = false;
static int64 gc_small_trigger = GC_SMALL_FLOOR;

// When positive, a collection starts once the bytes allocated since the last one exceed this multiple of what the last one
// found alive, instead of a fraction of the heap. The heap keeps the pages a collection frees, so a heap-sized trigger lets
// a growing live set drag ever more garbage along; a live-sized one bounds the peak at about (1 + ratio) times live.
static double gc_live_ratio = 0;

// When positive, a collection starts once what the last one found alive and what was allocated since come to this many bytes,
// however the two divide: a fixed trigger collects early while little is alive, when it frees the least memory for its time,
// and late when much is, where the peak is. Past it the live ratio and the least trigger decide.
static double gc_heap_target = 0;

// What the last major collection found alive, in bytes (measured only when `gc_live_ratio` or `gc_heap_target` is set).
static int64 gc_live_bytes = 0;
// The bytes of the blocks marked after the last mark, counted for young collections and HL_GC_MEASURE only.
static int64 gc_marked_bytes = 0;
static gc_mstack global_mark_stack = {0};
static int gc_mark_threads = GC_MAX_MARK_THREADS < 4 ? GC_MAX_MARK_THREADS : 4; // the threads there are
// A heap under this many bytes is marked on GC_SMALL_MARK_THREADS at most: more threads spend processor time on so short a
// mark and do not end it sooner. HL_GC_THREADS sets the number for every heap.
#define GC_SMALL_MARK_HEAP (128 << 20)
#define GC_SMALL_MARK_THREADS 4
static int gc_small_mark_threads = GC_SMALL_MARK_THREADS;
static gc_mthread mark_threads[GC_MAX_MARK_THREADS] = {0};
static unsigned char mark_threads_active = 0;
typedef char gc_mark_threads_fit_the_mask[GC_MAX_MARK_THREADS <= 8 ? 1 : -1];
static int mark_threads_pending = 0;
static bool mark_threads_started = false;
#ifdef HL_THREADS
static void mark_thread_main( void *param );
static gc_mutex_t mark_sync_mutex = GC_MUTEX_INIT;
static gc_mutex_t mark_work_mutex = GC_MUTEX_INIT;
static gc_cond_t mark_start_cv = GC_COND_INIT;
static gc_cond_t mark_done_cv = GC_COND_INIT;
static gc_cond_t mark_work_cv = GC_COND_INIT;
static void gc_mark_sync_init( void ) {
	gc_mutex_init(&mark_sync_mutex);
	gc_cond_init(&mark_start_cv);
	gc_cond_init(&mark_done_cv);
	gc_mutex_init(&mark_work_mutex);
	gc_cond_init(&mark_work_cv);
}
static void mark_sync_lock( void ) { gc_mutex_lock(&mark_sync_mutex); }
static void mark_sync_unlock( void ) { gc_mutex_unlock(&mark_sync_mutex); }
static void mark_start_wait( void ) { gc_cond_wait(&mark_start_cv, &mark_sync_mutex); }
static void mark_start_broadcast( void ) { gc_cond_broadcast(&mark_start_cv); }
static void mark_done_wait( void ) { gc_cond_wait(&mark_done_cv, &mark_sync_mutex); }
static void mark_done_signal( void ) { gc_cond_signal(&mark_done_cv); }
static void mark_work_lock( void ) { gc_mutex_lock(&mark_work_mutex); }
static void mark_work_unlock( void ) { gc_mutex_unlock(&mark_work_mutex); }
static void mark_work_wait( void ) { gc_cond_wait(&mark_work_cv, &mark_work_mutex); }
static void mark_work_signal( void ) { gc_cond_signal(&mark_work_cv); }
static void mark_work_broadcast( void ) { gc_cond_broadcast(&mark_work_cv); }
static void gc_configure_mark_threads( void );
static void gc_ensure_mark_threads( void ) {
	mark_sync_lock();
	gc_configure_mark_threads();
	if( gc_mark_threads <= 1 ) {
		mark_sync_unlock();
		return;
	}
	if( !mark_threads_started ) {
		mark_threads_started = true;
		mark_threads_active = 0;
		mark_threads_pending = 0;
		for(int i = 0; i < gc_mark_threads; i++) {
			gc_mthread *t = &mark_threads[i];
			t->has_work = false;
			t->tid = hl_thread_start(mark_thread_main, (void*)(int_val)i, false);
		}
	}
	mark_sync_unlock();
}
#endif
static void (* volatile gc_parallel_fn)( int tid, void *ctx ) = NULL;
static void * volatile gc_parallel_ctx = NULL;
static void gc_run_parallel( void (*fn)(int tid, void *ctx), void *ctx ) {
#ifdef HL_THREADS
	if( gc_mark_threads > 1 ) {
		gc_ensure_mark_threads();
		gc_parallel_fn = fn;
		gc_parallel_ctx = ctx;
		mark_sync_lock();
		mark_threads_active = (unsigned char)((1 << gc_mark_threads) - 1);
		mark_threads_pending = gc_mark_threads;
		for(int i = 0; i < gc_mark_threads; i++)
			mark_threads[i].has_work = true;
		mark_start_broadcast();
		while( mark_threads_pending > 0 )
			mark_done_wait();
		mark_sync_unlock();
		gc_parallel_fn = NULL;
		gc_parallel_ctx = NULL;
		return;
	}
#endif
	fn(0, ctx);
}

#define GC_STACK_BEGIN(st) register void **__current_stack = (st)->cur; gc_mstack *__current_mstack = st;
#define GC_STACK_END() __current_mstack->cur = __current_stack;
#define GC_STACK_RESUME() __current_stack = __current_mstack->cur;
#define GC_STACK_COUNT(st) ((st)->size - ((st)->end - (st)->cur) - 1)

#define GC_PUSH_GEN(ptr,page) \
	if( MEM_HAS_PTR((page)->page_kind) ) { \
		if( __current_stack == __current_mstack->end ) { __current_mstack->cur = __current_stack; __current_stack = hl_gc_mark_grow(__current_mstack); } \
		*__current_stack++ = ptr; \
	}

#ifdef HL_THREADS
#	define GC_THREADS 1
#else
#	define GC_THREADS 0
#endif

HL_PRIM void **hl_gc_mark_grow( gc_mstack *stack ) {
	int nsize = stack->size ? (((stack->size * 3) >> 1) & ~1) : 256;
	void **nstack = (void**)malloc(sizeof(void**) * nsize);
	void **base_stack = stack->end - stack->size;
	int avail = (int)(stack->cur - base_stack);
	if( nstack == NULL ) {
		out_of_memory("markstack");
		return NULL;
	}
	memcpy(nstack, base_stack, avail * sizeof(void*));
	free(base_stack);
	stack->size = nsize;
	stack->end = nstack + nsize;
	stack->cur = nstack + avail;
	if( avail == 0 )
		*stack->cur++ = 0;
	return stack->cur;
}

// Stop-the-world marking with one worker has no competing bitmap writers.
static bool gc_mark_serial = false;
#define GC_SERIAL_MARK (gc_mark_serial && gc_mark_threads == 1)

static HL_INLINE bool atomic_bit_set( unsigned char *addr, unsigned char bitmask ) {
	if( GC_MAX_MARK_THREADS <= 1 || GC_SERIAL_MARK ) {
		unsigned char v = *addr;
		bool b = (v & bitmask) == 0;
		if( b ) *addr = v | bitmask;
		return b;
	}
	/* During a mark, bits only go from 0 to 1: a block already marked, as most shared ones are by the time they are
	 * reached again, is seen by a plain read, which skips the locked instruction. A stale 0 only falls through to it. */
	if( (*(volatile unsigned char*)addr & bitmask) != 0 ) return false;
#	if defined(HL_VCC)
	return ((unsigned)InterlockedOr8((char*)addr,(char)bitmask) & bitmask) == 0;
#	elif defined(HL_CLANG) || defined(HL_GCC)
	return (__sync_fetch_and_or(addr,bitmask) & bitmask) == 0;
#	else
	hl_fatal("Not implemented");
	return false;
#	endif
}

/*
	Work the mark threads share. Each marks from a stack of its own; one that runs out waits here, and a busy one that sees
	it waiting gives away the oldest half of its stack, the blocks nearest the roots, which lead to the most work. A mark is
	over once every thread waits and nothing is left: a thread gives work away only while it is not waiting, and takes some
	and stops waiting under one take of the lock, so that state is final. The lock is held to link or unlink one chunk.
	A thread that finds nothing for some microseconds sleeps on `mark_work` until work is given or the mark is over: a
	structure that is followed one block at a time keeps a single thread busy, and the others off the processors.
*/
#define GC_MARK_CHUNK 512
// Between two looks at whether a thread waits, in blocks.
#define GC_MARK_SHARE_EVERY 64
// The collecting thread marks alone up to this many blocks, and wakes the mark threads only for a graph larger than that:
// most young collections mark less, and waking the threads and waiting for them to sleep again takes longer than such a
// mark does. A multiple of GC_MARK_SHARE_EVERY.
#define GC_MARK_SOLO_BLOCKS 8192
// GC_MARK_SOLO_BLOCKS, or 0 to hand every mark to the mark threads at once (HL_GC_THREADS asked for a number of them).
static int gc_mark_solo_blocks = GC_MARK_SOLO_BLOCKS;
// The count at which gc_flush_mark stops and leaves the rest on its stack. Set only while the collecting thread marks
// alone, with the mark threads idle.
static int gc_mark_solo_limit = 0;

static HL_INLINE void gc_mark_push( gc_mstack *stack, void *block ) {
	if( stack->cur == stack->end ) stack->cur = hl_gc_mark_grow(stack);
	*stack->cur++ = block;
}
// How often a thread without work looks for some before it sleeps, pausing in between.
#define GC_MARK_IDLE_SPINS 256
typedef struct gc_mark_chunk {
	struct gc_mark_chunk *next;
	int count;
	void *items[GC_MARK_CHUNK];
} gc_mark_chunk;
static struct {
	int threads; // that take part in this mark
	volatile int lock;
	volatile int waiting; // threads without work
	volatile int chunks; // on the work list
	volatile int asleep; // of the waiting threads
	gc_mark_chunk *work;
	gc_mark_chunk *spare;
} gc_mark_pool = {0};

#ifdef HL_THREADS
static HL_INLINE int gc_mark_load( volatile int *value ) {
#	if defined(__GNUC__)
	return __atomic_load_n(value,__ATOMIC_RELAXED);
#	else
	return *value;
#	endif
}

// Changed under the pool's lock, read without it.
static HL_INLINE void gc_mark_store( volatile int *value, int v ) {
#	if defined(__GNUC__)
	__atomic_store_n(value,v,__ATOMIC_RELAXED);
#	else
	*value = v;
#	endif
}

static void gc_mark_pool_lock( void ) {
	int spins = 0;
#	if defined(HL_VCC)
	while( InterlockedExchange((volatile LONG*)&gc_mark_pool.lock,1) != 0 )
#	else
	while( __atomic_exchange_n(&gc_mark_pool.lock,1,__ATOMIC_ACQUIRE) != 0 )
#	endif
		while( gc_mark_load(&gc_mark_pool.lock) ) {
			gc_cpu_pause();
			if( ++spins >= GC_STOP_SPINS ) {
				gc_stop_yield();
				spins = 0;
			}
		}
}

static void gc_mark_pool_unlock( void ) {
#	if defined(HL_VCC)
	InterlockedExchange((volatile LONG*)&gc_mark_pool.lock,0);
#	else
	__atomic_store_n(&gc_mark_pool.lock,0,__ATOMIC_RELEASE);
#	endif
}

// Wakes one sleeping mark thread for a chunk just given, or all of them once the mark is over. A thread going to sleep
// counts itself first and then looks at the pool again, so either it sees the change or this sees it.
static void gc_mark_pool_wake( bool all ) {
	gc_full_fence();
	if( !gc_mark_load(&gc_mark_pool.asleep) ) return;
	mark_work_lock();
	if( all )
		mark_work_broadcast();
	else
		mark_work_signal();
	mark_work_unlock();
}

static HL_INLINE bool gc_mark_pool_idle( void ) {
	return !gc_mark_load(&gc_mark_pool.chunks) && gc_mark_load(&gc_mark_pool.waiting) != gc_mark_pool.threads;
}

// Whether a waiting thread has no chunk to take yet.
static HL_INLINE bool gc_mark_pool_wanted( void ) {
	return gc_mark_load(&gc_mark_pool.waiting) > gc_mark_load(&gc_mark_pool.chunks);
}

static GC_ALLOC_NOINLINE void gc_mark_pool_give( gc_mstack *st ) {
	int count = GC_STACK_COUNT(st), give = count >> 1;
	if( give < 2 ) return;
	if( give > GC_MARK_CHUNK ) give = GC_MARK_CHUNK;
	gc_mark_pool_lock();
	gc_mark_chunk *c = gc_mark_pool.spare;
	if( c ) gc_mark_pool.spare = c->next;
	gc_mark_pool_unlock();
	if( !c ) {
		c = (gc_mark_chunk*)malloc(sizeof(gc_mark_chunk));
		if( !c ) out_of_memory("mark work");
	}
	// The entry at the bottom is the NULL that ends the stack. The newest entries fill the oldest's places.
	void **oldest = st->cur - count;
	memcpy(c->items,oldest,give * sizeof(void*));
	st->cur -= give;
	for(int i=0;i<give;i++) oldest[i] = st->cur[i];
	c->count = give;
	gc_mark_pool_lock();
	c->next = gc_mark_pool.work;
	gc_mark_pool.work = c;
	gc_mark_store(&gc_mark_pool.chunks,gc_mark_pool.chunks + 1);
	gc_mark_pool_unlock();
	gc_mark_pool_wake(false);
}

// Waits for work and pushes it on the empty stack of the calling mark thread. False once the mark is over.
static bool gc_mark_pool_take( gc_mstack *st ) {
	gc_mark_pool_lock();
	gc_mark_store(&gc_mark_pool.waiting,gc_mark_pool.waiting + 1);
	while( true ) {
		gc_mark_chunk *c = gc_mark_pool.work;
		if( c ) {
			gc_mark_pool.work = c->next;
			gc_mark_store(&gc_mark_pool.chunks,gc_mark_pool.chunks - 1);
			gc_mark_store(&gc_mark_pool.waiting,gc_mark_pool.waiting - 1);
			gc_mark_pool_unlock();
			while( st->size <= c->count )
				hl_gc_mark_grow(st);
			memcpy(st->cur,c->items,c->count * sizeof(void*));
			st->cur += c->count;
			gc_mark_pool_lock();
			c->next = gc_mark_pool.spare;
			gc_mark_pool.spare = c;
			gc_mark_pool_unlock();
			return true;
		}
		bool over = gc_mark_pool.waiting == gc_mark_pool.threads;
		gc_mark_pool_unlock();
		if( over ) {
			gc_mark_pool_wake(true);
			return false;
		}
		for(int i=0;i<GC_MARK_IDLE_SPINS && gc_mark_pool_idle();i++) gc_cpu_pause();
		if( gc_mark_pool_idle() ) {
			mark_work_lock();
			gc_mark_store(&gc_mark_pool.asleep,gc_mark_pool.asleep + 1);
			gc_full_fence();
			while( gc_mark_pool_idle() ) mark_work_wait();
			gc_mark_store(&gc_mark_pool.asleep,gc_mark_pool.asleep - 1);
			mark_work_unlock();
		}
		gc_mark_pool_lock();
	}
}
#else
#	define gc_mark_pool_wanted() false
#	define gc_mark_pool_give(st)
#	define gc_mark_pool_take(st) false
#endif

// Deals the blocks pushed so far out to the mark threads this heap is worth, which are all idle, and starts them.
static void gc_dispatch_mark( gc_mstack *st ) {
#ifdef HL_THREADS
	if( GC_STACK_COUNT(st) <= 0 ) return; // -1 before the first block was ever pushed
	gc_ensure_mark_threads();
	mark_sync_lock();
	if( mark_threads_active != 0 ) hl_fatal("assert");
	int threads = gc_mark_threads;
	if( threads > gc_small_mark_threads && gc_stats.pages_total_memory < GC_SMALL_MARK_HEAP ) threads = gc_small_mark_threads;
	gc_mark_pool.threads = threads;
	gc_mark_pool.waiting = 0;
	int count = (GC_STACK_COUNT(st) + threads - 1) / threads;
	for(int i=0;i<threads;i++) {
		gc_mthread *t = &mark_threads[i];
		mark_threads_active |= 1 << i;
		mark_threads_pending++;
		t->has_work = true;
		int push = GC_STACK_COUNT(st);
		if( push > count ) push = count;
		while( t->stack.size <= push )
			hl_gc_mark_grow(&t->stack);
		if( GC_STACK_COUNT(&t->stack) != 0 )
			hl_fatal("assert");
		st->cur -= push;
		memcpy(t->stack.cur, st->cur, push * sizeof(void*));
		t->stack.cur += push;
	}
	mark_start_broadcast();
	mark_sync_unlock();
#else
	(void)st;
#endif
}

static void gc_wait_mark_threads( void ) {
#ifdef HL_THREADS
	mark_sync_lock();
	while( mark_threads_pending > 0 )
		mark_done_wait();
	if( mark_threads_active != 0 ) hl_fatal("assert");
	mark_sync_unlock();
#endif
}

#define GC_MARK_AHEAD 8

// Precise layouts for closures (vclosure / vclosure_wrapper) and pointer-holding vdynamic boxes.
static unsigned int gc_closure_val_mark_bits[1] = {
	1u << (offsetof(vclosure,value) / HL_WSIZE)
};
static unsigned int gc_closure_wrap_mark_bits[1] = {
	(1u << (offsetof(vclosure,value) / HL_WSIZE)) |
	(1u << (offsetof(vclosure_wrapper,wrappedFun) / HL_WSIZE))
};
static unsigned int gc_box_mark_bits[1] = {
	1u << (offsetof(vdynamic,v.ptr) / HL_WSIZE)
};

static int gc_flush_mark( gc_mstack *stack ) {
	GC_STACK_BEGIN(stack);
	if( !__current_stack ) return 0;
	int count = 0;
	/* Scan prefetched blocks oldest first. Newly discovered children fill open slots directly.
	 * The mark stack supplies roots and overflow when the queue has room. */
	struct { void *block; gc_pheader *page; } ahead[GC_MARK_AHEAD];
	int ahead_first = 0, ahead_count = 0;
#	ifdef GC_PRECISE
	// A worker drains this queue while the world is stopped. Consecutive instances
	// of the same class share a layout. Cache only sizes from runtime metadata:
	// the allocator fallback can depend on the individual block.
	hl_type *last_type = NULL;
	unsigned int *last_bits = NULL;
	int last_size = 0;
#	endif
	while( true ) {
		// the stack's bottom entry is NULL
		while( ahead_count < GC_MARK_AHEAD && __current_stack[-1] ) {
			void *next = *--__current_stack;
			DRAM_PREFETCH(next);
			int slot = (ahead_first + ahead_count++) & (GC_MARK_AHEAD - 1);
			ahead[slot].block = next;
			ahead[slot].page = GC_GET_PAGE(next);
		}
		if( !ahead_count ) break;
		void **block = (void**)ahead[ahead_first].block;
		gc_pheader *src_page = ahead[ahead_first].page;
		ahead_first = (ahead_first + 1) & (GC_MARK_AHEAD - 1);
		ahead_count--;
		gc_pheader *page = src_page;
		unsigned int *mark_bits = NULL;
		int pos = 0, nwords;
#		ifdef GC_DEBUG
		vdynamic *ptr = (vdynamic*)block;
		ptr += 0; // prevent unreferenced warning
#		endif
		if( (++count & (GC_MARK_SHARE_EVERY - 1)) == 0 ) {
			if( count == gc_mark_solo_limit ) {
				// This block and those prefetched go back, marked and not yet scanned, for the mark threads.
				GC_STACK_END();
				gc_mark_push(stack,block);
				for(;ahead_count;ahead_count--,ahead_first = (ahead_first + 1) & (GC_MARK_AHEAD - 1))
					gc_mark_push(stack,ahead[ahead_first].block);
				return count;
			}
			if( gc_mark_pool_wanted() ) {
				GC_STACK_END();
				gc_mark_pool_give(stack);
				GC_STACK_RESUME();
			}
		}
		int size;
#		ifdef GC_PRECISE
		if( page->page_kind == MEM_KIND_DYNAMIC ) {
			hl_type *t = *(hl_type**)block;
#			ifdef GC_DEBUG
#				ifdef HL_64
				if( (int_val)t == 0xDDDDDDDDDDDDDDDD ) continue;
#				else
				if( (int_val)t == 0xDDDDDDDD ) continue;
#				endif
#			endif
			if( !t )
				continue; // skip not allocated block
			if( t == last_type || (t->mark_bits && (t->kind == HOBJ || t->kind == HSTRUCT)) ) {
				if( t == last_type ) {
					mark_bits = last_bits;
					size = last_size;
				} else {
					mark_bits = t->mark_bits;
					if( t->obj->rt ) {
						size = t->obj->rt->size;
						last_type = t;
						last_bits = mark_bits;
						last_size = size;
					} else
						size = gc_allocator_fast_block_size(page, block);
				}
				if( hl_gc_card_table ) gc_young_note_old(block,size);
				nwords = (size + HL_WSIZE - 1) / HL_WSIZE;
				block++;
				pos++;
			} else if( t->mark_bits && t->kind != HFUN ) {
				mark_bits = t->mark_bits;
				if( t->kind == HENUM ) {
					int idx = ((venum*)block)->index;
					size = t->tenum->constructs[idx].size;
					if( hl_gc_card_table ) gc_young_note_old(block,size);
					nwords = (size + HL_WSIZE - 1) / HL_WSIZE - 2;
					mark_bits += idx;
					block += 2;
				} else if( t->kind == HDYNOBJ ) {
					size = (int)sizeof(vdynobj);
					if( hl_gc_card_table ) gc_young_note_old(block,size);
					nwords = (int)(sizeof(vdynobj) / HL_WSIZE);
					block++;
					pos++;
				} else {
					size = gc_allocator_fast_block_size(page, block);
					if( hl_gc_card_table ) gc_young_note_old(block,size);
					nwords = size / HL_WSIZE;
					block++;
					pos++;
				}
			} else if( t == &hlt_array_storage ) {
				size = gc_allocator_fast_block_size(page, block);
				if( hl_gc_card_table ) gc_young_note_old(block,size);
				nwords = size / HL_WSIZE;
				block++;
				pos++;
			} else if( t->kind == HFUN ) {
				vclosure *cl = (vclosure*)block;
				if( !cl->hasValue ) continue;
				mark_bits = cl->hasValue == 2 ? gc_closure_wrap_mark_bits : gc_closure_val_mark_bits;
				size = cl->hasValue == 2 ? (int)sizeof(vclosure_wrapper) : (int)sizeof(vclosure);
				if( hl_gc_card_table ) gc_young_note_old(block,size);
				nwords = size / HL_WSIZE;
				block++;
				pos++;
			} else if( t->kind == HBYTES || t->kind == HDYN || t->kind == HTYPE || t->kind == HREF || t->kind == HABSTRACT || t->kind == HNULL || t->kind == HMETHOD ) {
				mark_bits = gc_box_mark_bits;
				size = (int)sizeof(vdynamic);
				if( hl_gc_card_table ) gc_young_note_old(block,size);
				nwords = (int)(sizeof(vdynamic) / HL_WSIZE);
				block++;
				pos++;
			} else {
				size = gc_allocator_fast_block_size(page, block);
				if( hl_gc_card_table ) gc_young_note_old(block,size);
				nwords = size / HL_WSIZE;
			}
		} else {
			size = gc_allocator_fast_block_size(page, block);
			if( hl_gc_card_table ) gc_young_note_old(block,size);
			nwords = size / HL_WSIZE;
		}
#		else
		size = gc_allocator_fast_block_size(page, block);
		if( hl_gc_card_table ) gc_young_note_old(block,size);
		nwords = size / HL_WSIZE;
#		endif
		while( pos < nwords ) {
			void *p;
			if( mark_bits && (mark_bits[pos >> 5] & (1 << (pos&31))) == 0 ) {
				pos++;
				block++;
				continue;
			}
			p = *block++;
			pos++;
			if( !p ) continue;
#ifdef HL_64
			// A reference into the same allocation page needs no page-map lookup.
			if( (uintptr_t)p - (uintptr_t)src_page->base < (uintptr_t)src_page->page_size )
				page = src_page;
			else
#endif
			{
				page = GC_GET_PAGE(p);
				if( !page || !INPAGE(p,page) ) continue;
			}
			int bid = gc_allocator_mark_bid(page,p);
			if( bid >= 0 && atomic_bit_set(&page->bmp[bid>>3],1<<(bid&7)) && MEM_HAS_PTR(page->page_kind) ) {
				// Keep the page already resolved for this child. Overflow stays
				// on the ordinary mark stack, available for dispatch to workers.
				DRAM_PREFETCH(p);
				if( ahead_count < GC_MARK_AHEAD ) {
					int slot = (ahead_first + ahead_count++) & (GC_MARK_AHEAD - 1);
					ahead[slot].block = p;
					ahead[slot].page = page;
				} else {
					GC_PUSH_GEN(p,page);
				}
			}
		}
	}
	GC_STACK_END();
	return count;
}

ASAN_DISABLE
static void gc_mark_stack( void *start, void *end ) {
	GC_STACK_BEGIN(&global_mark_stack);
	void **stack_head = (void**)start;
	while( (char*)stack_head + sizeof(void*) <= (char*)end ) {
		void *p = *stack_head++;
		gc_pheader *page = GC_GET_PAGE(p);
		if( !page || !INPAGE(p,page) ) continue;
#		ifdef GC_INTERIOR_POINTERS
		int bid = gc_allocator_get_block_interior(page, &p);
#		else
		int bid = gc_allocator_get_block_id(page, p);
#		endif
		if( bid >= 0 && (page->bmp[bid>>3] & (1<<(bid&7))) == 0 ) {
			page->bmp[bid>>3] |= 1<<(bid&7);
			GC_PUSH_GEN(p,page);
		}
	}
	GC_STACK_END();
}

#include "gc_measure.c"
#include "gc_cards.c"
#include "gc_move.c"

/*
	The write barrier of stores the runtime's C code makes (gc_write.h) and of those compiled code makes when no card
	table is set: young collections and cards record the store, HL_GC_MEASURE=2 counts it. Read by generated code;
	the flag changes only with mutators suspended.
*/
int hl_gc_write_barrier_active = 0;
static void gc_cm_record( void *address, size_t bytes );
HL_API void hl_gc_write_barrier( void *address, size_t bytes ) {
	hl_gc_write_barrier_of(address,bytes,NULL);
}

HL_API void hl_gc_write_barrier_of( void *address, size_t bytes, const char *family ) {
	if( !bytes ) return;
	if( gc_young_enabled ) gc_young_record(address,bytes);
	else if( gc_cm_enabled ) gc_cm_record(address,bytes);
	else if( gc_cards_enabled ) { if( !hl_gc_write_barrier_dropped(family) ) gc_cards_record(address,bytes); }
	else if( gc_measure_level >= 2 ) gc_measure_store(address,bytes);
}

// Whether what is alive decides when the next collection starts, instead of the heap's size.
static bool gc_sized_by_live( void ) {
	return gc_live_ratio > 0 || gc_heap_target > 0;
}

// Whether young collections can take over once marks cost much, allowing the 32 MB plateau through 32 MB alive.
static bool gc_young_small_triggers( void ) {
	return gc_min_trigger_adapts && gc_young_auto && !gc_young_auto_barred && !gc_young_forbidden && !gc_sized_by_live() && !gc_cm_enabled;
}

// Whether the least trigger scales down for small live heaps.
static bool gc_small_triggers( void ) {
	if( gc_young_small_triggers() ) return true;
	return gc_min_trigger_adapts && gc_small_program && !gc_young_static && !gc_sized_by_live() && !gc_cm_enabled;
}

// The least allocation between two collections now.
static int64 gc_min_trigger( void ) {
	if( !gc_small_triggers() ) return gc_min_trigger_bytes;
	// what young collections promoted since the last full one is mostly garbage a passing structure left: it counts too
	int64 least = gc_young_auto_on ? gc_small_trigger - gc_young_old_growth : gc_small_trigger;
	return least < GC_SMALL_FLOOR ? GC_SMALL_FLOOR : least;
}

// After a major collection's mark: counts what is alive, only as far as it matters, and sizes the next small trigger by it.
static void gc_small_trigger_update( void ) {
	if( !gc_small_triggers() ) return;
	bool young_plateau = gc_young_small_triggers();
	int64 most = young_plateau
		? GC_SMALL_LIVE + (gc_min_trigger_bytes - GC_SMALL_TRIGGER) / 2
		: (gc_min_trigger_bytes + GC_SMALL_LIVE_MULT - 1) / GC_SMALL_LIVE_MULT;
	int64 live = 0;
	GC_EACH_PAGE(ph) {
		if( live >= most ) break;
		if( ph->bmp && !ph->released ) live += gc_allocator_marked_bytes(ph,ph->bmp);
	}
	if( young_plateau ) {
		if( live <= GC_SMALL_LIVE ) {
			int64 scaled = live * GC_SMALL_LIVE_MULT;
			if( scaled < GC_SMALL_FLOOR ) scaled = GC_SMALL_FLOOR;
			gc_small_trigger = scaled < GC_SMALL_TRIGGER ? scaled : GC_SMALL_TRIGGER;
		} else {
			gc_small_trigger = GC_SMALL_TRIGGER + (live - GC_SMALL_LIVE) * 2;
		}
	} else {
		gc_small_trigger = live * GC_SMALL_LIVE_MULT;
		if( gc_small_trigger < GC_SMALL_FLOOR ) gc_small_trigger = GC_SMALL_FLOOR;
	}
	if( gc_small_trigger > gc_min_trigger_bytes ) gc_small_trigger = gc_min_trigger_bytes;
}

static double gc_live_trigger( void ) {
	double ratio = (double)gc_live_bytes * gc_live_ratio, left = gc_heap_target - (double)gc_live_bytes;
	return left > ratio ? left : ratio;
}

HL_API double hl_gc_trigger_bytes( void ) {
	if( gc_young_enabled && gc_young_trigger ) return (double)gc_young_trigger;
	double trigger = gc_stats.pages_total_memory * gc_mark_threshold;
	if( gc_sized_by_live() )
		trigger = gc_live_trigger();
	if( trigger < gc_min_trigger() ) trigger = (double)gc_min_trigger();
	if( gc_young_auto_on ) return (double)gc_young_auto_limit((int64)trigger);
	if( gc_young_budget && gc_young_budget < trigger ) return (double)gc_young_budget;
	return trigger;
}

// Marks what the roots, the pinned lists and the threads' stacks and registers reach, and everything reachable from
// that and from the blocks already pushed. A block that is already marked is not followed again.
static void gc_mark_from_roots() {
	int i;
	if( gc_evac_active ) {
		gc_evac_mark_roots();
	} else {
		GC_STACK_BEGIN(&global_mark_stack);
		for(i=0;i<gc_roots_count;i++) {
			void *p = *gc_roots[i];
			gc_pheader *page;
			if( !p ) continue;
			page = GC_GET_PAGE(p);
			if( !page || !INPAGE(p,page) ) continue; // the value was set to a not gc allocated ptr
			int bid = gc_allocator_get_block_id(page, p);
			if( bid >= 0 && (page->bmp[bid>>3] & (1<<(bid&7))) == 0 ) {
				page->bmp[bid>>3] |= 1<<(bid&7);
				GC_PUSH_GEN(p,page);
			}
		}
		GC_STACK_END();
	}

	for(gc_pinned_list *l=gc_pinned_lists;l;l=l->next)
		gc_mark_stack(l->values,l->values + l->count);
	gc_move_mark_pinned();

	// scan threads stacks & registers
	for(i=0;i<gc_threads.count;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		gc_mark_stack(t->stack_cur,t->stack_top);
		gc_mark_stack(&t->gc_regs,(void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1));
		gc_mark_stack(&t->extra_stack_data,(void**)&t->extra_stack_data + t->extra_stack_size);
	}
}

// The bytes of the marked blocks, from the mark bits after a mark: counting in the mark itself would cost on every
// block it marks. A variable block has its bit on its first unit only. `allocated_only`: of the pages allocated from
// since the last collection.
static int64 gc_count_marked_bytes( bool allocated_only ) {
	int64 total = 0;
	GC_EACH_PAGE(ph) {
		if( allocated_only && !gc_allocator_page_allocated(ph) ) continue;
		if( !ph->bmp || ph->released ) continue;
		total += gc_allocator_marked_bytes(ph,ph->bmp);
	}
	return total;
}

// Follows every block pushed so far, on the mark threads when there are some, and counts the bytes marked.
static void gc_mark_drain() {
	int i;
	gc_mstack *st = &global_mark_stack;
#ifdef HL_THREADS
	gc_configure_mark_threads();
#endif
	if( gc_mark_threads <= 1 ) {
		if( gc_evac_active )
			gc_flush_mark_evac(st, 0);
		else
			gc_flush_mark(st);
	} else {
		if( gc_mark_solo_blocks && !gc_evac_active ) {
			gc_mark_pool.waiting = 0; // the last parallel mark left every thread waiting: there is nobody to give work to
			gc_mark_solo_limit = gc_mark_solo_blocks;
			gc_flush_mark(st);
			gc_mark_solo_limit = 0;
		}
		gc_dispatch_mark(st); // nothing to do when the collecting thread marked it all
		if( GC_STACK_COUNT(st) > 0 )
			hl_fatal("assert");
		gc_wait_mark_threads();
		for(i=0;i<gc_mark_threads;i++) {
			gc_mthread *t = &mark_threads[i];
			if( GC_STACK_COUNT(&t->stack) > 0 )
				hl_fatal("assert");
		}
	}
	// a young collection counts what it marked itself, on the pages that changed
	if( !gc_young_collecting && !gc_evac_active ) gc_marked_bytes = gc_young_enabled || gc_measure_level ? gc_count_marked_bytes(false) : 0;
}

/*
	HL_GC_FREE_VERIFY=1 checks hl_gc_free_block: a freed block is not handed out again but poisoned and kept until the next
	full mark, which reports each one it still reaches (GC-FREE-REACHED) and then lets the sweep free it; =2 also stops the
	program. The poison keeps a block safe to scan: a block without pointers is filled with 0xFB, one with pointers zeroed,
	keeping a typed block's type. Its mark stays set, so no young collection frees it first. A stale word on a stack can
	reach a freed block as well, which a report cannot tell from a kept reference.
*/
typedef struct {
	void *block;
	gc_pheader *page;
	int bid;
	hl_type *type;
} gc_freed_block;
static int gc_free_verify = 0;
static gc_freed_block *gc_freed_blocks = NULL;
static int gc_freed_count = 0, gc_freed_max = 0;
static int64 gc_free_reached = 0;
// The addresses of gc_freed_blocks, to tell a second free: open addressing, at most half full.
static void **gc_freed_index = NULL;
static int gc_freed_index_size = 0;

static void gc_freed_index_put( void *block ) {
	unsigned int mask = (unsigned int)gc_freed_index_size - 1;
	unsigned int slot = (unsigned int)(((uint64)(uintptr_t)block * 0x9E3779B97F4A7C15ULL) >> 32) & mask;
	while( gc_freed_index[slot] ) slot = (slot + 1) & mask;
	gc_freed_index[slot] = block;
}

static bool gc_freed_index_contains( void *block ) {
	if( !gc_freed_index_size ) return false;
	unsigned int mask = (unsigned int)gc_freed_index_size - 1;
	unsigned int slot = (unsigned int)(((uint64)(uintptr_t)block * 0x9E3779B97F4A7C15ULL) >> 32) & mask;
	while( gc_freed_index[slot] ) {
		if( gc_freed_index[slot] == block ) return true;
		slot = (slot + 1) & mask;
	}
	return false;
}

// Records a freed block; the caller has checked it is not recorded yet.
static void gc_freed_record( gc_freed_block freed ) {
	if( gc_freed_count == gc_freed_max ) {
		gc_freed_max = gc_freed_max ? gc_freed_max * 2 : 256;
		gc_freed_blocks = (gc_freed_block*)realloc(gc_freed_blocks,sizeof(gc_freed_block) * gc_freed_max);
		if( !gc_freed_blocks ) out_of_memory("free verify");
	}
	gc_freed_blocks[gc_freed_count++] = freed;
	if( gc_freed_count * 2 > gc_freed_index_size ) {
		free(gc_freed_index);
		gc_freed_index_size = gc_freed_max * 2;
		gc_freed_index = (void**)calloc(gc_freed_index_size,sizeof(void*));
		if( !gc_freed_index ) out_of_memory("free verify");
		for(int i=0;i<gc_freed_count;i++) gc_freed_index_put(gc_freed_blocks[i].block);
	} else
		gc_freed_index_put(freed.block);
}

static void gc_cards_type_name( hl_type *t, char *out, int size );

GC_COLD static void gc_free_verify_after_full_mark( void ) {
	if( !gc_freed_count ) return;
	int64 reached = 0;
	for(int i=0;i<gc_freed_count;i++) {
		gc_freed_block *f = &gc_freed_blocks[i];
		if( GC_GET_PAGE(f->block) != f->page || !(f->page->bmp[f->bid>>3] & (1<<(f->bid&7))) ) continue;
		char name[128];
		gc_cards_type_name(f->type,name,sizeof(name));
		fprintf(stderr,"GC-FREE-REACHED,block=%p,page_kind=%d,type=%s,size=%d\n",f->block,f->page->page_kind,name,gc_allocator_block_bytes(f->page,f->bid));
		reached++;
	}
	gc_freed_count = 0;
	memset(gc_freed_index,0,sizeof(void*) * gc_freed_index_size);
	gc_free_reached += reached;
	if( reached ) fflush(stderr);
	if( reached && gc_free_verify >= 2 ) hl_fatal("A freed block was still reached (GC-FREE-REACHED)");
}

static void gc_cm_abort( void );

/*
	A full mark from scratch, with the world stopped: a collection's, or that of a walk of the live heap (hl_gc_live_instances,
	hl_gc_live_closures, hl_gc_find_referrer, a dump). It clears the marks and lets the allocator hand out what it does not
	reach, so a concurrent mark under way is dropped first: that one's snapshot still counts on those blocks, and finishing
	it would free live ones.
*/
static void gc_mark() {
	gc_cm_abort();
	gc_young_before_full_mark();
	gc_allocator_before_mark();
	if( (gc_move_stress || gc_evac_mode || gc_compact_count) && !gc_cards_verify )
		gc_evac_prepare(gc_move_stress != 0);
	gc_measure_stamps[2] = gc_measure_now();
	gc_mark_from_roots();
	gc_measure_stamps[3] = gc_measure_now();
	gc_mark_drain();
	if( gc_evac_active ) {
		gc_evac_finish();
		if( gc_young_enabled || gc_measure_level )
			gc_marked_bytes = gc_count_marked_bytes(false);
	}
	gc_measure_stamps[4] = gc_measure_now();
	// Guarded here: GCC sizes, rather than speeds up, whatever always goes on to call a GC_COLD function.
	if( gc_freed_count ) gc_free_verify_after_full_mark();
	if( gc_measure_level ) gc_measure_after_mark();
#ifdef HL_GC_LIFETIME
	lifetime_after_mark();
#endif
	if( gc_cards_enabled ) gc_cards_after_mark();
	gc_young_after_full_mark();
	gc_allocator_after_mark();
	gc_move_after_full_mark();
}

static void count_free_memory( gc_pheader *page, int size ) {
	gc_stats.free_memory += gc_allocator_free_bytes(page);
}

typedef struct {
	gc_pheader **pages;
	int count;
	volatile int next;
	int64 free_bytes[GC_MAX_MARK_THREADS];
} gc_free_count;

static void gc_free_count_worker( int tid, void *param ) {
	gc_free_count *all = (gc_free_count*)param;
	int64 bytes = 0;
	while( true ) {
		int from = gc_evac_claim_batch(&all->next,16);
		if( from >= all->count ) break;
		int to = from + 16 < all->count ? from + 16 : all->count;
		for(int i=from;i<to;i++) bytes += gc_allocator_free_bytes(all->pages[i]);
	}
	all->free_bytes[tid] = bytes;
}

/*
	Sums the pages' free bytes into gc_stats.free_memory, which rebuilds the free list of every page that holds live blocks.
	The threads the pause stopped wait for the lock meanwhile, so the mark threads share the pages. A page's free list, marks
	and block sizes are the page's own, and the arrays of its list come from the thread's cache (gc_freelist_cache). The
	caller holds the global lock.
*/
static void gc_count_free_memory( void ) {
	gc_stats.free_memory = 0;
	gc_free_count all = {0};
#ifdef HL_THREADS
	gc_configure_mark_threads();
#endif
	if( gc_mark_threads > 1 && gc_stats.pages_count >= 64 && !gc_measure_level )
		all.pages = (gc_pheader**)malloc(sizeof(gc_pheader*) * gc_stats.pages_count);
	if( !all.pages ) {
		gc_iter_pages(count_free_memory);
		return;
	}
	GC_EACH_PAGE(ph) {
		if( all.count == gc_stats.pages_count ) hl_fatal("assert");
		all.pages[all.count++] = ph;
	}
	gc_lines_read_options();
	gc_run_parallel(gc_free_count_worker,&all);
	for(int i=0;i<GC_MAX_MARK_THREADS;i++) gc_stats.free_memory += all.free_bytes[i];
	free(all.pages);
}

#include "gc_young.c"
#include "gc_concurrent.c"

// gc_census.c: the census HL_GC_CENSUS_AT asks for, after a collection's mark.
static void gc_census_after_mark( int collection );
static void gc_major() {

	if( gc_flags & GC_PROFILE_MEM ) {
		double gc_mem = gc_stats.mark_bytes;
		int i;
		gc_mem += gc_allocator_private_memory();
		gc_mem += global_mark_stack.size * sizeof(void*);
		for(i=0;i<gc_mark_threads;i++) {
			gc_mthread *t = &mark_threads[i];
			gc_mem += t->stack.size * sizeof(void*);
		}
		int pages = gc_stats.pages_count;
		gc_pheader *p = gc_free_pheaders;
		while( p ) {
			pages++;
			p = p->next_page;
		}
		gc_mem += sizeof(gc_pheader) * pages;
		gc_mem += sizeof(void*) * gc_roots_max;
		gc_mem += (sizeof(void*) + sizeof(hl_thread_info)) * gc_threads.count;
		for(i=0;i<(1<<GC_LEVEL0_BITS);i++) {
			void *v = hl_gc_page_map[i];
			if( v != gc_level1_null )
				gc_mem += sizeof(void*) * (1<<GC_LEVEL1_BITS);
		}
		gc_mem += gc_stats.pages_total_memory;
		gc_stats.free_memory = 0;
		gc_iter_pages(count_free_memory);
		printf("GC-PROFILE-MEM %.2fMB total, %.2f%% free %.2f%% gc\n", gc_mem / (1024.0 * 1024.0), (gc_stats.free_memory * 100.0 / gc_mem), (gc_mem - gc_stats.pages_total_memory) * 100.0 / gc_mem);
	}

	int time = TIMESTAMP(), dt;
	double mark_started = hl_sys_time();
	gc_measure_allocated_before = gc_stats.last_mark;
	gc_stats.last_mark = gc_stats.total_allocated;
	gc_stats.last_mark_allocs = gc_stats.allocation_count;
	MZERO(gc_class_allocated,sizeof(gc_class_allocated));
	MZERO(gc_class_allocations,sizeof(gc_class_allocations));
	gc_measure_stamps[0] = gc_measure_now();
	gc_stop_world(true);
	gc_young_auto_before_full();
	gc_measure_stamps[1] = gc_measure_now();
	gc_mark();
	gc_census_after_mark(gc_stats.mark_count + 1);
	gc_stop_world(false);
	gc_measure_stamps[7] = gc_measure_now();
	dt = TIMESTAMP() - time;
	gc_stats.mark_count++;
	gc_stats.mark_time += dt;
	if( gc_sized_by_live() ) {
		// Sweeping is lazy, so the pages' free space already reflects this mark.
		gc_count_free_memory();
		gc_live_bytes = gc_stats.pages_total_memory - gc_stats.free_memory;
	}
	gc_small_trigger_update();
	double mark_ended = hl_sys_time();
	gc_young_auto_note_full(mark_started,mark_ended);
	double mark_ms = (mark_ended - mark_started) * 1000.0;
	gc_stats.mark_duration_ms += mark_ms;
	gc_stats.last_mark_ms = mark_ms;
	if( mark_ms > gc_stats.max_mark_ms ) gc_stats.max_mark_ms = mark_ms;
	if( gc_flags & GC_PROFILE ) {
		printf("GC-PROFILE %d\n\tmark-time %.3g\n\talloc-time %.3g\n\ttotal-mark-time %.3g\n\ttotal-alloc-time %.3g\n\tallocated %d (%dKB)\n",
			gc_stats.mark_count,
			dt/1000.,
			(gc_stats.alloc_time - last_profile.alloc_time)/1000.,
			gc_stats.mark_time/1000.,
			gc_stats.alloc_time/1000.,
			(int)(gc_stats.allocation_count - last_profile.allocation_count),
			(int)((gc_stats.total_allocated - last_profile.total_allocated)>>10)
		);
		last_profile.allocation_count = gc_stats.allocation_count;
		last_profile.alloc_time = gc_stats.alloc_time;
		last_profile.total_allocated = gc_stats.total_allocated;
	}
	gc_measure_report();
	if( gc_young_enabled ) {
		gc_young_full_count++;
		gc_young_budget = 0;
		gc_young_resumed = hl_sys_time();
		gc_young_log_line(true,mark_ms / 1000.0);
	}
}

/* The collection the collector would run next: a young one when they are on and no full one is due, else a full
   one. A host collecting at its own times (between frames, between requests) calls this rather than hl_gc_major,
   which is always full. */
HL_API void hl_gc_collect() {
	gc_global_lock(true);
	if( gc_young_enabled && !gc_young_full_due() )
		gc_young_collect(false);
	else if( gc_cm_enabled ) {
		// with concurrent marking, the next step of its cycle: start a mark, or finish one the workers are done with
		if( !gc_cm_marking ) gc_cm_start();
		else if( gc_cm_drained ) gc_cm_finish(false);
	} else
		gc_major();
	gc_global_lock(false);
}

// hl_gc_free_block's work, under the global lock.
static void gc_free_now( void *block ) {
	// During a concurrent mark nothing is handed out again that the mark may read: the block is freed once it ends.
	if( gc_cm_marking ) {
		gc_cm_defer_free(block);
		return;
	}
	gc_pheader *ph = GC_GET_PAGE(block);
	int bid = ph && INPAGE(block,ph) ? gc_allocator_get_block_id(ph,block) : -1;
	if( bid < 0 ) {
		gc_global_lock(false);
		hl_fatal("hl_gc_free_block: not the start of a block the collector allocated");
	}
	if( ph->page_kind == MEM_KIND_FINALIZER ) {
		gc_global_lock(false);
		hl_fatal("hl_gc_free_block: the block has a finalizer");
	}
	int bytes;
	if( gc_free_verify ) {
		bytes = gc_allocator_block_bytes(ph,bid);
		if( bytes == 0 ) {
			gc_global_lock(false);
			hl_fatal("hl_gc_free_block: the block is free already");
		}
		if( gc_freed_index_contains(block) ) {
			gc_global_lock(false);
			hl_fatal("hl_gc_free_block: the block is free already");
		}
		hl_type *t = ph->page_kind == MEM_KIND_DYNAMIC ? *(hl_type**)block : NULL;
		gc_freed_record((gc_freed_block){ block, ph, bid, t });
		if( ph->page_kind == MEM_KIND_NOPTR )
			memset(block,0xFB,bytes);
		else if( ph->page_kind == MEM_KIND_DYNAMIC )
			memset((char*)block + sizeof(void*),0,bytes - sizeof(void*));
		else
			memset(block,0,bytes);
		if( ph->bmp ) ph->bmp[bid>>3] |= 1<<(bid&7);
	} else {
#ifdef HL_GC_LIFETIME
		if( ph->lifetime ) ph->lifetime[bid].site = NULL;
#endif
		bytes = gc_allocator_free_block(ph,bid);
		if( bytes < 0 ) {
			gc_global_lock(false);
			hl_fatal("hl_gc_free_block: the block is free already");
		}
	}
	// What was allocated since the last collection and is freed again does not bring the next one closer.
	int64 since = gc_stats.total_allocated - gc_stats.last_mark;
	gc_stats.last_mark += bytes < since ? bytes : (since > 0 ? since : 0);
	if( gc_stats.allocation_count > gc_stats.last_mark_allocs ) gc_stats.last_mark_allocs++;
}

#ifdef GC_TLAB
// Frees the blocks of thread `t`'s batch; the caller holds the global lock, and `t` is the caller or is stopped.
static void gc_free_batch_flush( hl_thread_info *t ) {
	gc_free_batch *batch = GC_TLAB_FREES(t);
	int count = batch->count;
	batch->count = 0;
	for(int i=0;i<count;i++) gc_free_now(batch->blocks[i]);
}

#ifndef HL_GC_LINES
static void gc_tlab_return_run( gc_pheader *ph, int bid, int count ) {
	gc_allocator_return_run(ph,bid,count);
}
#endif

/*
	A thread that ends gives back the blocks its buffers hold, for the others to allocate before the next collection finds
	them. They were counted as allocated when the thread took them, and no longer bring that collection closer. With
	concurrent marking they stay taken until then, as the run's mark says they are. The caller holds the global lock.
*/
static void gc_tlab_return_unused( hl_thread_info *t ) {
#ifndef HL_GC_LINES
	if( gc_cm_enabled ) return;
	int64 bytes, count;
	gc_tlab_unused(t,&bytes,&count);
	gc_tlab_each_unused(t,gc_tlab_return_run);
	gc_tlab_used *used = GC_TLAB_USED(t);
	for(int k=0;k<used->count;k++) {
		gc_tlab_stash *stash = GC_TLAB_STASHES(t)[used->index[k]];
		if( stash ) stash->next = stash->count = 0;
	}
	gc_tlab_reset(t);
	gc_stats.discarded_bytes += bytes;
	gc_stats.discarded_count += count;
	int64 since = gc_stats.total_allocated - gc_stats.last_mark;
	gc_stats.last_mark += bytes < since ? bytes : (since > 0 ? since : 0);
	since = gc_stats.allocation_count - gc_stats.last_mark_allocs;
	gc_stats.last_mark_allocs += count < since ? count : (since > 0 ? since : 0);
#else
	(void)t;
#endif
}

/*
	A small block a thread frees goes back to that thread's own allocation buffer for its size class: onto the front of the
	buffer's run when it lies just before it, as a just-grown array's old storage often does, else as a run of its own in the
	buffer's stash. Neither takes the lock or changes a free list: the pages still count the block allocated, as they count the
	buffer's other blocks, and a collection drops it with them. Its bytes still count towards the next collection, as the
	run's did when it was taken, and handing it out again does not count them twice. Not with young collections or card
	verification, which need a freed block's bits cleared under the lock. False for a block it does not take.
*/
static bool gc_tlab_take_back( hl_thread_info *t, unsigned char *block ) {
#ifdef GC_DEBUG
	(void)t; (void)block;
	return false;
#endif
	if( gc_young_enabled || gc_cards_verify || gc_load_acquire(&gc_cm_marking) ) return false;
	gc_pheader *ph = GC_GET_PAGE(block);
	if( !ph || !INPAGE(block,ph) || ph->owner_class > GC_OWNER_CLASSES || ph->page_kind == MEM_KIND_FINALIZER ) return false;
	int part = gc_allocator_page_part(ph);
	if( part >= GC_FIXED_PARTS ) return false;
	int index = ph->owner_class * GC_TLAB_SLOTS + ((part << PAGE_KIND_BITS) | ph->page_kind);
	gc_tlab_slot *slot = (gc_tlab_slot*)t->gc_tlab + index;
	if( block >= slot->cur && block < slot->end ) hl_fatal("hl_gc_free_block: the block is free already");
	int size = GC_SIZES[part];
	if( block + size == slot->cur ) {
		slot->cur = block;
		return true;
	}
	if( gc_allocator_get_block_id(ph,block) < 0 ) return false;
	gc_tlab_stash **stashes = GC_TLAB_STASHES(t);
	gc_tlab_stash *stash = stashes[index];
	if( stash == NULL ) {
		stash = (gc_tlab_stash*)calloc(1,sizeof(gc_tlab_stash));
		if( stash == NULL ) return false;
		stash->epoch = gc_tlab_epoch;
		stashes[index] = stash;
	}
	if( stash->epoch != gc_tlab_epoch || stash->next == stash->count ) {
		stash->epoch = gc_tlab_epoch;
		stash->next = stash->count = 0;
	}
	if( stash->count >= (GC_TLAB_USED(t)->grown[index] ? GC_TLAB_STASH_GROWN : GC_TLAB_STASH) ) return false;
	for(int i=stash->next;i<stash->count;i++)
		if( block >= stash->start[i] && block < stash->end[i] ) hl_fatal("hl_gc_free_block: the block is free already");
	gc_tlab_note_used(t,index);
	stash->start[stash->count] = block;
	stash->end[stash->count] = block + size;
	stash->count++;
	return true;
}
#endif

/*
	Frees `block`, for a caller that holds its only reference and drops it: the block can be handed out again before any
	collection, and its bytes no longer count towards the next one. NULL does nothing. A block that is not one the
	collector allocated, or has a finalizer, is a fatal error, as is freeing one twice where that can be told: on a
	registered thread when its batch goes in, which is before the next collection.
*/
HL_API void hl_gc_free_block( void *block ) {
	if( block == NULL ) return;
#	ifdef GC_TLAB
	hl_thread_info *t = current_thread;
	if( t && t->gc_tlab && !gc_free_verify ) {
		if( gc_tlab_take_back(t,(unsigned char*)block) ) return;
		gc_free_batch *batch = GC_TLAB_FREES(t);
		if( batch->count == GC_FREE_BATCH ) {
			gc_global_lock(true);
			gc_free_batch_flush(t);
			gc_global_lock(false);
		}
		batch->blocks[batch->count++] = block;
		return;
	}
#	endif
	gc_global_lock(true);
	gc_free_now(block);
	gc_global_lock(false);
}

HL_API void hl_gc_major() {
	gc_global_lock(true);
	if( gc_cm_major() ) {
		gc_global_lock(false);
		return;
	}
	gc_sweep_in_pause = true;
	gc_major();
	gc_sweep_in_pause = false;
	gc_global_lock(false);
	// the pause gave the empty pages back already; malloc's free memory goes back off this thread when there is one
	if( gc_sweeper_enabled ) gc_wake_sweeper(); else gc_return_malloc_memory();
}

// hl_gc_major, then moves what the sparsest pages hold together, copying at most `limit` bytes, and gives those pages back
// when they free at least `least_freed` bytes and `least_fraction` of the heap (gc_compact_select). Returns whether it moved:
// it only collects when blocks may not move (hl_gc_allow_moving) or the pages would not give back enough. The world stays
// stopped with concurrent marking too, which then starts over from marks as a collection with the world stopped leaves them.
HL_API bool hl_gc_compact( double limit, double least_freed, double least_fraction ) {
	if( !gc_moving_allowed || gc_cards_verify ) {
		hl_gc_major();
		return false;
	}
	gc_global_lock(true);
	gc_sweep_in_pause = true;
	gc_major();
	gc_compact_select(limit, least_freed, least_fraction);
	bool moves = gc_compact_count > 0;
	if( moves ) gc_major();
	gc_sweep_in_pause = false;
	gc_global_lock(false);
	if( gc_sweeper_enabled ) gc_wake_sweeper(); else gc_return_malloc_memory();
	return moves;
}

// Unmaps all currently empty GC pages (including any retained empty-page pool) and trims C malloc memory. A concurrent mark
// under way is finished first: no page may go while it runs, and its collection is what a caller collecting then trimming
// asked for. A mark another thread starts meanwhile is dropped.
HL_API void hl_gc_trim() {
	gc_global_lock(true);
	gc_cm_complete();
	gc_cm_abort_now();
	gc_free_batch_flush_own();
	bool flush = gc_allocator_trim_empty_pages();
	gc_global_lock(false);
	// what the collection left to flush still is, off this thread
	if( flush && gc_sweeper_enabled ) gc_wake_sweeper();
	gc_return_malloc_memory();
}

/*
	The owner a type of lifetime group `name` allocates as (docs/adr/0037): one per name, its pages apart from every other
	group's and owner's. NULL past GC_LIFETIME_CLASSES groups, where the type stays in the shared pages.
*/
HL_API void *hl_gc_lifetime( const char *name ) {
	void *token = NULL;
	gc_global_lock(true);
	for(int i=0;i<gc_lifetime_count && !token;i++)
		if( strcmp(gc_lifetime_names[i],name) == 0 ) token = gc_lifetime_tokens + i;
	if( !token && gc_lifetime_count < GC_LIFETIME_CLASSES ) {
		char *copy = strdup(name);
		if( copy ) {
			gc_lifetime_names[gc_lifetime_count] = copy;
			token = gc_lifetime_tokens + gc_lifetime_count++;
		}
	}
	gc_global_lock(false);
	return token;
}

HL_API void hl_gc_owner_register( void *owner ) {
	if( owner == NULL ) return;
	gc_global_lock(true);
	gc_owner_class_register(owner);
	gc_global_lock(false);
}

HL_API int hl_gc_owner_live_count( void *owner ) {
	int count = 0;
	if( owner == NULL ) return 0;
	gc_global_lock(true);
	gc_major();
	int oc = gc_owner_class_find(owner);
	if( oc > 0 ) count = gc_allocator_class_live_blocks(oc);
	gc_global_lock(false);
	return count;
}

static struct {
	void **blocks;
	bool *typed;
	int max;
	int count;
	bool page_typed;
} gc_owner_live;

static void gc_owner_live_block( void *block, int size ) {
	(void)size;
	if( gc_owner_live.count < gc_owner_live.max ) {
		gc_owner_live.blocks[gc_owner_live.count] = block;
		gc_owner_live.typed[gc_owner_live.count] = gc_owner_live.page_typed;
	}
	gc_owner_live.count++;
}

/*
 * The blocks `owner` allocated that a full collection finds live: all are counted, the first `max` stored in `blocks`,
 * with `typed` saying whether each starts with its type. For saying what keeps an owner from retiring.
 */
HL_API int hl_gc_owner_live_blocks( void *owner, void **blocks, bool *typed, int max ) {
	if( owner == NULL ) return 0;
	gc_global_lock(true);
	gc_major();
	int oc = gc_owner_class_find(owner);
	gc_owner_live.blocks = blocks;
	gc_owner_live.typed = typed;
	gc_owner_live.max = max;
	gc_owner_live.count = 0;
	if( oc > 0 )
		GC_EACH_CLASS_PAGE(oc,ph) {
			if( ph->bmp == NULL ) continue;
			gc_owner_live.page_typed = ph->page_kind == MEM_KIND_DYNAMIC;
			gc_iter_live_blocks(ph,gc_owner_live_block);
		}
	gc_global_lock(false);
	return gc_owner_live.count;
}

static int gc_owner_release_counting( void *owner );

HL_API void hl_gc_owner_release( void *owner ) {
	gc_owner_release_counting(owner);
}


/*
	With HL_GC_OWNER_CENSUS set, a release that leaves blocks behind prints them by type to stderr: what escaped an
	owner, so the reference holding them can be found. Typed blocks are named by their type, others by their kind.
*/
typedef struct { void *key; int64 count; int64 bytes; } gc_escape_entry;

static int64 gc_class_page_bytes( int oc ) {
	int64 total = 0;
	GC_EACH_CLASS_PAGE(oc,ph) total += ph->page_size;
	return total;
}

GC_COLD static void gc_escape_census( int oc ) {
	static int enabled = -1;
	if( enabled < 0 ) enabled = getenv("HL_GC_OWNER_CENSUS") != NULL;
	if( !enabled ) return;
	int cap = 8192, used = 0;
	gc_escape_entry *entries = (gc_escape_entry*)calloc(cap,sizeof(gc_escape_entry));
	if( entries == NULL ) return;
	GC_EACH_CLASS_PAGE(oc,ph) {
		if( ph->bmp == NULL ) continue;
		for(int bid=gc_allocator_first_block(ph);bid<ph->block_count;bid++) {
			if( !(ph->bmp[bid>>3] & (1 << (bid&7))) ) continue;
			int size = gc_allocator_block_bytes(ph,bid);
			void *key = (void*)(int_val)(ph->page_kind + 1);
			if( ph->page_kind == MEM_KIND_DYNAMIC ) {
				hl_type *t = *(hl_type**)(gc_allocator_block(ph,bid));
				if( t ) key = t;
			}
			int i = 0;
			while( i < used && entries[i].key != key ) i++;
			if( i == used ) {
				if( used == cap ) continue;
				entries[used++].key = key;
			}
			entries[i].count++;
			entries[i].bytes += size;
		}
	}
	for(int a=0;a<used;a++)
		for(int b=a+1;b<used;b++)
			if( entries[b].bytes > entries[a].bytes ) { gc_escape_entry e = entries[a]; entries[a] = entries[b]; entries[b] = e; }
	static const char *kinds[] = {"(dynamic, untyped)","(raw)","(noptr: bytes, strings' text)","(finalizer)"};
	for(int i=0;i<used && i<40;i++) {
		int_val k = (int_val)entries[i].key;
		const char *name = k >= 1 && k <= 4 ? kinds[k-1] : hl_to_utf8(hl_type_str((hl_type*)entries[i].key));
		fprintf(stderr,"HL owner escape: %10lld blocks %10lld bytes %s\n",(long long)entries[i].count,(long long)entries[i].bytes,name);
	}
	free(entries);
}

/*
	With HL_GC_OWNER_HOLDERS set as well, it also prints which live blocks outside the owner point into its live blocks, by
	holder and target type: the references that keep the owner alive (roots such as globals and stacks are not counted).
*/
typedef struct { void *holder; void *target; int64 count; } gc_holder_entry;

static int gc_page_cmp( const void *a, const void *b ) {
	uintptr_t x = (uintptr_t)*(void**)a, y = (uintptr_t)*(void**)b;
	return x < y ? -1 : x > y;
}

static bool gc_block_marked( gc_pheader *ph, int bid ) {
	return ph->bmp && (ph->bmp[bid>>3] & (1 << (bid&7)));
}

// Whether a block's first word can be read as a type: a free block, or one a conservative pointer found, may hold anything
// (including a stale pointer into an unmapped GC page or an arbitrary aligned integer).
static bool gc_plausible_type( hl_type *t ) {
	if( (int_val)t < 65536 || ((int_val)t & (sizeof(void*) - 1)) ) return false;
	gc_pheader *p = GC_GET_PAGE(t);
	if( p && INPAGE(t,p) ) return false;
#if defined(__linux__) || defined(__APPLE__)
	{
		// Verify the page is mapped before dereferencing t->kind.
		// Cache mapped type pages (static/.data and module hl_alloc arenas) so valid hl_type* lookups stay O(1).
		static uintptr_t mapped_cache[256];
		static uintptr_t page_mask = 0;
		static size_t page_sz = 0;
		if( !page_sz ) {
			page_sz = (size_t)sysconf(_SC_PAGESIZE);
			page_mask = ~(uintptr_t)(page_sz - 1);
		}
		uintptr_t pg = (uintptr_t)t & page_mask;
		unsigned int slot = (unsigned int)((pg >> 12) * 2654435761U) & 255U;
		if( mapped_cache[slot] != pg ) {
			unsigned char vec = 0;
			if( mincore((void*)pg, page_sz, (void*)&vec) != 0 ) return false;
			if( t->kind < 0 || t->kind >= HLAST ) return false;
			mapped_cache[slot] = pg;
			return true;
		}
	}
#endif
	return t->kind >= 0 && t->kind < HLAST;
}

static void *gc_block_type_key( gc_pheader *ph, void *block ) {
	if( ph->page_kind != MEM_KIND_DYNAMIC ) return (void*)(int_val)(ph->page_kind + 1);
	hl_type *t = *(hl_type**)block;
	if( t && !gc_plausible_type(t) ) return (void*)(int_val)1;
	if( t && t->kind == HARRAY ) {
		hl_type *at = ((hl_type**)block)[1];
		return at && gc_plausible_type(at) ? (void*)((int_val)at | 1) : (void*)t;
	}
	return t ? (void*)t : (void*)(int_val)1;
}

GC_COLD static void gc_type_key_name( void *key, char *out, int size ) {
	static const char *kinds[] = {"(dynamic, untyped)","(raw)","(noptr)","(finalizer)"};
	int_val k = (int_val)key;
	if( k >= 1 && k <= 4 ) { snprintf(out,size,"%s",kinds[k-1]); return; }
	if( k & 1 ) { snprintf(out,size,"array of %s",hl_to_utf8(hl_type_str((hl_type*)(k & ~(int_val)1)))); return; }
	snprintf(out,size,"%s",hl_to_utf8(hl_type_str((hl_type*)key)));
}

GC_COLD static void gc_holder_census( int oc ) {
	if( getenv("HL_GC_OWNER_HOLDERS") == NULL ) return;
	int npages = 0, cap = 1024;
	void **pages = (void**)malloc(cap * sizeof(void*));
	GC_EACH_CLASS_PAGE(oc,ph) {
		if( npages == cap ) { cap *= 2; pages = (void**)realloc(pages,cap * sizeof(void*)); }
		pages[npages++] = ph;
	}
	qsort(pages,npages,sizeof(void*),gc_page_cmp);
	int ecap = 8192, used = 0;
	gc_holder_entry *entries = (gc_holder_entry*)calloc(ecap,sizeof(gc_holder_entry));
	GC_EACH_PAGE(ph) {
		if( ph->owner_class == oc ) continue;
		if( ph->page_kind == MEM_KIND_NOPTR || ph->bmp == NULL ) continue;
		for(int bid=gc_allocator_first_block(ph);bid<ph->block_count;bid++) {
			if( !gc_block_marked(ph,bid) ) continue;
			int size = gc_allocator_block_bytes(ph,bid);
			void **block = (void**)(gc_allocator_block(ph,bid));
			void *holder = NULL;
			for(int w=0;w<size/(int)sizeof(void*);w++) {
				void *v = block[w];
				gc_pheader *tp = v ? GC_GET_PAGE(v) : NULL;
				if( !tp || !INPAGE(v,tp) ) continue;
				if( !bsearch(&tp,pages,npages,sizeof(void*),gc_page_cmp) ) continue;
				int tb = gc_allocator_get_block_id(tp,v);
				if( tb < 0 || !gc_block_marked(tp,tb) ) continue;
				if( holder == NULL ) holder = gc_block_type_key(ph,block);
				void *target = gc_block_type_key(tp,v);
				int i = 0;
				while( i < used && (entries[i].holder != holder || entries[i].target != target) ) i++;
				if( i == used ) {
					if( used == ecap ) continue;
					entries[used].holder = holder;
					entries[used++].target = target;
				}
				entries[i].count++;
			}
		}
	}
	for(int a=0;a<used;a++)
		for(int b=a+1;b<used;b++)
			if( entries[b].count > entries[a].count ) { gc_holder_entry e = entries[a]; entries[a] = entries[b]; entries[b] = e; }
	char h[160], t[160];
	for(int i=0;i<used && i<40;i++) {
		gc_type_key_name(entries[i].holder,h,sizeof(h));
		gc_type_key_name(entries[i].target,t,sizeof(t));
		fprintf(stderr,"HL owner holder: %10lld  %s  ->  %s\n",(long long)entries[i].count,h,t);
	}
	free(entries);
	free(pages);
}

/* hl_gc_owner_release, returning the owner's live blocks found by the collection (0 when it had no class). */
GC_COLD static int gc_owner_release_counting( void *owner ) {
	// Most modules have no class (not patchable); do not stop the world to find that out.
	if( owner == NULL || (gc_owner_class_lookup(owner) < 0 && gc_overflow_count == 0) ) return 0;
	int live = 0;
	gc_global_lock(true);
	int oc = gc_owner_class_find(owner);
	if( oc > 0 ) {
		// Only an owner whose blocks are all dead gives its class back. Anything else keeps the class and its pages,
		// so a block can never end up in a class that now belongs to someone else.
		gc_major();
		live = gc_allocator_class_live_blocks(oc);
		if( live > 0 ) {
			gc_escape_census(oc);
			gc_holder_census(oc);
		}
		if( oc == GC_OVERFLOW_CLASS ) {
			// The class is shared: the owner leaves the list either way, and the pages go once nothing in them lives.
			for(int i=0;i<gc_overflow_count;i++)
				if( gc_overflow_owners[i] == owner ) {
					gc_overflow_owners[i] = gc_overflow_owners[--gc_overflow_count];
					break;
				}
			if( gc_overflow_count == 0 && live == 0 ) gc_allocator_release_class(oc);
			else gc_allocator_release_empty_pages(oc);
		} else if( live == 0 ) {
			gc_allocator_release_class(oc);
			gc_owner_table[oc] = NULL;
		} else {
			// The pages holding what escaped stay until it dies; the rest go now.
			int64 before = gc_class_page_bytes(oc);
			gc_allocator_release_empty_pages(oc);
			if( getenv("HL_GC_OWNER_CENSUS") ) fprintf(stderr,"HL owner pages: %.1f MB before release, %.1f MB kept\n",before/1048576.0,gc_class_page_bytes(oc)/1048576.0);
			gc_owner_table[oc] = GC_RETIRED_OWNER;
		}
	}
	gc_global_lock(false);
	return live;
}


HL_API bool hl_is_gc_ptr( void *ptr ) {
	gc_pheader *page = GC_GET_PAGE(ptr);
	if( !page || !INPAGE(ptr,page) ) return false;
	int bid = gc_allocator_get_block_id(page, ptr);
	if( bid < 0 ) return false;
	//if( page->bmp && page->next_block == page->first_block && (page->bmp[bid>>3]&(1<<(bid&7))) == 0 ) return false;
	return true;
}

HL_API int hl_gc_get_memsize( void *ptr ) {
	gc_pheader *page = GC_GET_PAGE(ptr);
	if( !page || !INPAGE(ptr,page) ) return -1;
	return gc_allocator_fast_block_size(page,ptr);
}


static bool gc_is_active = true;
static bool gc_is_active_now( void ) { return gc_is_active; }

static void gc_check_mark() {
	int64 m = gc_stats.total_allocated - gc_stats.last_mark;
	int64 b = gc_stats.allocation_count - gc_stats.last_mark_allocs;
	int64 bytes_limit = (int64)(gc_stats.pages_total_memory * gc_mark_threshold);
	int64 blocks_limit = (int64)(gc_stats.pages_blocks * gc_mark_threshold);
	if( gc_sized_by_live() ) {
		// Sized by what is alive: the block count, which the heap's size inflates the same way, does not start one.
		bytes_limit = (int64)gc_live_trigger();
		blocks_limit = INT64_MAX;
	}
	int64 least = gc_min_trigger();
	if( bytes_limit < least ) bytes_limit = least;
	// the same floor for the block count, assuming the smallest blocks are 16 bytes
	if( blocks_limit < least / 16 ) blocks_limit = least / 16;
	if( gc_cm_enabled ) {
		gc_cm_check(gc_is_active && (m > bytes_limit || b > blocks_limit || (gc_flags & GC_FORCE_MAJOR)),m,bytes_limit);
		return;
	}
	if( gc_young_enabled ) {
		// at the points the default collector would collect, each collection costing what is young
		if( gc_young_auto_on ) bytes_limit = gc_young_auto_limit(bytes_limit);
		if( gc_young_budget && gc_young_budget < bytes_limit ) bytes_limit = gc_young_budget;
		bool due = gc_young_trigger ? m > gc_young_trigger : m > bytes_limit || b > blocks_limit;
		if( gc_is_active && (due || gc_stress_due() || (gc_flags & GC_FORCE_MAJOR)) ) {
			gc_allocation_triggered = due && !gc_young_off_by && !(gc_flags & (GC_FORCE_MAJOR|GC_STRESS));
			if( (gc_flags & GC_FORCE_MAJOR) || gc_young_full_due() )
				gc_major();
			else
				gc_young_collect(gc_allocation_triggered);
			gc_allocation_triggered = false;
		}
		return;
	}
	if( gc_is_active && (m > bytes_limit || b > blocks_limit || (gc_flags & GC_FORCE_MAJOR) || gc_stress_due()) ) {
		gc_allocation_triggered = m > bytes_limit || b > blocks_limit;
		gc_major();
		gc_allocation_triggered = false;
	}
}

/*
	Blocks the collector frees can leave free memory inside malloc's heap, such as native buffers released by finalizers
	or data that moved into collector pages. The C libraries keep that memory resident until asked; after the empty pages
	go back, the same goes for malloc's. It runs outside the pause and outside the collector's lock.
*/
static void gc_return_malloc_memory( void ) {
#if defined(__GLIBC__)
	malloc_trim(0);
#elif defined(__APPLE__)
	malloc_zone_pressure_relief(NULL,0);
#elif defined(HL_WIN)
	_heapmin();
#endif
}

#ifdef HL_THREADS
// One walk of the sweeper over the pages, in slices (gc_sweeper_main).
static void gc_sweeper_walk( void ) {
	bool done = false;
	while( !done ) {
		hl_mutex_acquire(gc_threads.global_lock);
		gc_unmap_deferring = true;
		done = gc_allocator_sweep_slice(hl_sys_time() + 0.0002,true);
		gc_unmap_deferring = false;
		hl_mutex_release(gc_threads.global_lock);
		gc_unmap_deferred();
		// The mutex does not hand itself over: retaken at once, a sweep that flushes every page (gc_empty_sweep_flushes)
		// could keep a thread waiting for it through many slices.
		while( !done && gc_lock_waiters ) gc_stop_yield();
	}
}
static bool gc_sweeper_started = false;
static int gc_sweeper_pending = 0;
static gc_mutex_t gc_sweeper_mutex = GC_MUTEX_INIT;
static gc_cond_t gc_sweeper_cv = GC_COND_INIT;
static void gc_sweeper_sync_init( void ) {
	gc_mutex_init(&gc_sweeper_mutex);
	gc_cond_init(&gc_sweeper_cv);
}
static void gc_sweeper_lock( void ) { gc_mutex_lock(&gc_sweeper_mutex); }
static void gc_sweeper_unlock( void ) { gc_mutex_unlock(&gc_sweeper_mutex); }
static void gc_sweeper_signal( void ) { gc_cond_signal(&gc_sweeper_cv); }
static bool gc_sweeper_wait( double timeout_sec ) {
	gc_sweeper_lock();
	if( timeout_sec < 0 ) {
		while( gc_sweeper_pending == 0 )
			gc_cond_wait(&gc_sweeper_cv, &gc_sweeper_mutex);
	} else if( gc_sweeper_pending == 0 ) {
		gc_deadline_t deadline = gc_deadline_after_sec(timeout_sec);
		while( gc_sweeper_pending == 0 ) {
			if( gc_cond_timedwait_until(&gc_sweeper_cv, &gc_sweeper_mutex, deadline) )
				break;
		}
	}
	bool woken = gc_sweeper_pending > 0;
	if( woken ) gc_sweeper_pending = 0;
	gc_sweeper_unlock();
	return woken;
}

/* Gives the empty pages' memory back after the pause, a slice at a time under the global lock: freeing memory costs the
 * system time in proportion to it, which the pause would otherwise pay. Allocation flushes a page before using it, and
 * the deferred sweep looks only at pages still to flush, so it never takes a page from under the allocator. Not a
 * mutator: it allocates nothing and is not stopped or scanned, and takes the lock's mutex directly.
 * It then waits for the next collection, and when none comes for gc_idle_seconds gives back what the sweep kept. */
static void gc_sweeper_main( void *param ) {
	(void)param;
	hl_gc_worker_thread_init("hl.gc.sweeper");
	bool woken = false;
	while( true ) {
		if( !woken ) gc_sweeper_wait(-1.0);
		woken = false;
		gc_sweeper_walk();
		hl_mutex_acquire(gc_threads.global_lock);
		bool trim = gc_allocator_trim_begin();
		hl_mutex_release(gc_threads.global_lock);
		if( trim ) gc_sweeper_walk();
		gc_return_malloc_memory();
		if( gc_idle_seconds <= 0 ) continue;
		hl_mutex_acquire(gc_threads.global_lock);
		bool kept = gc_empty_lazy_pages > 0;
		hl_mutex_release(gc_threads.global_lock);
		if( !kept ) continue;
		woken = gc_sweeper_wait(gc_idle_seconds);
		if( woken ) continue;
		hl_mutex_acquire(gc_threads.global_lock);
		bool idles = gc_allocator_idle_begin();
		hl_mutex_release(gc_threads.global_lock);
		if( idles ) gc_sweeper_walk();
	}
}

static void gc_wake_sweeper( void ) {
	if( !gc_sweeper_enabled ) return;
	gc_sweeper_lock();
	if( !gc_sweeper_started ) {
		gc_sweeper_started = true;
		hl_thread_start(gc_sweeper_main, NULL, false);
	}
	gc_sweeper_pending++;
	gc_sweeper_signal();
	gc_sweeper_unlock();
}

static void mark_thread_main( void *param ) {
	int index = (int)(int_val)param;
	gc_mthread *inf = &mark_threads[index];
	char name[32];
	snprintf(name,sizeof(name),"hl.gc.mark.%d",index);
	hl_gc_worker_thread_init(name);
	gc_worker_freelists_own(index);
	while( true ) {
		mark_sync_lock();
		while( !inf->has_work )
			mark_start_wait();
		inf->has_work = false;
		mark_sync_unlock();
		if( gc_parallel_fn )
			gc_parallel_fn(index, gc_parallel_ctx);
		else do {
			inf->mark_count += gc_evac_active ? gc_flush_mark_evac(&inf->stack,index) : gc_flush_mark(&inf->stack);
		} while( gc_mark_pool_take(&inf->stack) );
		mark_sync_lock();
		unsigned char bit = 1 << index;
		if( !(mark_threads_active & bit) || mark_threads_pending <= 0 ) hl_fatal("assert");
		mark_threads_active &= ~bit;
		if( --mark_threads_pending == 0 ) mark_done_signal();
		mark_sync_unlock();
	}
}
#else
static void gc_wake_sweeper( void ) {}
#endif

HL_API int hl_gc_get_mark_threads( hl_thread **tids ) {
#ifdef HL_THREADS
	mark_sync_lock();
	gc_configure_mark_threads();
	mark_sync_unlock();
#endif
	if( gc_mark_threads <= 1 )
		return 0;
	if( tids == NULL )
		return gc_mark_threads;
#ifdef HL_THREADS
	gc_ensure_mark_threads();
#endif
	for( int i = 0; i < gc_mark_threads; i++ ) {
		tids[i] = mark_threads[i].tid;
	}
	return gc_mark_threads;
}

#ifdef HL_THREADS
// The processors the process may use, or 0 when the system does not say.
static int gc_processors( void ) {
#	if defined(HL_CONSOLE) || defined(HL_EMSCRIPTEN)
	return 0;
#	elif defined(HL_WIN)
	SYSTEM_INFO info;
	GetSystemInfo(&info);
	return (int)info.dwNumberOfProcessors;
#	else
#		if defined(__linux__) && defined(CPU_COUNT) && !defined(HL_ANDROID)
	cpu_set_t cpus;
	if( sched_getaffinity(0,sizeof(cpus),&cpus) == 0 ) return CPU_COUNT(&cpus);
#		endif
	long count = sysconf(_SC_NPROCESSORS_ONLN);
	return count > 0 ? (int)count : 0;
#	endif
}
static bool gc_mark_threads_configured = false;
static void gc_configure_mark_threads( void ) {
	if( gc_mark_threads_configured ) return;
	gc_mark_threads_configured = true;
	const char *mark_serial = getenv("HL_GC_MARK_SERIAL");
	char *nthreads = getenv("HL_GC_THREADS");
	// Half the processors, from four mark threads to GC_MAX_MARK_THREADS: a mark runs while the program's threads are stopped.
	if( !nthreads ) {
		int cpus = gc_processors();
		if( cpus == 1 ) {
			// On one CPU, mark workers can only time-slice the same work.
			gc_mark_threads = 1;
			if( !mark_serial ) gc_mark_serial = true;
		} else if( cpus > 0 ) {
			int half = cpus / 2;
			if( half > GC_MAX_MARK_THREADS ) half = GC_MAX_MARK_THREADS;
			if( half > gc_mark_threads ) gc_mark_threads = half;
			if( gc_mark_threads > cpus ) gc_mark_threads = cpus;
		}
	}
	if( nthreads ) {
		gc_mark_threads = atoi(nthreads);
		if( gc_mark_threads < 1 ) gc_mark_threads = 1;
		if( gc_mark_threads > GC_MAX_MARK_THREADS ) gc_mark_threads = GC_MAX_MARK_THREADS;
		gc_small_mark_threads = gc_mark_threads;
		gc_mark_solo_blocks = 0;
	}
}
#endif

GC_COLD static void hl_gc_init() {
	gc_env_scan();
	gc_timeline_open();
	const char *latency_trace = gc_getenv("HL_GC_LATENCY_TRACE");
	gc_latency_trace = latency_trace && strcmp(latency_trace,"1") == 0;
	gc_measure_init();
	gc_cards_init();
	gc_young_init();
	gc_move_init();
	const char *mark_serial = gc_getenv("HL_GC_MARK_SERIAL");
	gc_mark_serial = mark_serial && strcmp(mark_serial,"1") == 0;

#ifdef GC_ALLOC_FAST_SUPPORTED
	const char *alloc_fast = gc_getenv("HL_GC_ALLOC_FAST");
	gc_alloc_fast = alloc_fast == NULL || strcmp(alloc_fast,"0") != 0;
#endif
	int i;
	for(i=0;i<1<<GC_LEVEL0_BITS;i++)
		hl_gc_page_map[i] = gc_level1_null;
	gc_allocator_init();
#	ifndef HL_CONSOLE
	if( gc_getenv("HL_GC_PROFILE") )
		gc_flags |= GC_PROFILE;
	if( gc_getenv("HL_GC_PROFILE_MEM") )
		gc_flags |= GC_PROFILE_MEM;
	if( gc_getenv("HL_DUMP_MEMORY") )
		gc_flags |= GC_DUMP_MEM;
	gc_flags_changed();
	const char *free_verify = gc_getenv("HL_GC_FREE_VERIFY");
	if( free_verify ) gc_free_verify = atoi(free_verify);
	gc_small_program = false;
	gc_small_trigger = GC_SMALL_FLOOR;
	// HL_GC_MIN_TRIGGER=<bytes>: the least allocation between two major collections (default 64 MB, or less: gc_small_triggers).
	const char *min_trigger = gc_getenv("HL_GC_MIN_TRIGGER");
	if( min_trigger && atoll(min_trigger) >= 0 ) {
		gc_min_trigger_bytes = atoll(min_trigger);
		gc_min_trigger_adapts = false;
	}
	// HL_GC_MARK_THRESHOLD=<fraction>: a major collection runs once the bytes allocated since the last one exceed
	// this fraction of the heap (see gc_check_mark). The heap settles near live / (1 - fraction).
	const char *mark_threshold = gc_getenv("HL_GC_MARK_THRESHOLD");
	if( mark_threshold ) {
		double fraction = atof(mark_threshold);
		if( fraction > 0.0 && fraction < 0.95 )
			gc_mark_threshold = (float)fraction;
	}
#	endif
	// before anything is allocated: with concurrent marking every run is marked as it is handed out
	gc_cm_init();
	gc_young_auto_init();
#ifdef HL_GC_LIFETIME
	if( gc_cm_enabled || gc_young_enabled || gc_move_stress || gc_evac_mode || gc_free_verify )
		hl_fatal("Lifetime profiling requires the default nonmoving collector");
	lifetime_init();
#endif
	gc_stats.mark_bytes = 4; // prevent reading out of bmp
	memset(&gc_threads,0,sizeof(gc_threads));
#	ifdef HL_THREADS
	gc_mark_sync_init();
	gc_sweeper_sync_init();
#	endif
	gc_threads.global_lock = hl_mutex_alloc_raw(false);
	gc_threads.exclusive_lock = hl_mutex_alloc_raw(false);
#	ifdef HL_THREADS
	// Mark thread sizing (gc_configure_mark_threads), mark workers, and the sweeper initialize lazily on first use
	// so short-lived programs pay no thread-creation cost at startup.
	const char *idle = gc_getenv("HL_GC_IDLE_SECONDS");
	if( idle && atof(idle) >= 0 && atof(idle) <= 3600 ) gc_idle_seconds = atof(idle);
	// HL_GC_SWEEPER=0 sweeps the empty pages in the pause instead.
	const char *sweeper = gc_getenv("HL_GC_SWEEPER");
	gc_sweeper_enabled = !(sweeper && strcmp(sweeper,"0") == 0);
#	endif
	gc_cm_start_workers();
	// Point to a static immortal "Stack overflow" exception so low-stack throws never allocate GC pages or take GC locks.
	gc_stack_overflow_exn_val.t = &hlt_bytes;
	gc_stack_overflow_exn_val.v.ptr = (void*)gc_stack_overflow_msg;
	gc_stack_overflow_exn = &gc_stack_overflow_exn_val;
}

static void hl_gc_free() {
	gc_stack_overflow_exn = NULL;
#	ifdef HL_THREADS
	// Background GC workers have no stop/join protocol and may still acquire global_lock.
	if( !mark_threads_started && !gc_sweeper_started && !gc_cm_workers_started ) {
		gc_mark_threads_configured = false;
		hl_mutex_free_raw(gc_threads.global_lock);
		gc_threads.global_lock = NULL;
		hl_mutex_free_raw(gc_threads.exclusive_lock);
		gc_threads.exclusive_lock = NULL;
	}
#	endif
}

// ---- UTILITIES ----------------------

HL_API bool hl_is_blocking() {
	hl_thread_info *t = current_thread;
	// when called from a non GC thread, tells if the main thread is blocking
	if( t == NULL ) {
		if( gc_threads.count == 0 )
			return false;
		t = gc_threads.threads[0];
	}
	return t->gc_blocking > 0;
}

HL_API void hl_blocking( bool b ) {
	hl_thread_info *t = current_thread;
	if( !t )
		return; // allow hl_blocking in non-GC threads
	if( b ) {
#		ifdef HL_THREADS
		if( t->gc_blocking == 0 )
			// This frame is dead once the call returns, and the C function called next reuses it while other threads
			// collect: the caller's registers it saved are copied, and the stack is scanned from its frame upward.
			gc_save_context(t,GC_CALLER_FRAME(&b));
#		endif
		gc_release_fence();
		t->gc_blocking++;
	} else if( t->gc_blocking == 0 )
		hl_error("Unblocked thread");
	else if( t->gc_blocking > 1 )
		t->gc_blocking--;
	else {
		/*
			Leaving the last blocking section. While a collection stops the world the thread stays blocked, waiting for the
			global lock, so the collector reads the context hl_blocking(true) saved and nothing else: the thread has run
			no code of the program since. A stop can begin as the count drops: gc_stop_world stores its flag, then reads
			the count, and this thread the other way round, so with a full fence on each side one of them sees the other's
			store. A thread that sees the stop takes its count back before it does anything else.
		*/
		while( true ) {
			if( gc_threads.stopping_world ) {
#				ifdef HL_THREADS
				gc_lock_waiters_add(1);
				hl_mutex_acquire(gc_threads.global_lock);
				gc_lock_waiters_add(-1);
				hl_mutex_release(gc_threads.global_lock);
#				endif
				continue;
			}
			t->gc_blocking = 0;
			gc_full_fence();
			if( !gc_threads.stopping_world ) break;
			t->gc_blocking = 1;
		}
		// what the last pause wrote of this thread's state, its allocation buffers cleared
		gc_acquire_fence();
	}
}

HL_API void hl_gc_safepoint() {
	hl_thread_info *t = current_thread;
	if( !t )
		return; // allow hl_gc_safepoint in non-GC threads
	if( t->gc_blocking == 0 && gc_threads.stopping_world ) {
#		ifdef HL_THREADS
		gc_save_context(t,&t);
#		endif
		gc_global_lock(true);
		gc_global_lock(false);
	}
}

void hl_cache_free();
void hl_cache_init();

void hl_global_init() {
	hl_gc_init();
	hl_cache_init();
}

void hl_global_free() {
	if( hl_setup.stop_profiler ) hl_setup.stop_profiler();
	hl_cache_free();
	if( hl_setup.free_runtime_retirements ) hl_setup.free_runtime_retirements();
	if( hl_setup.free_module_registry ) hl_setup.free_module_registry();
	if( hl_setup.free_jit_support ) hl_setup.free_jit_support();
	hl_gc_free();
}

struct hl_alloc_block {
	int size;
	hl_alloc_block *next;
	unsigned char *p;
};

void hl_alloc_init( hl_alloc *a ) {
	a->cur = NULL;
}

// A pool's blocks grow with it, up to a huge page where the system has them, and a large table takes whole ones. A large
// program's types fill many megabytes at startup: in small pages, each takes a fault to enter and is given back alone at exit.
#define ALLOC_BLOCK_FIRST	(1 << 12)
#define ALLOC_BLOCK_GROWTH	4
#define ALLOC_BLOCK_HUGE	(1 << 21)

static hl_alloc_block *alloc_block_new( int total ) {
	hl_alloc_block *b = NULL;
#	if defined(__linux__) && defined(MADV_HUGEPAGE)
	if( total % ALLOC_BLOCK_HUGE == 0 ) {
		void *aligned;
		if( posix_memalign(&aligned,ALLOC_BLOCK_HUGE,total) == 0 ) {
			b = (hl_alloc_block*)aligned;
			madvise(b,total,MADV_HUGEPAGE); // only advice: a system without them uses its small pages
		}
	} else
#	endif
	b = (hl_alloc_block*)malloc(total);
	if( b == NULL ) out_of_memory("malloc");
	b->p = ((unsigned char*)b) + sizeof(hl_alloc_block);
	b->size = total - (int)sizeof(hl_alloc_block);
	return b;
}

void *hl_malloc( hl_alloc *a, int size ) {
	hl_alloc_block *b = a->cur;
	void *p;
	if( !size ) return NULL;
	size += hl_pad_size(size,&hlt_dyn);
	if( b == NULL || b->size <= size ) {
		hl_alloc_block *cur = b;
		int total = ALLOC_BLOCK_FIRST, needed = size + (int)sizeof(hl_alloc_block);
		if( cur != NULL ) {
			total = (int)(cur->p + cur->size - (unsigned char*)cur);
			total = total >= ALLOC_BLOCK_HUGE / ALLOC_BLOCK_GROWTH ? ALLOC_BLOCK_HUGE : total * ALLOC_BLOCK_GROWTH;
		}
		if( needed > total ) total = needed;
		if( total > ALLOC_BLOCK_HUGE / 2 && total <= INT_MAX - ALLOC_BLOCK_HUGE )
			total = (total + ALLOC_BLOCK_HUGE - 1) & ~(ALLOC_BLOCK_HUGE - 1);
		b = alloc_block_new(total);
		// The block with more room left serves what comes next.
		if( cur != NULL && cur->size >= b->size - size ) {
			b->next = cur->next;
			cur->next = b;
		} else {
			b->next = cur;
			a->cur = b;
		}
	}
	p = b->p;
	b->p += size;
	b->size -= size;
	return p;
}

void *hl_zalloc( hl_alloc *a, int size ) {
	void *p = hl_malloc(a,size);
	if( p ) MZERO(p,size);
	return p;
}

void hl_free( hl_alloc *a ) {
	hl_alloc_block *b = a->cur;
	bool inside = false; // our allocator may itself be in one of its blocks
	while( b ) {
		hl_alloc_block *n = b->next;
		if( (unsigned char*)a >= (unsigned char*)b && (unsigned char*)a < b->p + b->size ) inside = true;
		free(b);
		b = n;
	}
	if( !inside ) a->cur = NULL;
}

#ifdef HL_ANDROID
typedef struct {
	void *ptr;
	size_t aligned_size;
	size_t req_size;
	bool writable;
	int write_depth;
} hl_android_jit_block;

static pthread_once_t hl_android_jit_mutex_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t hl_android_jit_mutex;
static hl_android_jit_block *hl_android_jit_blocks = NULL;
static int hl_android_jit_count = 0;
static int hl_android_jit_cap = 0;
static int hl_android_jit_write_depth = 0;

static void hl_android_jit_mutex_init( void ) {
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&hl_android_jit_mutex, &attr);
	pthread_mutexattr_destroy(&attr);
}

static void hl_android_jit_lock( void ) {
	pthread_once(&hl_android_jit_mutex_once, hl_android_jit_mutex_init);
	pthread_mutex_lock(&hl_android_jit_mutex);
}

static void hl_android_jit_unlock( void ) {
	pthread_mutex_unlock(&hl_android_jit_mutex);
}

static size_t hl_android_page_size( void ) {
	static size_t cached = 0;
	if( cached == 0 ) {
		long ps = sysconf(_SC_PAGESIZE);
		cached = (ps > 0) ? (size_t)ps : 4096;
	}
	return cached;
}

static size_t hl_android_align_page( size_t size ) {
	size_t page = hl_android_page_size();
	return (size + page - 1) & ~(page - 1);
}

static void *hl_android_alloc_jit_memory( int size ) {
	size_t aligned = hl_android_align_page((size_t)size);
	void *p = mmap(NULL, aligned, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
	if( p == MAP_FAILED ) return NULL;
	hl_android_jit_lock();
	if( hl_android_jit_count == hl_android_jit_cap ) {
		int ncap = hl_android_jit_cap ? hl_android_jit_cap * 2 : 8;
		hl_android_jit_block *nb = (hl_android_jit_block*)realloc(hl_android_jit_blocks, sizeof(hl_android_jit_block) * (size_t)ncap);
		if( !nb ) {
			hl_android_jit_unlock();
			munmap(p, aligned);
			return NULL;
		}
		hl_android_jit_blocks = nb;
		hl_android_jit_cap = ncap;
	}
	hl_android_jit_blocks[hl_android_jit_count].ptr = p;
	hl_android_jit_blocks[hl_android_jit_count].aligned_size = aligned;
	hl_android_jit_blocks[hl_android_jit_count].req_size = (size_t)size;
	hl_android_jit_blocks[hl_android_jit_count].writable = true;
	hl_android_jit_blocks[hl_android_jit_count].write_depth = 0;
	hl_android_jit_count++;
	hl_android_jit_unlock();
	return p;
}

static void hl_android_free_jit_memory( void *c, int size ) {
	if( !c ) return;
	size_t unmap_size = size > 0 ? hl_android_align_page((size_t)size) : 0;
	hl_android_jit_lock();
	for(int i = 0; i < hl_android_jit_count; i++) {
		if( hl_android_jit_blocks[i].ptr == c ) {
			unmap_size = hl_android_jit_blocks[i].aligned_size;
			hl_android_jit_blocks[i] = hl_android_jit_blocks[--hl_android_jit_count];
			break;
		}
	}
	hl_android_jit_unlock();
	if( unmap_size > 0 ) munmap(c, unmap_size);
}

static bool hl_android_jit_block_overlaps( const hl_android_jit_block *b, const void *code, int size ) {
	if( !code || size <= 0 ) return false;
	uintptr_t b_start = (uintptr_t)b->ptr;
	uintptr_t b_end = b_start + b->aligned_size;
	uintptr_t r_start = (uintptr_t)code;
	uintptr_t r_end = r_start + (size_t)size;
	if( r_end < r_start ) return false;
	return r_start < b_end && r_end > b_start;
}

static void hl_android_jit_write_begin_range( void *code, int size ) {
	hl_android_jit_lock();
	for(int i = 0; i < hl_android_jit_count; i++) {
		hl_android_jit_block *b = &hl_android_jit_blocks[i];
		if( !hl_android_jit_block_overlaps(b, code, size) )
			continue;
		if( !b->writable ) {
			if( mprotect(b->ptr, b->aligned_size, PROT_READ|PROT_WRITE) == 0 ) {
				b->writable = true;
			} else {
				__android_log_print(ANDROID_LOG_ERROR, "HL_JIT",
					"mprotect(PROT_READ|PROT_WRITE) failed for %p (%zu bytes): errno=%d",
					b->ptr, b->aligned_size, errno);
			}
		}
		b->write_depth++;
	}
}

static void hl_android_jit_write_end_range( void *code, int size ) {
	bool still_writing = (hl_android_jit_write_depth > 0);
	for(int i = 0; i < hl_android_jit_count; i++) {
		hl_android_jit_block *b = &hl_android_jit_blocks[i];
		if( !hl_android_jit_block_overlaps(b, code, size) )
			continue;
		if( b->write_depth > 0 )
			b->write_depth--;
		if( b->write_depth == 0 && hl_android_jit_write_depth == 0 ) {
			if( b->writable ) {
				if( mprotect(b->ptr, b->aligned_size, PROT_READ|PROT_EXEC) == 0 ) {
					b->writable = false;
				} else {
					__android_log_print(ANDROID_LOG_ERROR, "HL_JIT",
						"mprotect(PROT_READ|PROT_EXEC) failed for %p (%zu bytes): errno=%d",
						b->ptr, b->aligned_size, errno);
				}
			}
		} else {
			still_writing = true;
		}
	}
	if( !still_writing )
		gc_jit_flush_icache(code,size);
	hl_android_jit_unlock();
}

static void hl_android_jit_write_begin( void ) {
	hl_android_jit_lock();
	if( hl_android_jit_write_depth == 0 ) {
		for(int i = 0; i < hl_android_jit_count; i++) {
			hl_android_jit_block *b = &hl_android_jit_blocks[i];
			if( !b->writable ) {
				if( mprotect(b->ptr, b->aligned_size, PROT_READ|PROT_WRITE) == 0 ) {
					b->writable = true;
				} else {
					__android_log_print(ANDROID_LOG_ERROR, "HL_JIT",
						"mprotect(PROT_READ|PROT_WRITE) failed for %p (%zu bytes): errno=%d",
						b->ptr, b->aligned_size, errno);
				}
			}
		}
	}
	hl_android_jit_write_depth++;
}

static void hl_android_jit_write_end( void *code, int size ) {
	bool flush = false;
	if( hl_android_jit_write_depth > 0 )
		hl_android_jit_write_depth--;
	if( hl_android_jit_write_depth == 0 ) {
		for(int i = 0; i < hl_android_jit_count; i++) {
			hl_android_jit_block *b = &hl_android_jit_blocks[i];
			if( b->write_depth == 0 && b->writable ) {
				if( mprotect(b->ptr, b->aligned_size, PROT_READ|PROT_EXEC) == 0 ) {
					b->writable = false;
				} else {
					__android_log_print(ANDROID_LOG_ERROR, "HL_JIT",
						"mprotect(PROT_READ|PROT_EXEC) failed for %p (%zu bytes): errno=%d",
						b->ptr, b->aligned_size, errno);
				}
			}
		}
		flush = true;
	}
	if( flush )
		gc_jit_flush_icache(code,size);
	hl_android_jit_unlock();
}
#endif

HL_PRIM void *hl_alloc_executable_memory( int size ) {
#ifdef __APPLE__
#  	ifndef MAP_ANONYMOUS
#     		define MAP_ANONYMOUS MAP_ANON
#       endif
#endif
#if defined(HL_WIN) && defined(HL_64)
	static char *jit_address = (char*)0x000076CA9F000000;
	void *ptr;
retry_jit_alloc:
	ptr = VirtualAlloc(jit_address,size,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
	if( !ptr ) {
		jit_address = (char*)(((int_val)jit_address)>>1); // fix for Win7 - will eventually reach NULL
		goto retry_jit_alloc;
	}
	jit_address += size + ((-size) & (GC_PAGE_SIZE - 1));
	return ptr;
#elif defined(HL_WIN)
	void *ptr = VirtualAlloc(NULL,size,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
	return ptr;
#elif defined(HL_OS)
	return malloc(size);
#elif defined(HL_CONSOLE)
	return NULL;
#elif defined(__APPLE__) && defined(__aarch64__)
	// Hardened runtime forbids RWX pages; MAP_JIT gives a page whose mode
	// is toggled per-thread via pthread_jit_write_protect_np(). Binary must
	// be signed with com.apple.security.cs.allow-jit (see CMake target).
	void *p = mmap(NULL,size,PROT_READ|PROT_WRITE|PROT_EXEC,
		MAP_PRIVATE|MAP_ANONYMOUS|MAP_JIT,-1,0);
	return p == MAP_FAILED ? NULL : p;
#elif defined(HL_ANDROID)
	// Android W^X: allocate RW only, never RWX; hl_jit_write_end flips to RX.
	if( size <= 0 ) return NULL;
	return hl_android_alloc_jit_memory(size);
#else
	void *p;
	p = mmap(NULL,size,PROT_READ|PROT_WRITE|PROT_EXEC,(MAP_PRIVATE|MAP_ANONYMOUS),-1,0);
	return p == MAP_FAILED ? NULL : p;
#endif
}

HL_PRIM void hl_free_executable_memory( void *c, int size ) {
#if defined(HL_WIN)
	VirtualFree(c,0,MEM_RELEASE);
#elif defined(HL_ANDROID)
	hl_android_free_jit_memory(c, size);
#elif !defined(HL_CONSOLE)
	munmap(c, size);
#endif
}

HL_PRIM void hl_jit_write_begin( void ) {
#if defined(HL_ANDROID)
	hl_android_jit_write_begin();
#else
	gc_jit_thread_protect(false); // pages become writable for this thread
#endif
}

HL_PRIM void hl_jit_thread_init( void ) {
	// A new thread starts in "writable" mode on Apple arm64; switch to
	// "executable" so the upcoming BLR into the shared JIT mapping works.
	gc_jit_thread_protect(true);
}

HL_PRIM void hl_jit_write_end( void *code, int size ) {
#if defined(HL_ANDROID)
	hl_android_jit_write_end(code, size);
#else
	gc_jit_thread_protect(true); // back to executable
	gc_jit_flush_icache(code,size);
#endif
}

HL_PRIM void hl_jit_write_begin_range( void *code, int size ) {
#if defined(HL_ANDROID)
	hl_android_jit_write_begin_range(code, size);
#else
	(void)code; (void)size;
	gc_jit_thread_protect(false);
#endif
}

HL_PRIM void hl_jit_write_end_range( void *code, int size ) {
#if defined(HL_ANDROID)
	hl_android_jit_write_end_range(code, size);
#else
	gc_jit_thread_protect(true);
	gc_jit_flush_icache(code,size);
#endif
}

#if defined(HL_CONSOLE)
void *sys_alloc_align( int size, int align );
void sys_free_align( void *ptr, int size );
#elif !defined(HL_WIN)
#ifdef HL_64
// The conservative stack scan accepts interior pointers. In the low 4 GiB even a
// zero-extended 32-bit integer can retain a whole object graph. Hint above that
// range on 64-bit hosts. mmap remains free to choose a different address.
static void *base_addr = (void*)0x1000000000ULL;
#else
static void *base_addr = (void*)0x40000000;
#endif
typedef struct _pextra pextra;
struct _pextra {
	void *page_ptr;
	void *base_ptr;
	pextra *next;
};
static pextra *extra_pages = NULL;
#define EXTRA_SIZE (GC_PAGE_SIZE + (4<<10))
#endif

static void *gc_alloc_page_memory( int size ) {
#if defined(HL_WIN)
#	if defined(GC_DEBUG) && defined(HL_64)
#		define STATIC_ADDRESS
#	endif
#	ifdef STATIC_ADDRESS
	// force out of 32 bits addresses to check loss of precision
	static char *start_address = (char*)0x100000000;
#	else
	static void *start_address = NULL;
#	endif
	void *ptr = VirtualAlloc(start_address,size,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
#	ifdef STATIC_ADDRESS
	if( ptr == NULL && start_address ) {
		start_address = NULL;
		return gc_alloc_page_memory(size);
	}
	start_address += size + ((-size) & (GC_PAGE_SIZE - 1));
#	endif
	return ptr;
#elif defined(HL_CONSOLE)
	return sys_alloc_align(size, GC_PAGE_SIZE);
#elif defined(HL_EMSCRIPTEN)
	return emscripten_builtin_memalign(GC_PAGE_SIZE, size);
#else
	static int recursions = 0;
	int i = 0;
	while( gc_will_collide(base_addr,size) ) {
		base_addr = (char*)base_addr + GC_PAGE_SIZE;
		i++;
		// most likely our hashing creates too many collisions
		if( i >= 1 << (GC_LEVEL0_BITS + GC_LEVEL1_BITS + 2) )
			return NULL;
	}
	void *ptr = mmap(base_addr,size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
	if( ptr == (void*)-1 )
		return NULL;
	if( ((int_val)ptr) & (GC_PAGE_SIZE-1) ) {
		munmap(ptr,size);
		if( recursions >= 5 ) {
			ptr = mmap(base_addr,size+EXTRA_SIZE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
			int offset = (int)((int_val)ptr) & (GC_PAGE_SIZE-1);
			void *aligned = (char*)ptr + (GC_PAGE_SIZE - offset);
			pextra *inf = (pextra*)( (char*)ptr + size + EXTRA_SIZE - sizeof(pextra));
			inf->page_ptr = aligned;
			inf->base_ptr = ptr;
			inf->next = extra_pages;
			extra_pages = inf;
			return aligned;
		}
		void *tmp;
		int tmp_size = (int)((int_val)ptr - (int_val)base_addr);
		if( tmp_size > 0 ) {
			base_addr = (void*)((((int_val)ptr) & ~(GC_PAGE_SIZE-1)) + GC_PAGE_SIZE);
			tmp = ptr;
		} else {
			base_addr = (void*)(((int_val)ptr) & ~(GC_PAGE_SIZE-1));
			tmp = NULL;
		}
		if( tmp ) tmp = mmap(tmp,tmp_size,PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
		recursions++;
		ptr = gc_alloc_page_memory(size);
		recursions--;
		if( tmp ) munmap(tmp,tmp_size);
		return ptr;
	}
	base_addr = (char*)ptr+size;
	return ptr;
#endif
}

/*
	Unmapping a page takes the system time in proportion to its memory: the sweeper does it once it has let go of the global
	lock (gc_sweeper_main). The pages have left the heap and the page map by then, and stay mapped until they are unmapped, so
	no new page can lie there. The list is the sweeper's; `gc_unmap_deferring` is set and read under the lock.
*/
typedef struct {
	char *base;
	size_t size;
} gc_unmap_range;
static bool gc_unmap_deferring = false;
static gc_unmap_range *gc_unmaps = NULL;
static int gc_unmap_count = 0, gc_unmap_max = 0;

#if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
static bool gc_unmap_defer( void *ptr, int size ) {
	gc_unmap_range *last = gc_unmap_count ? &gc_unmaps[gc_unmap_count - 1] : NULL;
	if( last && last->base + last->size == (char*)ptr ) {
		last->size += size;
		return true;
	}
	if( last && (char*)ptr + size == last->base ) {
		last->base = (char*)ptr;
		last->size += size;
		return true;
	}
	if( gc_unmap_count == gc_unmap_max ) {
		int max = gc_unmap_max ? gc_unmap_max * 2 : 256;
		gc_unmap_range *grown = (gc_unmap_range*)realloc(gc_unmaps,sizeof(gc_unmap_range) * max);
		if( !grown ) return false;
		gc_unmaps = grown;
		gc_unmap_max = max;
	}
	gc_unmaps[gc_unmap_count].base = (char*)ptr;
	gc_unmaps[gc_unmap_count++].size = size;
	return true;
}
#endif

static void gc_unmap_deferred( void ) {
#if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
	for(int i=0;i<gc_unmap_count;i++) munmap(gc_unmaps[i].base,gc_unmaps[i].size);
#endif
	gc_unmap_count = 0;
}

static void gc_free_page_memory( void *ptr, int size ) {
#ifdef HL_WIN
	VirtualFree(ptr, 0, MEM_RELEASE);
#elif defined(HL_CONSOLE)
	sys_free_align(ptr,size);
#elif defined(HL_EMSCRIPTEN)
	emscripten_builtin_free(ptr);
#else
	pextra *e = extra_pages, *prev = NULL;
	if( !e && gc_unmap_deferring && gc_unmap_defer(ptr,size) ) return;
	while( e ) {
		if( e->page_ptr == ptr ) {
			if( prev )
				prev->next = e->next;
			else
				extra_pages = e->next;
			munmap(e->base_ptr, size + EXTRA_SIZE);
			return;
		}
		prev = e;
		e = e->next;
	}
	munmap(ptr,size);
#endif
}

// Gives an empty page's memory back to the OS but keeps the mapping, so reusing the page costs page faults and no
// mmap or page map update. The allocator zeroes or overwrites every block it hands out, and the only metadata in a page's
// memory, the block sizes, is read on an empty page only to step over free blocks, so the page may come back zeroed, with
// its old contents, or a mix of both.
// A lazy release only notes the page while there is a sweeper thread: the program most likely allocates from it again
// before the next collection, and a system call for each page at each collection costs more than the rest of the sweep.
// What it does not reuse is given back by the next sweep, or by the sweeper after gc_idle_seconds without a collection.
static void gc_release_page_memory( gc_pheader *ph, bool lazy ) {
	(void)lazy;
#if defined(GC_DEBUG)
	// Debug builds check that free blocks keep their 0xDD fill.
	(void)ph;
#else
	if( lazy && gc_sweeper_enabled && gc_idle_seconds > 0 ) {
		ph->released = GC_PAGE_LAZY_FREE;
		return;
	}
	// An explicit collection or another sweep without reuse releases a lazily freed page eagerly.
	if( lazy && gc_vm_release_lazy(ph->base,ph->page_size) ) {
		ph->released = GC_PAGE_LAZY_FREE;
		return;
	}
	gc_vm_release_eager(ph->base,ph->page_size);
#endif
	ph->released = GC_PAGE_DISCARDED;
}

vdynamic *hl_alloc_dynamic( hl_type *t ) {
	vdynamic *d = (vdynamic*)hl_gc_alloc_gen(t, sizeof(vdynamic), (hl_is_ptr(t) ? (t->kind == HSTRUCT ? MEM_KIND_RAW : MEM_KIND_DYNAMIC) : MEM_KIND_NOPTR) | MEM_ZERO);
	d->t = t;
	return d;
}

#ifndef HL_64
#	define DYN_PAD	0,
#else
#	define DYN_PAD
#endif

static const vdynamic vdyn_true = { &hlt_bool, DYN_PAD {true} };
static const vdynamic vdyn_false = { &hlt_bool, DYN_PAD {false} };

vdynamic *hl_alloc_dynbool( bool b ) {
	return (vdynamic*)(b ? &vdyn_true : &vdyn_false);
}


HL_API vdynamic *hl_jit_alloc_slow(hl_type *type) {
	hl_gc_safepoint();
	return hl_alloc_obj(type);
}

vdynamic *hl_alloc_obj( hl_type *t ) {
	vobj *o;
	int i;
#if defined(__GNUC__)
	hl_runtime_obj *rt = (hl_runtime_obj*)__atomic_load_n(&t->obj->rt, __ATOMIC_ACQUIRE);
	if( rt == NULL || !__atomic_load_n(&rt->allocation_ready, __ATOMIC_ACQUIRE) ) rt = hl_get_obj_proto(t);
#else
	hl_runtime_obj *rt = (hl_runtime_obj*)hl_atomic_load_ptr((void**)&t->obj->rt);
	if( rt == NULL || !hl_atomic_load_ptr((void**)&t->vobj_proto) ) rt = hl_get_obj_proto(t);
#endif
	if( t->kind == HSTRUCT ) {
		o = (vobj*)hl_gc_alloc_gen(t, rt->size, (rt->hasPtr ? MEM_KIND_RAW : MEM_KIND_NOPTR) | MEM_ZERO);
	} else {
		o = (vobj*)hl_gc_alloc_gen(t, rt->size, (rt->hasPtr ? MEM_KIND_DYNAMIC : MEM_KIND_NOPTR) | MEM_ZERO);
		o->t = t;
	}
	for(i=0;i<rt->nbindings;i++) {
		hl_runtime_binding *b = rt->bindings + i;
		// the closure's allocation can collect, so the object may be old by the time it is stored into
		void *value = b->closure ? hl_alloc_closure_ptr(b->closure,b->ptr,o) : b->ptr;
		hl_gc_store_ref(((char*)o) + rt->fields_indexes[b->fid],value,&hlt_dyn);
	}
	return (vdynamic*)o;
}

vdynobj *hl_alloc_dynobj() {
	vdynobj *o = (vdynobj*)hl_gc_alloc_gen(&hlt_dynobj,sizeof(vdynobj),MEM_KIND_DYNAMIC | MEM_ZERO);
	o->t = &hlt_dynobj;
	return o;
}

vvirtual *hl_alloc_virtual( hl_type *t ) {
	vvirtual *v = (vvirtual*)hl_gc_alloc(t, t->virt->dataSize + sizeof(vvirtual) + sizeof(void*) * t->virt->nfields);
	void **fields = (void**)(v + 1);
	char *vdata = (char*)(fields + t->virt->nfields);
	int i;
	v->t = t;
	v->value = NULL;
	v->next = NULL;
	for(i=0;i<t->virt->nfields;i++)
		fields[i] = (char*)v + t->virt->indexes[i];
	MZERO(vdata,t->virt->dataSize);
	return v;
}

HL_API void hl_gc_stats( double *total_allocated, double *allocation_count, double *current_memory ) {
	*total_allocated = (double)gc_stats.total_allocated;
	*allocation_count = (double)gc_stats.allocation_count;
	*current_memory = (double)gc_stats.pages_total_memory;
}

HL_PRIM double hl_gc_total_allocated() {
	return (double)gc_stats.total_allocated;
}

HL_PRIM double hl_gc_collections() {
	return (double)gc_stats.mark_count;
}

HL_PRIM double hl_gc_last_pause_micros() {
	return gc_stats.last_mark_ms * 1000.0;
}

HL_PRIM double hl_gc_max_pause_micros() {
	return gc_stats.max_mark_ms * 1000.0;
}

// The calling thread's own frees count in these two.
static void gc_free_batch_take_own( void ) {
#	ifdef GC_TLAB
	hl_thread_info *t = current_thread;
	if( !t || !t->gc_tlab || !GC_TLAB_FREES(t)->count ) return;
	gc_global_lock(true);
	gc_free_batch_flush(t);
	gc_global_lock(false);
#	endif
}

HL_PRIM double hl_gc_allocated_since_collection() {
	gc_free_batch_take_own();
	return (double)(gc_stats.total_allocated - gc_stats.last_mark);
}

HL_PRIM double hl_gc_heap_bytes() {
	gc_free_batch_take_own();
	return (double)gc_stats.pages_total_memory;
}

// A collection starts once the bytes (or blocks) allocated since the last one exceed this fraction of the heap.
HL_PRIM void hl_gc_set_mark_threshold( double fraction ) {
	if( fraction < 0.05 ) fraction = 0.05;
	if( fraction > 4.0 ) fraction = 4.0;
	gc_mark_threshold = (float)fraction;
}

HL_PRIM double hl_gc_get_mark_threshold() {
	return (double)gc_mark_threshold;
}

// The least allocation between two major collections, in bytes (HL_GC_MIN_TRIGGER at startup). A short process with a
// large live heap, such as a compile, collects far less often with a larger one, for that much more peak memory.
HL_PRIM void hl_gc_set_min_trigger( double bytes ) {
	gc_min_trigger_bytes = bytes < 0 ? 0 : (int64)bytes;
	gc_min_trigger_adapts = false;
}

HL_PRIM double hl_gc_get_min_trigger() {
	return (double)gc_min_trigger();
}

// Collect once the bytes allocated since the last collection exceed `ratio` times what it found alive (0: the heap-sized
// trigger, `hl_gc_set_mark_threshold`). The minimum trigger still applies.
HL_PRIM void hl_gc_set_live_ratio( double ratio ) {
	gc_live_ratio = ratio < 0 ? 0 : ratio;
}

HL_PRIM double hl_gc_get_live_ratio() {
	return gc_live_ratio;
}

// The bytes alive and allocated since at which a collection starts; 0 for none.
HL_PRIM void hl_gc_set_heap_target( double bytes ) {
	gc_heap_target = bytes < 0 ? 0 : bytes;
}

HL_PRIM double hl_gc_get_heap_target() {
	return gc_heap_target;
}

// Whether sparse line pages are evacuated during full collections (HL_GC_EVAC at startup).
HL_PRIM void hl_gc_set_evacuation( bool enabled ) {
#ifdef HL_GC_LINES
	gc_evac_mode = enabled ? 1 : 0;
#else
	(void)enabled;
#endif
}

HL_PRIM bool hl_gc_get_evacuation() {
	return gc_evac_mode != 0;
}

// Maximum fraction of live bytes copied per evacuating collection (0.01..1.0; HL_GC_EVAC_BUDGET_PCT at startup).
HL_PRIM void hl_gc_set_evacuation_budget( double fraction ) {
	int pct = (int)(fraction * 100.0 + 0.5);
	if( pct < 1 ) pct = 1;
	if( pct > 100 ) pct = 100;
	gc_evac_budget_pct = pct;
}

HL_PRIM double hl_gc_get_evacuation_budget() {
	return (double)gc_evac_budget_pct / 100.0;
}

// Minimum reclaimable sparse-page fraction of mapped line heap required to trigger evacuation (0.0..1.0; HL_GC_EVAC_SPARSITY_PCT at startup).
HL_PRIM void hl_gc_set_evacuation_sparsity( double fraction ) {
	int pct = (int)(fraction * 100.0 + 0.5);
	if( pct < 0 ) pct = 0;
	if( pct > 100 ) pct = 100;
	gc_evac_sparsity_pct = pct;
}

HL_PRIM double hl_gc_get_evacuation_sparsity() {
	return (double)gc_evac_sparsity_pct / 100.0;
}

HL_PRIM double hl_gc_mark_micros() {
	return gc_stats.mark_duration_ms * 1000.0;
}

// The allocated totals count what was handed out: exact for the calling thread's allocations, while another thread's
// current buffers count as allocated until it hands them out or a collection drops them.
HL_API void hl_gc_profile_stats( unsigned long long *allocated, unsigned long long *allocations, unsigned long long *heap, unsigned long long *collections, unsigned long long *mark_micros ) {
	int64 unused_bytes = 0, unused_count = 0;
#	ifdef GC_TLAB
	gc_tlab_unused(hl_get_thread(),&unused_bytes,&unused_count);
#	endif
	*allocated = (unsigned long long)(gc_stats.total_allocated - gc_stats.discarded_bytes - unused_bytes);
	*allocations = (unsigned long long)(gc_stats.allocation_count - gc_stats.discarded_count - unused_count);
	*heap = (unsigned long long)gc_stats.pages_total_memory;
	*collections = (unsigned long long)gc_stats.mark_count;
	*mark_micros = (unsigned long long)(gc_stats.mark_duration_ms * 1000.0);
}

HL_PRIM void hl_gc_detailed_stats( double *allocated, double *allocations, double *collections, double *mark_micros ) {
	unsigned long long heap, allocated_value, allocation_value, collection_value, mark_value;
	hl_gc_profile_stats(&allocated_value,&allocation_value,&heap,&collection_value,&mark_value);
	*allocated = (double)allocated_value;
	*allocations = (double)allocation_value;
	*collections = (double)collection_value;
	*mark_micros = (double)mark_value;
}

HL_API void hl_gc_enable( bool b ) {
	gc_is_active = b;
}

HL_API int hl_gc_get_flags() {
	return gc_flags;
}

HL_API void hl_gc_set_flags( int f ) {
	gc_flags = f | (gc_flags & GC_STRESS);
	gc_flags_changed();
}

HL_API void hl_set_thread_flags( int flags, int mask ) {
	hl_thread_info *t = hl_get_thread();
	t->flags = (t->flags & ~mask) | flags;
}

GC_COLD HL_API void hl_gc_profile( bool b ) {
	if( b )
		gc_flags |= GC_PROFILE;
	else
		gc_flags &= GC_PROFILE;
	gc_flags_changed();
}

static FILE *fdump;
GC_COLD static void fdump_i( int i ) {
	fwrite(&i,1,4,fdump);
}
GC_COLD static void fdump_p( void *p ) {
	fwrite(&p,1,sizeof(void*),fdump);
}
GC_COLD static void fdump_d( void *p, int size ) {
	fwrite(p,1,size,fdump);
}

static hl_types_dump gc_types_dump = NULL;
HL_API void hl_gc_set_dump_types( hl_types_dump tdump ) {
	gc_types_dump = tdump;
}

GC_COLD static void gc_dump_block( void *block, int size ) {
	fdump_p(block);
	fdump_i(size);
}

GC_COLD static void gc_dump_block_ptr( void *block, int size ) {
	fdump_p(block);
	fdump_i(size);
	if( size >= (int)sizeof(void*) ) fdump_p(*(void**)block);
}

GC_COLD static void gc_dump_page( gc_pheader *p, int private_data ) {
	fdump_p(p->base);
	fdump_i(p->page_kind);
	fdump_i(p->page_size);
	fdump_i(private_data);
	if( p->page_kind & MEM_KIND_NOPTR ) {
		gc_iter_live_blocks(p, gc_dump_block_ptr); // only dump type
		fdump_p(NULL);
	} else {
		gc_iter_live_blocks(p,gc_dump_block);
		fdump_p(NULL);
		fdump_d(p->base, p->page_size);
	}
}

GC_COLD HL_API void hl_gc_dump_memory( const char *filename ) {
	int i;
	gc_global_lock(true);
	gc_stop_world(true);
	gc_mark();
	fdump = gc_fopen_utf8(filename,"wb");
	if( fdump == NULL ) {
		gc_stop_world(false);
		gc_global_lock(false);
		hl_error("Failed to open file");
		return;
	}

	// header
	fdump_d("HMD1",4);
	fdump_i(((sizeof(void*) == 8)?1:0) | ((sizeof(bool) == 4)?2:0));

	// pages
	int page_count, private_data;
	gc_get_stats(&page_count, &private_data);

	// all mallocs
	private_data += sizeof(gc_pheader) * page_count;
	private_data += sizeof(void*) * gc_roots_max;
	private_data += gc_threads.count * (sizeof(void*) + sizeof(hl_thread_info));
	for(i=0;i<1<<GC_LEVEL0_BITS;i++)
		if( hl_gc_page_map[i] != gc_level1_null )
			private_data += sizeof(void*) * (1<<GC_LEVEL1_BITS);

	fdump_i(private_data);
	int msize = global_mark_stack.size;
	for(i=0;i<GC_MAX_MARK_THREADS;i++)
		msize += mark_threads[i].stack.size;
	fdump_i(msize); // keep separate
	fdump_i(page_count);
	gc_iter_pages(gc_dump_page);

	// roots
	fdump_i(gc_roots_count);
	for(i=0;i<gc_roots_count;i++)
		fdump_p(*gc_roots[i]);
	// stacks
	fdump_i(gc_threads.count);
	for(i=0;i<gc_threads.count;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		fdump_p(t->stack_top);
		int size = (int)((void**)t->stack_top - (void**)t->stack_cur);
		fdump_i(size);
		fdump_d(t->stack_cur,size*sizeof(void*));
	}
	// types
#	define fdump_t(t)	fdump_i(t.kind); fdump_p(&t);
	fdump_t(hlt_i32);
	fdump_t(hlt_i64);
	fdump_t(hlt_f32);
	fdump_t(hlt_f64);
	fdump_t(hlt_dyn);
	fdump_t(hlt_array);
	fdump_t(hlt_array_storage);
	fdump_t(hlt_bytes);
	fdump_t(hlt_dynobj);
	fdump_t(hlt_bool);
	fdump_i(-1);
	if( gc_types_dump ) gc_types_dump(fdump_d);
	fclose(fdump);
	fdump = NULL;
	gc_stop_world(false);
	gc_global_lock(false);
}

typedef struct {
	hl_type *t;
	int count;
	int page_kinds;
	varray *arr;
	int index;
} gc_live_obj;
static gc_live_obj live_obj;

static void gc_count_live_block( void *block, int size ) {
	if( size < (int)sizeof(void*) ) return;
	hl_type *t = *(hl_type **)block;
	if( t != live_obj.t ) return;
	live_obj.count++;
	if( live_obj.index < live_obj.arr->size ) {
		vdynamic *value = hl_make_dyn(&block, live_obj.t);
		hl_gc_store_ref(&hl_aptr(live_obj.arr, vdynamic*)[live_obj.index],value,&hlt_dyn);
		live_obj.index++;
	}
}

static void gc_count_live_page( gc_pheader *p, int private_data ) {
	if( (1 << p->page_kind) & live_obj.page_kinds )
		gc_iter_live_blocks(p, gc_count_live_block);
}

GC_COLD HL_API int hl_gc_get_live_objects( hl_type *t, varray *arr ) {
	if( !hl_is_dynamic(t) ) return -1;
	gc_global_lock(true);
	gc_stop_world(true);
	gc_mark();

	live_obj.t = t;
	live_obj.count = 0;
	live_obj.page_kinds = (1 << MEM_KIND_DYNAMIC) + (1 << MEM_KIND_NOPTR);
	if( t->kind == HOBJ ) {
		live_obj.page_kinds = hl_get_obj_rt(t)->hasPtr ? 1 << MEM_KIND_DYNAMIC : 1 << MEM_KIND_NOPTR;
	}
	live_obj.arr = arr;
	live_obj.index = 0;
	gc_iter_pages(gc_count_live_page);

	gc_stop_world(false);
	gc_global_lock(false);
	return live_obj.count;
}

typedef struct {
	hl_type **types;
	int ntypes;
	int min_size;
	void **found;
	int count;
	int capacity;
	bool failed;
} gc_live_instances;
static gc_live_instances live_instances;

static void gc_collect_live_instance( void *block, int size ) {
	hl_type *t;
	if( size < live_instances.min_size ) return;
	t = *(hl_type**)block;
	for(int i=0;i<live_instances.ntypes;i++) {
		if( live_instances.types[i] != t ) continue;
		if( live_instances.count == live_instances.capacity ) {
			int capacity = live_instances.capacity ? live_instances.capacity * 2 : 64;
			void **found = (void**)realloc(live_instances.found,sizeof(void*) * capacity);
			if( found == NULL ) { live_instances.failed = true; return; }
			live_instances.found = found;
			live_instances.capacity = capacity;
		}
		live_instances.found[live_instances.count++] = block;
		return;
	}
}

static void gc_collect_live_instance_page( gc_pheader *p, int private_data ) {
	if( p->page_kind == MEM_KIND_DYNAMIC || p->page_kind == MEM_KIND_NOPTR )
		gc_iter_live_blocks(p, gc_collect_live_instance);
}

/*
 * Every live object whose type is one of `types`, after a full mark, in one pass over the heap. The array is linked into
 * the pinned lists before the world restarts, so its objects survive whatever references other threads drop next, and
 * whatever the caller's code overwrites; `hl_gc_live_instances_release` unpins and frees it. Returns the count, or -1
 * when out of memory.
 */
GC_COLD HL_API int hl_gc_live_instances( hl_type **types, int ntypes, void ***out ) {
	int min_size = 0;
	gc_pinned_list *pinned;
	*out = NULL;
	for(int i=0;i<ntypes;i++) {
		if( types[i]->kind != HOBJ ) return -1;
		// A smaller block cannot hold an instance; build the layout before the world stops.
		int size = hl_get_obj_rt(types[i])->size;
		if( min_size == 0 || size < min_size ) min_size = size;
	}
	pinned = (gc_pinned_list*)malloc(sizeof(gc_pinned_list));
	if( pinned == NULL ) return -1;
	gc_global_lock(true);
	gc_stop_world(true);
	gc_mark();
	live_instances.types = types;
	live_instances.ntypes = ntypes;
	live_instances.min_size = min_size;
	live_instances.found = NULL;
	live_instances.count = 0;
	live_instances.capacity = 0;
	live_instances.failed = false;
	gc_iter_pages(gc_collect_live_instance_page);
	if( !live_instances.failed ) {
		pinned->values = live_instances.found;
		pinned->count = live_instances.count;
		pinned->next = gc_pinned_lists;
		gc_pinned_lists = pinned;
	}
	gc_stop_world(false);
	gc_global_lock(false);
	if( live_instances.failed ) { free(live_instances.found); free(pinned); return -1; }
	// An empty result still gets an array, so release has something to find.
	if( pinned->values == NULL ) pinned->values = (void**)malloc(sizeof(void*));
	*out = pinned->values;
	return live_instances.count;
}

typedef struct {
	void **funs;
	int nfuns;
	void *types_lo;
	void *types_hi;
	bool noptr;
	void **found;
	int count;
	int capacity;
	bool failed;
} gc_live_closures;
static gc_live_closures live_closures;

static void gc_collect_live_closure( void *block, int size ) {
	vclosure *c = (vclosure*)block;
	if( size < (int)sizeof(vclosure) ) return;
	for(int i=0;i<live_closures.nfuns;i++) {
		if( c->fun != live_closures.funs[i] ) continue;
		if( live_closures.noptr ) {
			// A closure without a value (`hl_alloc_closure_void`, which patch code calls for OStaticClosure) lives on a page
			// of raw data, whose blocks need not start with a type: it counts only when it looks like one, its type one of
			// the module's, which is never read.
			if( c->hasValue || c->value != NULL || (void*)c->t < live_closures.types_lo || (void*)c->t >= live_closures.types_hi ) return;
		} else if( c->t == NULL || c->t->kind != HFUN )
			return; // every block of a dynamic page starts with its type, so only now that the code matches is it read
		if( live_closures.count == live_closures.capacity ) {
			int capacity = live_closures.capacity ? live_closures.capacity * 2 : 16;
			void **found = (void**)realloc(live_closures.found,sizeof(void*) * capacity);
			if( found == NULL ) { live_closures.failed = true; return; }
			live_closures.found = found;
			live_closures.capacity = capacity;
		}
		live_closures.found[live_closures.count++] = block;
		return;
	}
}

static void gc_collect_live_closure_page( gc_pheader *p, int private_data ) {
	if( p->page_kind != MEM_KIND_DYNAMIC && p->page_kind != MEM_KIND_NOPTR ) return;
	live_closures.noptr = p->page_kind == MEM_KIND_NOPTR;
	gc_iter_live_blocks(p, gc_collect_live_closure);
}

/*
 * Every live closure whose code is one of `funs`, after a full mark, pinned like `hl_gc_live_instances` until
 * `hl_gc_live_instances_release`. Closures the module made at load (OStaticClosure) are module memory, not GC blocks;
 * the module lists them itself. A closure without a value is raw data; it counts when its type is in
 * [types_lo,types_hi), the module's types. Returns the count, or -1 when out of memory.
 */
GC_COLD HL_API int hl_gc_live_closures( void **funs, int nfuns, void *types_lo, void *types_hi, void ***out ) {
	gc_pinned_list *pinned = (gc_pinned_list*)malloc(sizeof(gc_pinned_list));
	*out = NULL;
	if( pinned == NULL ) return -1;
	gc_global_lock(true);
	gc_stop_world(true);
	gc_mark();
	live_closures.funs = funs;
	live_closures.nfuns = nfuns;
	live_closures.types_lo = types_lo;
	live_closures.types_hi = types_hi;
	live_closures.found = NULL;
	live_closures.count = 0;
	live_closures.capacity = 0;
	live_closures.failed = false;
	gc_iter_pages(gc_collect_live_closure_page);
	if( !live_closures.failed ) {
		pinned->values = live_closures.found;
		pinned->count = live_closures.count;
		pinned->next = gc_pinned_lists;
		gc_pinned_lists = pinned;
	}
	gc_stop_world(false);
	gc_global_lock(false);
	if( live_closures.failed ) { free(live_closures.found); free(pinned); return -1; }
	if( pinned->values == NULL ) pinned->values = (void**)malloc(sizeof(void*));
	*out = pinned->values;
	return live_closures.count;
}

static struct {
	void *target;
	void *skip;
	void *block;
	int offset;
	bool typed;
	bool page_typed;
} gc_referrer;

static void gc_find_referrer_block( void *block, int size ) {
	void **words = (void**)block;
	if( gc_referrer.block != NULL || block == gc_referrer.skip ) return;
	for(int i=0;i<size/(int)sizeof(void*);i++)
		if( words[i] == gc_referrer.target ) {
			gc_referrer.block = block;
			gc_referrer.offset = i * (int)sizeof(void*);
			gc_referrer.typed = gc_referrer.page_typed;
			return;
		}
}

static void gc_find_referrer_page( gc_pheader *p, int private_data ) {
	if( gc_referrer.block != NULL || p->page_kind == MEM_KIND_NOPTR ) return;
	gc_referrer.page_typed = p->page_kind == MEM_KIND_DYNAMIC;
	gc_iter_live_blocks(p, gc_find_referrer_block);
}

/*
 * A live block other than `skip` that holds `target` in one of its words, after a full mark: `offset` is where, and
 * `typed` says whether the block starts with its type (a dynamic page) or is raw storage. NULL when no block holds it,
 * though a root (a global, a thread's stack, a native root) may. Meant for describing what keeps something alive; it scans
 * the whole heap.
 */
GC_COLD HL_API void *hl_gc_find_referrer( void *target, void *skip, int *offset, bool *typed ) {
	void *block;
	gc_global_lock(true);
	gc_stop_world(true);
	gc_mark();
	gc_referrer.target = target;
	gc_referrer.skip = skip;
	gc_referrer.block = NULL;
	gc_referrer.offset = 0;
	gc_referrer.typed = false;
	gc_iter_pages(gc_find_referrer_page);
	block = gc_referrer.block;
	*offset = gc_referrer.offset;
	*typed = gc_referrer.typed;
	gc_stop_world(false);
	gc_global_lock(false);
	return block;
}

HL_API void hl_gc_live_instances_release( void **instances ) {
	gc_pinned_list *found = NULL;
	if( instances == NULL ) return;
	gc_global_lock(true);
	for(gc_pinned_list **l=&gc_pinned_lists;*l;l=&(*l)->next)
		if( (*l)->values == instances ) {
			found = *l;
			*l = found->next;
			break;
		}
	gc_global_lock(false);
	if( found == NULL ) hl_fatal("Releasing instances that are not pinned");
	free(found->values);
	free(found);
}

HL_API void hl_gc_exclusive_begin() {
	gc_global_lock(true);
	gc_stop_world(true);
	gc_exclusive_depth++;
}

static bool gc_range_references( void **start, void **end, void *lo, void *hi ) {
	for(void **p = start; p < end; p++)
		if( (unsigned char*)*p >= (unsigned char*)lo && (unsigned char*)*p < (unsigned char*)hi ) return true;
	return false;
}

/*
 * Whether a stopped thread other than the caller may hold an address in [lo,hi): a word of its stack, saved registers or
 * saved stack data, which hold its return addresses. Only meaningful inside an exclusive section, where every other
 * thread is stopped with its context saved.
 */
HL_API bool hl_gc_threads_reference( void *lo, void *hi ) {
	for(int i=0;i<gc_threads.count;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		if( t == current_thread ) continue;
		if( gc_range_references((void**)t->stack_cur,(void**)t->stack_top,lo,hi)
			|| gc_range_references((void**)&t->gc_regs,(void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1),lo,hi)
			|| gc_range_references((void**)&t->extra_stack_data,(void**)&t->extra_stack_data + t->extra_stack_size,lo,hi) )
			return true;
	}
	return false;
}

static bool gc_range_holds( void **start, void **end, void *value ) {
	for(void **p = start; p < end; p++)
		if( *p == value ) return true;
	return false;
}

/*
 * What outside the heap holds `value`: 1 for a root (`hl_add_root`: a native's, or a module global), with `*root` the
 * root's address; 2 for a thread's stack, saved registers or saved stack data; 3, when nothing else holds it, for the
 * calling thread's registers or stack words its last collection saved; 0 for none. The calling thread counts
 * only for its frames above `stack_floor`, its callers'. Only meaningful inside an exclusive section.
 */
HL_API int hl_gc_root_holder( void *value, void *stack_floor, void ***root ) {
	int saved = 0;
	*root = NULL;
	for(int i=0;i<gc_roots_count;i++)
		if( *gc_roots[i] == value ) { *root = gc_roots[i]; return 1; }
	for(int i=0;i<gc_threads.count;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		if( t == current_thread ) {
			if( stack_floor && gc_range_holds((void**)stack_floor,(void**)t->stack_top,value) ) return 2;
			// What the last collection saved of this thread (its registers and the words around the collector's entry)
			// counts only when nothing else holds the value.
			if( gc_range_holds((void**)&t->gc_regs,(void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1),value)
				|| gc_range_holds((void**)&t->extra_stack_data,(void**)&t->extra_stack_data + t->extra_stack_size,value) )
				saved = 3;
			continue;
		}
		if( gc_range_holds((void**)t->stack_cur,(void**)t->stack_top,value)
			|| gc_range_holds((void**)&t->gc_regs,(void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1),value)
			|| gc_range_holds((void**)&t->extra_stack_data,(void**)&t->extra_stack_data + t->extra_stack_size,value) )
			return 2;
	}
	return saved;
}

HL_API void hl_gc_exclusive_end() {
	if( gc_exclusive_depth <= 0 ) hl_fatal("Unbalanced exclusive GC section");
	gc_exclusive_depth--;
	gc_stop_world(false);
	gc_global_lock(false);
}

#ifdef HL_VCC
#	pragma optimize( "", off )
#endif
HL_API vdynamic *hl_debug_call( int mode, vdynamic *v ) {
	return NULL;
}
#ifdef HL_VCC
#	pragma optimize( "", on )
#endif

DEFINE_PRIM(_VOID, gc_major, _NO_ARG);
DEFINE_PRIM(_VOID, gc_free_block, _BYTES);
DEFINE_PRIM(_VOID, gc_collect, _NO_ARG);
DEFINE_PRIM(_VOID, gc_trim, _NO_ARG);
DEFINE_PRIM(_BOOL, gc_allow_moving, _NO_ARG);
DEFINE_PRIM(_BOOL, gc_compact, _F64 _F64 _F64);
DEFINE_PRIM(_F64, gc_trigger_bytes, _NO_ARG);
DEFINE_PRIM(_VOID, gc_enable, _BOOL);
DEFINE_PRIM(_VOID, gc_profile, _BOOL);
DEFINE_PRIM(_VOID, gc_stats, _REF(_F64) _REF(_F64) _REF(_F64));
DEFINE_PRIM(_F64, gc_total_allocated, _NO_ARG);
DEFINE_PRIM(_F64, gc_collections, _NO_ARG);
DEFINE_PRIM(_F64, gc_mark_micros, _NO_ARG);
DEFINE_PRIM(_F64, gc_last_pause_micros, _NO_ARG);
DEFINE_PRIM(_F64, gc_max_pause_micros, _NO_ARG);
DEFINE_PRIM(_F64, gc_heap_bytes, _NO_ARG);
DEFINE_PRIM(_F64, gc_allocated_since_collection, _NO_ARG);
DEFINE_PRIM(_VOID, gc_set_mark_threshold, _F64);
DEFINE_PRIM(_VOID, gc_set_min_trigger, _F64);
DEFINE_PRIM(_F64, gc_get_min_trigger, _NO_ARG);
DEFINE_PRIM(_VOID, gc_set_live_ratio, _F64);
DEFINE_PRIM(_VOID, gc_set_heap_target, _F64);
DEFINE_PRIM(_F64, gc_get_heap_target, _NO_ARG);
DEFINE_PRIM(_F64, gc_get_live_ratio, _NO_ARG);
DEFINE_PRIM(_F64, gc_get_mark_threshold, _NO_ARG);
DEFINE_PRIM(_VOID, gc_set_evacuation, _BOOL);
DEFINE_PRIM(_BOOL, gc_get_evacuation, _NO_ARG);
DEFINE_PRIM(_VOID, gc_set_evacuation_budget, _F64);
DEFINE_PRIM(_F64, gc_get_evacuation_budget, _NO_ARG);
DEFINE_PRIM(_VOID, gc_set_evacuation_sparsity, _F64);
DEFINE_PRIM(_F64, gc_get_evacuation_sparsity, _NO_ARG);
DEFINE_PRIM(_BOOL, gc_set_concurrent_mark, _BOOL);
DEFINE_PRIM(_BOOL, gc_get_concurrent_mark, _NO_ARG);
DEFINE_PRIM(_BOOL, gc_keep_young, _NO_ARG);
DEFINE_PRIM(_BOOL, gc_set_policy, _I32);
DEFINE_PRIM(_VOID, gc_detailed_stats, _REF(_F64) _REF(_F64) _REF(_F64) _REF(_F64));
DEFINE_PRIM(_VOID, gc_dump_memory, _BYTES);
DEFINE_PRIM(_VOID, gc_census_start, _I32);
DEFINE_PRIM(_VOID, gc_census_stop, _NO_ARG);
DEFINE_PRIM(_VOID, gc_census_reset, _NO_ARG);
DEFINE_PRIM(_VOID, gc_census_dump, _BYTES);
DEFINE_PRIM(_I32, gc_get_live_objects, _TYPE _ARR);
DEFINE_PRIM(_I32, gc_get_flags, _NO_ARG);
DEFINE_PRIM(_VOID, gc_set_flags, _I32);
DEFINE_PRIM(_DYN, debug_call, _I32 _DYN);
DEFINE_PRIM(_VOID, blocking, _BOOL);
DEFINE_PRIM(_VOID, gc_safepoint, _NO_ARG);
DEFINE_PRIM(_VOID, set_thread_flags, _I32 _I32);

// Keep JIT-only descriptor preparation and rare refill out of ordinary runtime
// text to avoid displacing hot map/cast code on ELF targets.
#if defined(__linux__) && defined(__x86_64__) && defined(__GNUC__)
#define GC_JIT_COLD __attribute__((cold,section(".hl_jit_cold")))
#else
#define GC_JIT_COLD
#endif

// Their guard is the word the ordinary allocator tests, so runtime policy and generated code stay in sync.
HL_API GC_JIT_COLD bool hl_jit_box_prepare(hl_type *type, hl_jit_alloc_data *data) {
#ifdef GC_JIT_INLINE_ALLOC
	if(type->kind != HI32 || type->gc_owner != NULL || sizeof(vdynamic) != 16) return false;
	memset(data,0,sizeof(*data));
	data->type = type; data->block = sizeof(vdynamic);
	intptr_t tls = (intptr_t)((uintptr_t)&current_thread - (uintptr_t)__builtin_thread_pointer());
	if(tls < (-2147483647-1) || tls > 2147483647) return false;
	data->tls_offset = (int)tls;
#ifdef HL_GC_LINES
	data->line_bitmap_bytes = GC_LINES_BITMAP_BYTES;
	data->slot_offset = MEM_KIND_NOPTR * sizeof(gc_tlab_slot);
#else
	data->slot_offset = (((sizeof(vdynamic) >> GC_ALIGN_BITS)-1) << PAGE_KIND_BITS | MEM_KIND_NOPTR) * sizeof(gc_tlab_slot);
#endif
	gc_tlab_describe_guards(data);
	return true;
#else
	(void)type; (void)data; return false;
#endif
}

HL_API GC_JIT_COLD vdynamic *hl_jit_box_slow(hl_type *type) {
	hl_gc_safepoint();
	return hl_alloc_dynamic(type);
}

#undef GC_JIT_COLD
#include "gc_census.c"
