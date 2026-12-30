/* Included by gc.c. Concurrent marking: HL_GC_CONCURRENT_MARK=1 marks the heap while the program runs, with two short
 * pauses per collection instead of one long one. Off by default.
 *
 * Initial mark (pause): the roots, the threads' stacks and registers are marked into a second set of mark bits per page
 * (cm_bmp), and the snapshot-at-the-beginning barrier turns on. The world resumes.
 *
 * Concurrent mark: worker threads (HL_GC_CONCURRENT_THREADS, 2 by default) follow what the roots reach, in cm_bmp,
 * while the program allocates and stores. The barrier keeps everything reachable at the snapshot marked:
 *   - before a pointer slot is overwritten, the value it held is shaded (marked and queued for the workers): compiled
 *     code loads the old value before its store, gc_write.h's helpers read the slots before they write them;
 *   - a store the C runtime records after the fact (hl_gc_record_write) shades the values it stored.
 * What is allocated during the mark is live for this collection ("black"): the runs handed out are marked in cm_bmp as
 * they are taken, in the allocator's slow path, so the allocation fast paths, inline and buffered, are unchanged and the
 * remark has no list of them to go through. The workers do not
 * follow a block allocated during the mark: its slots held nothing at the snapshot, and what it is given later is reached
 * otherwise or allocated after the snapshot. The page bits the allocator keeps (bmp) tell them apart: with concurrent
 * marking every run is marked in bmp as it is handed out between two marks, so a block whose bmp bit is set was allocated
 * at the snapshot and is never handed out again before the remark, as nothing is freed during a mark. A block whose
 * bit is clear was free then: it is marked when a stale word reaches it, but its contents, which a new owner may be
 * writing, are never read.
 *
 * Remark (pause): the roots and stacks are marked again, the workers drain what is left (the barrier's queue, a final
 * pass over the roots), the allocation buffers' blocks not handed out are unmarked, and cm_bmp becomes the page's marks:
 * the allocator then sweeps lazily from them as after a stop-the-world mark. Finalizers run, the empty pages go back.
 * Nothing in the pause walks the heap's pages block by block: the live bytes a trigger set by hl_gc_set_live_ratio
 * reads are counted as blocks are marked (gc_cm_marked_bytes), not by sweeping each page to count its free bytes.
 *
 * During a mark nothing is freed (hl_gc_free_block's blocks wait for its end, the empty-page sweeper for the next
 * collection), so no block the workers may read is handed out again and no page goes away under them. hl_gc_major runs a
 * whole concurrent mark, which its caller waits for blocked (HL_GC_CONCURRENT_EXPLICIT=0: a stop-the-world collection
 * instead); hl_gc_trim waits for a mark under way to finish the same way, so a host that collects and trims between two
 * tasks (hl_gc_collect starting the mark) gets that collection before the next task starts; the owner and census calls
 * that collect abandon a mark under way and collect with the world stopped. HL_GC_CONCURRENT_VERIFY checks each remark
 * against a mark from scratch (gc_cm_verify_marks).
 * Young collections, the card checker, HL_GC_MEASURE, HL_GC_STRESS, HL_GC_FREE_VERIFY, evacuation and line pages keep
 * concurrent marking off. HL_GC_CONCURRENT_LOG=<file> (or 1 for stderr) writes a line per collection.
 *
 * HL_GC_CONCURRENT_MARK=1 or --gc-concurrent-mark turns it on before anything is allocated; hl_gc_set_concurrent_mark turns it on or off later.
 * Turning it on then collects once with the world stopped, so that every block allocated before has its bmp bit as if
 * it had been on from the start: what that collection found alive is marked, and nothing is handed out before the
 * allocator marks runs as it hands them out. Code compiled before keeps its barrier (hl_gc_satb_enabled).
 */

#define GC_CM_CHUNK 1024

static void gc_census_after_mark( int collection );

typedef struct gc_cm_chunk {
	struct gc_cm_chunk *next;
	int count;
	void *items[GC_CM_CHUNK];
} gc_cm_chunk;

// A worker's own stack of blocks to scan, or the pausing thread's, and the bytes of the blocks it marked.
typedef struct {
	void **items;
	int count;
	int size;
	int64 marked;
} gc_cm_local;

typedef struct {
	gc_pheader *page;
	int bid;
	int count;
} gc_cm_run_taken;

#define GC_CM_MAX_WORKERS 16

int hl_gc_satb_active = 0;
static int gc_cm_nworkers = 2;
/* Work, the barrier's chunk being filled, idle workers: under the mark's lock, a plain lock and conditions. hl_condition
 * would make a mutator that waits for it blocked, a point where the world can stop in the middle of a barrier.
 * The workers wait on one condition, for work, a mark starting or bits to clear; the collector and a caller of
 * hl_gc_major wait on the other, for the workers going idle, the bits cleared or a collection ending. With one, the
 * last worker to go idle woke the others, which went idle again and woke it: they never slept. */
#if !defined(HL_THREADS)
static void gc_cm_lock( void ) {}
static void gc_cm_unlock( void ) {}
static void gc_cm_wait( void ) {}
static void gc_cm_notify( void ) {}
static void gc_cm_worker_wait( void ) {}
static void gc_cm_worker_wait_briefly( void ) {}
static void gc_cm_wake_workers( void ) {}
static void gc_cm_wake_worker( void ) {}
static void gc_cm_sync_init( void ) {}
#elif defined(HL_WIN)
static CRITICAL_SECTION gc_cm_lock_cs;
static CONDITION_VARIABLE gc_cm_done_cv, gc_cm_work_cv;
static void gc_cm_lock( void ) { EnterCriticalSection(&gc_cm_lock_cs); }
static void gc_cm_unlock( void ) { LeaveCriticalSection(&gc_cm_lock_cs); }
static void gc_cm_wait( void ) { SleepConditionVariableCS(&gc_cm_done_cv,&gc_cm_lock_cs,INFINITE); }
static void gc_cm_notify( void ) { WakeAllConditionVariable(&gc_cm_done_cv); }
static void gc_cm_worker_wait( void ) { SleepConditionVariableCS(&gc_cm_work_cv,&gc_cm_lock_cs,INFINITE); }
static void gc_cm_worker_wait_briefly( void ) { SleepConditionVariableCS(&gc_cm_work_cv,&gc_cm_lock_cs,2); }
static void gc_cm_wake_workers( void ) { WakeAllConditionVariable(&gc_cm_work_cv); }
static void gc_cm_wake_worker( void ) { WakeConditionVariable(&gc_cm_work_cv); }
static void gc_cm_sync_init( void ) {
	InitializeCriticalSection(&gc_cm_lock_cs);
	InitializeConditionVariable(&gc_cm_done_cv);
	InitializeConditionVariable(&gc_cm_work_cv);
}
#else
static pthread_mutex_t gc_cm_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gc_cm_done_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t gc_cm_work_cv = PTHREAD_COND_INITIALIZER;
static void gc_cm_lock( void ) { pthread_mutex_lock(&gc_cm_mutex); }
static void gc_cm_unlock( void ) { pthread_mutex_unlock(&gc_cm_mutex); }
static void gc_cm_wait( void ) { pthread_cond_wait(&gc_cm_done_cv,&gc_cm_mutex); }
static void gc_cm_notify( void ) { pthread_cond_broadcast(&gc_cm_done_cv); }
static void gc_cm_worker_wait( void ) { pthread_cond_wait(&gc_cm_work_cv,&gc_cm_mutex); }
static void gc_cm_worker_wait_briefly( void ) {
	struct timespec t;
	clock_gettime(CLOCK_REALTIME,&t);
	t.tv_nsec += 2000000;
	if( t.tv_nsec >= 1000000000 ) { t.tv_sec++; t.tv_nsec -= 1000000000; }
	pthread_cond_timedwait(&gc_cm_work_cv,&gc_cm_mutex,&t);
}
static void gc_cm_wake_workers( void ) { pthread_cond_broadcast(&gc_cm_work_cv); }
static void gc_cm_wake_worker( void ) { pthread_cond_signal(&gc_cm_work_cv); }
static void gc_cm_sync_init( void ) {}
#endif
static gc_cm_chunk *gc_cm_work = NULL;
static gc_cm_chunk *gc_cm_barrier_chunk = NULL;
static gc_cm_chunk *gc_cm_spare = NULL;
// Written under the mark's lock; a busy worker reads it without, to share its stack with the idle ones (gc_cm_process).
static volatile int gc_cm_idle = 0;
// Whether workers may take work: off while the collector pauses or abandons a mark.
static volatile int gc_cm_run = 0;
// Every worker idle with no work left: the remark can run.
static volatile int gc_cm_drained = 0;
// The runs handed out since the initial mark, and their bytes (under the global lock).
static int gc_cm_taken_count = 0;
static int64 gc_cm_taken_bytes = 0;
// The allocation buffers' blocks not handed out at the remark: taken, but not allocated.
static gc_cm_run_taken *gc_cm_unused_runs = NULL;
static int gc_cm_unused_count = 0, gc_cm_unused_max = 0;
static bool gc_cm_finishing = false;
static FILE *gc_cm_log = NULL;
static int gc_cm_cycles = 0;
static double gc_cm_started_at, gc_cm_initial_ms, gc_cm_drained_at;
static int64 gc_cm_barrier_shades = 0;
/*
	The bytes of the blocks marked in cm_bmp, counted as they are marked: by the workers and the pausing thread in their
	gc_cm_local, added here when they stop, by the barrier at once, and by the remark for the runs allocated during the mark
	(less what the allocation buffers did not hand out). At the remark it is the bytes of every block cm_bmp holds, which with
	the pages' own space (gc_allocator_block_space) gives the live bytes without a page walk (gc_cm_finish).
	HL_GC_CONCURRENT_VERIFY checks it against the marks.
*/
static int64 gc_cm_marked_bytes = 0;
static HL_INLINE void gc_cm_add_marked( int64 bytes ) {
	if( !bytes ) return;
#	if defined(HL_VCC)
	InterlockedExchangeAdd64(&gc_cm_marked_bytes,bytes);
#	else
	__sync_fetch_and_add(&gc_cm_marked_bytes,bytes);
#	endif
}
// HL_GC_CONCURRENT_VERIFY: checks each remark against a mark from scratch (gc_cm_verify_marks).
static int gc_cm_verify = 0;
static int64 gc_cm_verify_misses = 0;
// HL_GC_CONCURRENT_TEST_DROP=1: the barrier shades nothing, so a test can show the verifier and the program notice.
static bool gc_cm_test_drop = false;

/*
	The blocks hl_gc_free_block frees during a mark, freed once it ends (gc_cm_free_deferred) with the workers stopped.
	Left to the next collection instead, a block a stale word still reaches, such as an array's storage before it grew,
	would stay allocated as long as that word does, where outside a mark it is free at once.
*/
static void gc_free_now( void *block );
static void **gc_cm_freed = NULL;
static int gc_cm_freed_count = 0, gc_cm_freed_max = 0;

static void gc_cm_defer_free( void *block ) {
	if( gc_cm_freed_count == gc_cm_freed_max ) {
		gc_cm_freed_max = gc_cm_freed_max ? gc_cm_freed_max * 2 : 4096;
		gc_cm_freed = (void**)realloc(gc_cm_freed,sizeof(void*) * gc_cm_freed_max);
		if( !gc_cm_freed ) out_of_memory("concurrent mark frees");
	}
	gc_cm_freed[gc_cm_freed_count++] = block;
}

// With the mark over, before the pages are listed for clearing: freeing a large block frees its page.
static void gc_cm_free_deferred( void ) {
	int count = gc_cm_freed_count;
	gc_cm_freed_count = 0;
	for(int i=0;i<count;i++) {
		void *block = gc_cm_freed[i];
		// after a remark the pages' marks are its own: a freed block it found is no longer live (an abandoned mark's count
		// is not read)
		gc_pheader *ph = GC_GET_PAGE(block);
		int bid = ph && INPAGE(block,ph) && ph->bmp ? gc_allocator_get_block_id(ph,block) : -1;
		if( bid >= 0 && (ph->bmp[bid >> 3] & (1 << (bid & 7))) ) gc_cm_marked_bytes -= gc_allocator_block_bytes(ph,bid);
		gc_free_now(block);
	}
}

static void gc_cm_clear_bits( void ) {
	GC_EACH_PAGE(ph) {
		if( ph->cm_bmp ) MZERO(ph->cm_bmp,(ph->block_count + 7) >> 3);
	}
}

/*
	After the remark the old marks, now each page's cm_bmp, are cleared for the next mark by a worker, outside the pause.
	The pages are listed in the pause; until the worker is done no page goes away (gc_free_page and the empty-page sweep
	wait for it) and no mark starts.
*/
#define GC_CM_CLEAR_NONE	0
#define GC_CM_CLEAR_PENDING	1
#define GC_CM_CLEAR_RUNNING	2
static gc_pheader **gc_cm_clear_pages = NULL;
static int gc_cm_clear_count = 0, gc_cm_clear_max = 0;

static HL_INLINE void gc_cm_store_release( volatile int *flag, int value ) {
#if defined(__GNUC__)
	__atomic_store_n(flag,value,__ATOMIC_RELEASE);
#else
	gc_release_fence();
	*flag = value;
#endif
}

static void gc_cm_clear_listed( void ) {
	for(int i=0;i<gc_cm_clear_count;i++) {
		gc_pheader *ph = gc_cm_clear_pages[i];
		MZERO(ph->cm_bmp,(ph->block_count + 7) >> 3);
	}
	gc_cm_clear_count = 0;
}

/*
	In the pause: lists the pages for a worker, or clears them now without a sweeper thread to wait for them. Returns
	whether the workers are to be woken for it, which the caller does once the world runs again (as gc_cm_start does).
*/
static bool gc_cm_clear_later( void ) {
	if( !gc_sweeper_enabled ) {
		gc_cm_clear_bits();
		return false;
	}
	gc_cm_clear_count = 0;
	GC_EACH_PAGE(ph) {
		if( !ph->cm_bmp ) continue;
		if( gc_cm_clear_count == gc_cm_clear_max ) {
			gc_cm_clear_max = gc_cm_clear_max ? gc_cm_clear_max * 2 : 4096;
			gc_cm_clear_pages = (gc_pheader**)realloc(gc_cm_clear_pages,sizeof(gc_pheader*) * gc_cm_clear_max);
			if( !gc_cm_clear_pages ) out_of_memory("concurrent mark pages");
		}
		gc_cm_clear_pages[gc_cm_clear_count++] = ph;
	}
	gc_cm_lock();
	gc_cm_store_release(&gc_cm_clear_state,GC_CM_CLEAR_PENDING);
	gc_cm_unlock();
	return true;
}

// Waits until the old marks are cleared: before a mark starts or a page is freed.
static void gc_cm_wait_cleared( void ) {
	// read without the mark's lock: when the worker is done, the bits it zeroed come with its state
	if( !gc_load_acquire(&gc_cm_clear_state) ) return;
	gc_cm_lock();
	// the remark wakes the workers for it after its pause: freeing a page within it (a finalizer can) wakes them first
	if( gc_cm_clear_state == GC_CM_CLEAR_PENDING ) gc_cm_wake_workers();
	while( gc_cm_clear_state != GC_CM_CLEAR_NONE ) gc_cm_wait();
	gc_cm_unlock();
}

/*
	Choose the JIT barrier once, including for code compiled before a runtime toggle. New blocks
	are black and their initialization needs no barrier under SATB. Shading only the new value of
	a store would miss a reference moved from an unscanned object into a fresh enum payload:
	the remark can see the new enum but will never scan it.
*/
static bool gc_cm_satb_code = false;
HL_API bool hl_gc_satb_enabled( void ) {
	return gc_cm_satb_code;
}

// Lock-free page-map lookup for concurrent mark workers and barriers: pairs with __ATOMIC_RELEASE in gc_page_attach.
static HL_INLINE gc_pheader *gc_cm_get_page( void *ptr ) {
	int_val h = gc_hash(ptr);
#if defined(__GNUC__)
	gc_pheader **level = __atomic_load_n(&hl_gc_page_map[h >> (GC_MASK_BITS + GC_LEVEL1_BITS)],__ATOMIC_ACQUIRE);
	return __atomic_load_n(&level[(h >> GC_MASK_BITS) & GC_LEVEL1_MASK],__ATOMIC_ACQUIRE);
#else
	gc_pheader **level = hl_gc_page_map[h >> (GC_MASK_BITS + GC_LEVEL1_BITS)];
	gc_acquire_fence();
	gc_pheader *page = level[(h >> GC_MASK_BITS) & GC_LEVEL1_MASK];
	gc_acquire_fence();
	return page;
#endif
}

static HL_INLINE bool gc_cm_bit_set( gc_pheader *page, int bid ) {
	unsigned char *a = &page->cm_bmp[bid >> 3];
	unsigned char bit = (unsigned char)(1 << (bid & 7));
#	if defined(__GNUC__)
	if( (__atomic_load_n(a,__ATOMIC_RELAXED) & bit) != 0 ) return false;
#	else
	if( (*(volatile unsigned char*)a & bit) != 0 ) return false;
#	endif
#	if defined(HL_VCC)
	return ((unsigned)InterlockedOr8((char*)a,(char)bit) & bit) == 0;
#	else
	return (__sync_fetch_and_or(a,bit) & bit) == 0;
#	endif
}

static gc_cm_chunk *gc_cm_chunk_alloc_locked( void ) {
	gc_cm_chunk *c = gc_cm_spare;
	if( c ) gc_cm_spare = c->next;
	else {
		c = (gc_cm_chunk*)malloc(sizeof(gc_cm_chunk));
		if( !c ) out_of_memory("concurrent mark chunk");
	}
	c->next = NULL;
	c->count = 0;
	return c;
}

static void gc_cm_local_push( gc_cm_local *l, void *p ) {
	if( l->count == l->size ) {
		int nsize = l->size ? l->size * 2 : 4096;
		void **n = (void**)realloc(l->items,sizeof(void*) * nsize);
		if( !n ) out_of_memory("concurrent mark stack");
		l->items = n;
		l->size = nsize;
	}
	l->items[l->count++] = p;
}

// Moves the whole local stack to the shared work list. The caller holds the mark's lock.
static void gc_cm_give_locked( gc_cm_local *l ) {
	while( l->count > 0 ) {
		gc_cm_chunk *c = gc_cm_chunk_alloc_locked();
		int n = l->count < GC_CM_CHUNK ? l->count : GC_CM_CHUNK;
		l->count -= n;
		memcpy(c->items,l->items + l->count,n * sizeof(void*));
		c->count = n;
		c->next = gc_cm_work;
		gc_cm_work = c;
	}
}

// A chunk of work, from the list or else the barrier's partial chunk, or NULL. The caller holds the mark's lock.
static gc_cm_chunk *gc_cm_take_locked( void ) {
	gc_cm_chunk *c = gc_cm_work;
	if( c ) {
		gc_cm_work = c->next;
		return c;
	}
	c = gc_cm_barrier_chunk;
	if( c && c->count ) {
		gc_cm_barrier_chunk = NULL;
		return c;
	}
	return NULL;
}

static HL_INLINE bool gc_cm_has_work_locked( void ) {
	return gc_cm_work != NULL || (gc_cm_barrier_chunk && gc_cm_barrier_chunk->count);
}

/* Whether block `bid` was allocated at the snapshot. A block that was not is either allocated during the mark, marked as
 * it is handed out (gc_cm_taken), or free: neither is marked or followed here. bmp does not change during a mark. */
static HL_INLINE bool gc_cm_snapshot_block( gc_pheader *page, int bid ) {
	return (page->bmp[bid >> 3] & (1 << (bid & 7))) != 0;
}

// Marks the block `p` points to (the start of one, or inside one with `interior`), and queues it when it can hold
// pointers.
static HL_INLINE void gc_cm_mark_word( gc_cm_local *l, void *p, bool interior ) {
	gc_pheader *page = gc_cm_get_page(p);
	if( !page || !INPAGE(p,page) || !page->cm_bmp ) return;
#	ifdef GC_INTERIOR_POINTERS
	int bid = interior ? gc_allocator_get_block_interior(page,&p) : gc_allocator_get_block_id(page,p);
#	else
	int bid = gc_allocator_get_block_id(page,p);
#	endif
	if( bid < 0 || !gc_cm_snapshot_block(page,bid) || !gc_cm_bit_set(page,bid) ) return;
	l->marked += gc_allocator_block_bytes(page,bid);
	if( MEM_HAS_PTR(page->page_kind) ) gc_cm_local_push(l,p);
}

ASAN_DISABLE
static void gc_cm_mark_range( gc_cm_local *l, void *start, void *end ) {
	void **cur = (void**)start;
	while( (char*)cur + sizeof(void*) <= (char*)end ) {
		void *p = *cur++;
		if( p ) gc_cm_mark_word(l,p,true);
	}
}

// The roots, pinned values and the threads' stacks and registers, as gc_mark_from_roots reads them; the world is stopped.
static void gc_cm_mark_roots( gc_cm_local *l ) {
	for(int i=0;i<gc_roots_count;i++) {
		void *p = *gc_roots[i];
		if( p ) gc_cm_mark_word(l,p,false);
	}
	for(gc_pinned_list *pl=gc_pinned_lists;pl;pl=pl->next)
		gc_cm_mark_range(l,pl->values,pl->values + pl->count);
	if( gc_pin_table.count ) {
		gc_move_lock();
		for(size_t i = 0; i < gc_pin_table.capacity; i++) {
			void *block = gc_pin_table.entries[i].block;
			if( block && block != GC_MOVE_TOMBSTONE ) gc_cm_mark_word(l,block,false);
		}
		gc_move_unlock();
	}
	for(int i=0;i<gc_threads.count;i++) {
		hl_thread_info *t = gc_threads.threads[i];
		gc_cm_mark_range(l,t->stack_cur,t->stack_top);
		gc_cm_mark_range(l,&t->gc_regs,(void**)&t->gc_regs + (sizeof(jmp_buf) / (sizeof(void*)) - 1));
		gc_cm_mark_range(l,&t->extra_stack_data,(void**)&t->extra_stack_data + t->extra_stack_size);
	}
}

/*
	Scans one block for the workers: the layouts are gc_flush_mark's. Only a block allocated at the snapshot is read (see
	the top of the file); its slots may change under the scan, but only from one pointer to another, which the barrier
	covers. The size a type gives is checked against the page, as a stale word can reach a block of another size.
*/
static void gc_cm_scan( gc_cm_local *l, void **block ) {
	gc_pheader *page = gc_cm_get_page(block);
	if( !page || !INPAGE(block,page) || !MEM_HAS_PTR(page->page_kind) ) return;
	size_t offset = (size_t)((unsigned char*)block - page->base);
	int sbid = gc_allocator_block_index(page,offset);
	if( sbid >= page->block_count || !gc_cm_snapshot_block(page,sbid) ) return;
	int limit = (int)(((size_t)page->page_size - offset) / HL_WSIZE);
	unsigned int *mark_bits = NULL;
	int pos = 0, nwords, size;
	if( page->page_kind == MEM_KIND_DYNAMIC ) {
		hl_type *t = *(hl_type**)block;
		if( !t ) return;
		if( t->mark_bits && t->kind != HFUN ) {
			mark_bits = t->mark_bits;
			if( t->kind == HOBJ || t->kind == HSTRUCT ) {
				size = t->obj->rt ? t->obj->rt->size : gc_allocator_fast_block_size(page,block);
				nwords = (size + HL_WSIZE - 1) / HL_WSIZE;
				block++;
				pos++;
			} else if( t->kind == HENUM ) {
				int idx = ((venum*)block)->index;
				if( idx < 0 || idx >= t->tenum->nconstructs ) return;
				size = t->tenum->constructs[idx].size;
				nwords = (size + HL_WSIZE - 1) / HL_WSIZE - 2;
				mark_bits += idx;
				block += 2;
				limit -= 2;
			} else if( t->kind == HDYNOBJ ) {
				nwords = (int)(sizeof(vdynobj) / HL_WSIZE);
				block++;
				pos++;
			} else {
				nwords = gc_allocator_fast_block_size(page,block) / HL_WSIZE;
				block++;
				pos++;
			}
		} else if( t == &hlt_array_storage ) {
			nwords = gc_allocator_fast_block_size(page,block) / HL_WSIZE;
			block++;
			pos++;
		} else if( t->kind == HFUN ) {
			vclosure *cl = (vclosure*)block;
			int has = cl->hasValue;
			if( !has ) return;
			mark_bits = has == 2 ? gc_closure_wrap_mark_bits : gc_closure_val_mark_bits;
			nwords = (has == 2 ? (int)sizeof(vclosure_wrapper) : (int)sizeof(vclosure)) / HL_WSIZE;
			block++;
			pos++;
		} else if( t->kind == HBYTES || t->kind == HDYN || t->kind == HTYPE || t->kind == HREF || t->kind == HABSTRACT || t->kind == HNULL || t->kind == HMETHOD ) {
			mark_bits = gc_box_mark_bits;
			nwords = (int)(sizeof(vdynamic) / HL_WSIZE);
			block++;
			pos++;
		} else
			nwords = gc_allocator_fast_block_size(page,block) / HL_WSIZE;
	} else
		nwords = gc_allocator_fast_block_size(page,block) / HL_WSIZE;
	if( nwords > limit ) nwords = limit;
	while( pos < nwords ) {
		if( mark_bits && (mark_bits[pos >> 5] & (1u << (pos & 31))) == 0 ) {
			pos++;
			block++;
			continue;
		}
#	if defined(__GNUC__)
		void *p = __atomic_load_n(block,__ATOMIC_RELAXED);
#	else
		void *p = *(void* volatile*)block;
#	endif
		block++;
		pos++;
		if( p ) gc_cm_mark_word(l,p,false);
	}
}

// Scans the local stack until it is empty, sharing work with idle workers, or until the collector pauses the workers.
static void gc_cm_process( gc_cm_local *l ) {
	int n = 0;
	while( l->count > 0 ) {
		gc_cm_scan(l,(void**)l->items[--l->count]);
		if( (++n & 255) == 0 ) {
			if( !gc_cm_run ) return;
			if( gc_cm_idle > 0 && l->count > GC_CM_CHUNK * 2 ) {
				gc_cm_lock();
				gc_cm_chunk *c = gc_cm_chunk_alloc_locked();
				// the oldest entries: the ones nearer the roots, which lead to more work
				memcpy(c->items,l->items,GC_CM_CHUNK * sizeof(void*));
				memmove(l->items,l->items + GC_CM_CHUNK,(l->count - GC_CM_CHUNK) * sizeof(void*));
				l->count -= GC_CM_CHUNK;
				c->count = GC_CM_CHUNK;
				c->next = gc_cm_work;
				gc_cm_work = c;
				gc_cm_wake_worker();
				gc_cm_unlock();
			}
		}
	}
}

static void gc_cm_worker_main( void *param ) {
	// Never stall on the profiler pool if spawned while another thread holds GC/profiler locks.
	hl_prof_no_wait(true);
	char name[32];
	snprintf(name,sizeof(name),"hl.gc.cmark.%d",(int)(int_val)param);
	hl_thread_set_name(hl_thread_current(),name);
	gc_cm_local local = {0};
	gc_cm_lock();
	while( true ) {
		gc_cm_chunk *c;
		while( true ) {
			if( gc_cm_clear_state == GC_CM_CLEAR_PENDING ) {
				gc_cm_store_release(&gc_cm_clear_state,GC_CM_CLEAR_RUNNING);
				gc_cm_unlock();
				gc_cm_clear_listed();
				gc_cm_lock();
				// Release-store pairs with lock-free gc_load_acquire(&gc_cm_clear_state) in gc_cm_wait_cleared
				// and gc_allocator_sweep_slice so all cleared cm_bmp bytes are visible before state becomes NONE.
				gc_cm_store_release(&gc_cm_clear_state,GC_CM_CLEAR_NONE);
				gc_cm_notify();
				// the empty-page sweep waited for the bits (gc_allocator_sweep_slice)
				if( gc_sweeper_enabled ) gc_wake_sweeper();
				continue;
			}
			if( gc_cm_run && (c = gc_cm_take_locked()) != NULL ) break;
			// A worker paused with work still in hand gives it back before it waits.
			if( local.count ) gc_cm_give_locked(&local);
			gc_cm_idle++;
			// the last worker to go idle wakes the collector: drained when no work is left, paused either way
			if( gc_cm_idle == gc_cm_nworkers ) {
				if( !gc_cm_has_work_locked() ) gc_cm_drained = 1;
				gc_cm_notify();
			}
			// While marking, the barrier's partial chunk is picked up without a signal for each value it queues.
			if( gc_cm_run ) gc_cm_worker_wait_briefly();
			else gc_cm_worker_wait();
			gc_cm_idle--;
		}
		gc_cm_drained = 0;
		gc_cm_unlock();
		for(int i=0;i<c->count;i++) gc_cm_local_push(&local,c->items[i]);
		gc_cm_lock();
		c->next = gc_cm_spare;
		gc_cm_spare = c;
		gc_cm_unlock();
		gc_cm_process(&local);
		// before it can go idle, which the remark waits for before it reads the count
		gc_cm_add_marked(local.marked);
		local.marked = 0;
		gc_cm_lock();
	}
}

/*
	With the world stopped: marks what is left, on the collector's thread, with the workers still taking what is shared.
	The remark has little left once the workers drained, so waking them for it and waiting for them would cost two thread
	wake-ups, which a loaded machine stretches far past the work. Waits only for a worker that still holds work.
*/
static void gc_cm_drain_stopped( gc_cm_local *l ) {
	while( true ) {
		gc_cm_process(l);
		gc_cm_lock();
		gc_cm_chunk *c = gc_cm_take_locked();
		if( !c ) {
			if( gc_cm_idle == gc_cm_nworkers ) {
				gc_cm_unlock();
				return;
			}
			gc_cm_wait();
			gc_cm_unlock();
			continue;
		}
		gc_cm_unlock();
		for(int i=0;i<c->count;i++) gc_cm_local_push(l,c->items[i]);
		gc_cm_lock();
		c->next = gc_cm_spare;
		gc_cm_spare = c;
		gc_cm_unlock();
	}
}

/*
	Stops the workers taking work and waits until each is idle, its stack given back. Called in a pause, it wakes none: a
	busy worker sees gc_cm_run as it scans, an idle one when it next wakes, and waking the idle ones would only let them
	take the pausing thread's core.
*/
static void gc_cm_pause_workers( void ) {
	gc_cm_lock();
	gc_cm_run = 0;
	while( gc_cm_idle != gc_cm_nworkers )
		gc_cm_wait();
	gc_cm_unlock();
}

static void gc_cm_discard_work( void ) {
	gc_cm_lock();
	while( gc_cm_work ) {
		gc_cm_chunk *c = gc_cm_work;
		gc_cm_work = c->next;
		c->next = gc_cm_spare;
		gc_cm_spare = c;
	}
	if( gc_cm_barrier_chunk ) {
		gc_cm_barrier_chunk->next = gc_cm_spare;
		gc_cm_spare = gc_cm_barrier_chunk;
		gc_cm_barrier_chunk = NULL;
	}
	gc_cm_unlock();
}

// Shades a value the program overwrote, or stored where only the C runtime's barrier saw it.
static HL_INLINE void gc_cm_shade( void *p ) {
	gc_pheader *page = gc_cm_get_page(p);
	if( !page || !INPAGE(p,page) || !page->cm_bmp ) return;
	int bid = gc_allocator_get_block_id(page,p);
	if( bid < 0 || !gc_cm_snapshot_block(page,bid) || !gc_cm_bit_set(page,bid) ) return;
	gc_cm_add_marked(gc_allocator_block_bytes(page,bid));
	if( !MEM_HAS_PTR(page->page_kind) ) return;
	gc_cm_lock();
	gc_cm_chunk *c = gc_cm_barrier_chunk;
	if( !c ) c = gc_cm_barrier_chunk = gc_cm_chunk_alloc_locked();
	c->items[c->count++] = p;
	gc_cm_barrier_shades++;
	if( c->count == GC_CM_CHUNK ) {
		c->next = gc_cm_work;
		gc_cm_work = c;
		gc_cm_barrier_chunk = NULL;
		if( gc_cm_idle ) gc_cm_wake_worker();
	}
	gc_cm_unlock();
}

// The compiled code's barrier: `old` is the value the store overwrote.
HL_API void hl_gc_satb_shade( void *old ) {
	if( old && gc_load_acquire(&gc_cm_marking) && !gc_cm_test_drop ) gc_cm_shade(old);
}

// Shades the pointers held in [address, address + bytes) before they are overwritten (gc_write.h).
HL_API void hl_gc_write_barrier_pre( void *address, size_t bytes ) {
	if( !gc_load_acquire(&gc_cm_marking) || !bytes || gc_cm_test_drop ) return;
	// Only a heap block's slots matter: the roots and stacks are marked again at the remark, and a block without
	// pointers holds none, whatever its bytes look like.
	gc_pheader *dp = gc_cm_get_page(address);
	if( !dp || !INPAGE(address,dp) || !MEM_HAS_PTR(dp->page_kind) ) return;
	uintptr_t from = ((uintptr_t)address) & ~(uintptr_t)(HL_WSIZE - 1);
	uintptr_t to = (uintptr_t)address + bytes;
	for(void **p=(void**)from;(uintptr_t)p + HL_WSIZE <= to;p++) {
#	if defined(__GNUC__)
		void *v = __atomic_load_n(p,__ATOMIC_RELAXED);
#	else
		void *v = *(void* volatile*)p;
#	endif
		if( v ) gc_cm_shade(v);
	}
}

// The words a C runtime store wrote, shaded after it (hl_gc_record_write).
static void gc_cm_record( void *address, size_t bytes ) {
	if( !gc_load_acquire(&gc_cm_marking) ) return;
	hl_gc_write_barrier_pre(address,bytes);
}

// ORs `bits` into a byte of cm_bmp, whose other bits the workers may be setting.
static HL_INLINE void gc_cm_or_byte( unsigned char *a, unsigned char bits ) {
#	if defined(__GNUC__)
	if( (__atomic_load_n(a,__ATOMIC_RELAXED) & bits) == bits ) return;
#	else
	if( (*(volatile unsigned char*)a & bits) == bits ) return;
#	endif
#	if defined(HL_VCC)
	InterlockedOr8((char*)a,(char)bits);
#	else
	__sync_fetch_and_or(a,bits);
#	endif
}

/*
	Marks a run handed out during a mark in cm_bmp: each block of a fixed-size run, the first unit of a variable-size block.
	The workers set bits of other blocks in the same bytes (gc_cm_bit_set), so a byte the run covers in part is ORed
	atomically; one it covers whole is stored, all ones, which drops no bit another thread sets.
*/
static void gc_cm_mark_taken( gc_pheader *ph, int bid, int count ) {
	unsigned char *bits = ph->cm_bmp;
	int to = bid + (gc_allocator_fixed_blocks(ph) ? count : 1);
	if( bid & 7 ) {
		int end = (bid | 7) + 1;
		if( end > to ) end = to;
		gc_cm_or_byte(bits + (bid >> 3),(unsigned char)(((1 << (end - bid)) - 1) << (bid & 7)));
		bid = end;
	}
	for(;to - bid >= 8;bid += 8) {
#		if defined(HL_VCC)
		*(volatile unsigned char*)(bits + (bid >> 3)) = 0xFF;
#		else
		__atomic_store_n(bits + (bid >> 3),(unsigned char)0xFF,__ATOMIC_RELEASE);
#		endif
	}
	if( bid < to ) gc_cm_or_byte(bits + (bid >> 3),(unsigned char)((1 << (to - bid)) - 1));
}

/*
	Allocation outside a mark marks each run in bmp as it is handed out, the "allocated" the workers check; during a mark
	in cm_bmp, as live for it, and counts its bytes. Called under the global lock.
*/
static void gc_cm_taken( gc_pheader *ph, int bid, int count ) {
	if( !gc_cm_marking ) {
		gc_allocator_mark_run(ph,ph->bmp,bid,count);
		return;
	}
	gc_cm_mark_taken(ph,bid,count);
	gc_cm_taken_count++;
	gc_cm_taken_bytes += gc_allocator_run_bytes(ph,count);
}

/*
	An abandoned mark: what was allocated during it counts as allocated for the next mark, in bmp, and cm_bmp is cleared.
	cm_bmp holds those blocks and others allocated at the snapshot, which bmp marks already: ORed in whole, it adds the
	former.
*/
static void gc_cm_fold_bits( void ) {
	GC_EACH_PAGE(ph) {
		if( !ph->cm_bmp ) continue;
		int bytes = (ph->block_count + 7) >> 3;
		if( ph->bmp )
			for(int i=0;i<bytes;i++) ph->bmp[i] |= ph->cm_bmp[i];
		MZERO(ph->cm_bmp,bytes);
	}
}

// The remark: unmarks the blocks the allocation buffers took and did not hand out, which are free, and uncounts them.
static void gc_cm_unmark_unused( void ) {
	for(int i=0;i<gc_cm_unused_count;i++) {
		gc_cm_run_taken *r = &gc_cm_unused_runs[i];
		int marked = 0;
		for(int bid=r->bid;bid<r->bid + r->count;bid++)
			if( r->page->cm_bmp[bid >> 3] & (1 << (bid & 7)) ) marked++;
		gc_cm_marked_bytes -= gc_allocator_run_bytes(r->page,marked);
		gc_bits_clear(r->page->cm_bmp,r->bid,r->count);
	}
}

static void gc_cm_note_unused_run( gc_pheader *ph, int bid, int count ) {
	if( !gc_allocator_fixed_blocks(ph) ) return;
	if( gc_cm_unused_count == gc_cm_unused_max ) {
		gc_cm_unused_max = gc_cm_unused_max ? gc_cm_unused_max * 2 : 256;
		gc_cm_unused_runs = (gc_cm_run_taken*)realloc(gc_cm_unused_runs,sizeof(gc_cm_run_taken) * gc_cm_unused_max);
		if( !gc_cm_unused_runs ) out_of_memory("concurrent mark log");
	}
	gc_cm_run_taken *r = &gc_cm_unused_runs[gc_cm_unused_count++];
	r->page = ph;
	r->bid = bid;
	r->count = count;
}

// With the world stopping for the remark: the blocks of `t`'s buffers that were taken during the mark and not handed out.
static void gc_cm_note_unused( hl_thread_info *t ) {
#	ifdef GC_TLAB
	if( gc_cm_finishing ) gc_tlab_each_unused(t,gc_cm_note_unused_run);
#	else
	(void)t;
#	endif
}

static void gc_cm_barrier( bool on ) {
	int v = on ? 1 : 0;
	gc_cm_store_release(&gc_cm_marking,v);
#if defined(__GNUC__)
	__atomic_store_n(&hl_gc_satb_active,v,__ATOMIC_RELEASE);
	__atomic_store_n(&hl_gc_write_barrier_active,v,__ATOMIC_RELEASE);
#else
	hl_gc_satb_active = v;
	hl_gc_write_barrier_active = v;
#endif
}

GC_COLD static void gc_cm_log_line( bool forced, double remark_ms, double concurrent_ms, int64 allocated ) {
	if( !gc_cm_log ) return;
	fprintf(gc_cm_log,"GC-CM,cycle=%d,initial_ms=%.3f,concurrent_ms=%.1f,remark_ms=%.3f,forced=%d,allocated_during=%lld,barrier_shades=%lld,heap=%lld\n",
		gc_cm_cycles,gc_cm_initial_ms,concurrent_ms,remark_ms,forced ? 1 : 0,(long long)allocated,(long long)gc_cm_barrier_shades,(long long)gc_stats.pages_total_memory);
	fflush(gc_cm_log);
}

static void gc_cm_record_pause( double ms ) {
	gc_stats.mark_duration_ms += ms;
	gc_stats.last_mark_ms = ms;
	if( ms > gc_stats.max_mark_ms ) gc_stats.max_mark_ms = ms;
}

// The initial mark. The caller holds the global lock.
static void gc_cm_start( void ) {
	gc_cm_wait_cleared();
	double started = hl_sys_time();
	gc_stats.last_mark = gc_stats.total_allocated;
	gc_stats.last_mark_allocs = gc_stats.allocation_count;
	gc_stop_world(true);
	// the empty-page sweep frees pages, which the workers may be reading: it waits for the next collection
	gc_empty_sweep_cancel();
	gc_cm_local l = {0};
	gc_cm_mark_roots(&l);
	gc_cm_marked_bytes = l.marked;
	gc_cm_taken_count = 0;
	gc_cm_taken_bytes = 0;
	gc_cm_unused_count = 0;
	gc_cm_barrier_shades = 0;
	gc_cm_barrier(true);
	gc_cm_lock();
	gc_cm_give_locked(&l);
	gc_cm_drained = 0;
	gc_cm_run = 1;
	gc_cm_unlock();
	free(l.items);
	gc_stop_world(false);
	gc_cm_started_at = hl_sys_time();
	gc_cm_initial_ms = (gc_cm_started_at - started) * 1000.0;
	gc_cm_drained_at = 0;
	gc_cm_record_pause(gc_cm_initial_ms);
	// Woken after the pause: a woken worker can take the collecting thread's core at once, which in the pause would hold
	// every other thread stopped. What it is woken for was set under the mark's lock, so one not waiting yet sees it anyway.
	gc_cm_wake_workers();
}

/*
	HL_GC_CONCURRENT_VERIFY=1, at each remark once the concurrent marks are complete: marks the heap from scratch with
	the world stopped, as a stop-the-world collection would, and reports every block that mark reaches and the
	concurrent one did not, by type, as
	    GC-CM-MISS,cycle=N,page_kind=K,type=NAME,size=BYTES
	A miss is a block the collection would free while the program can still reach it: a store whose barrier did not
	shade what it overwrote. Blocks that were free at the remark (on a free list, unmarked on a page not swept yet, left
	in an allocation buffer, or on a page released while empty) start out marked, so the scratch mark neither counts nor
	scans them: a stale word can reach one, and its leftover words reach blocks the program no longer can. =2 makes a
	miss fatal. The pages' allocation bits are the scratch mark's until the remark's swap replaces them.
*/
GC_COLD static void gc_cm_verify_marks( void ) {
	int pages = 0;
	GC_EACH_PAGE(ph) pages++;
	unsigned char **free_bits = (unsigned char**)calloc(pages ? pages : 1,sizeof(unsigned char*));
	unsigned char **snap_bits = (unsigned char**)calloc(pages ? pages : 1,sizeof(unsigned char*));
	if( !free_bits || !snap_bits ) out_of_memory("concurrent mark verify");
	int i = 0;
	GC_EACH_PAGE_INDEXED(ph,i) {
		int nbytes = (ph->block_count + 7) >> 3;
		free_bits[i] = (unsigned char*)calloc(nbytes,1);
		snap_bits[i] = (unsigned char*)calloc(nbytes,1);
		if( !free_bits[i] || !snap_bits[i] ) out_of_memory("concurrent mark verify");
		memcpy(snap_bits[i],ph->bmp,nbytes);
		// a page that went back to the OS while empty is free throughout
		if( ph->released ) memset(free_bits[i],0xFF,nbytes);
		else gc_allocator_free_bits(ph,free_bits[i]);
	}
	for(int k=0;k<gc_cm_unused_count;k++) {
		gc_cm_run_taken *r = &gc_cm_unused_runs[k];
		int j = 0;
		GC_EACH_PAGE_INDEXED(ph,j) if( ph == r->page ) { gc_bits_set(free_bits[j],r->bid,r->count); break; }
	}
	// Free blocks start out marked, so the scratch mark never scans one: a stale word on a stack can point at a free block,
	// whose leftover words point at blocks nothing reaches any more.
	i = 0;
	GC_EACH_PAGE_INDEXED(ph,i) memcpy(ph->bmp,free_bits[i],(ph->block_count + 7) >> 3);
	gc_mark_from_roots();
	gc_mark_drain();
	int64 misses = 0, floating = 0, marked_bytes = 0;
	i = 0;
	GC_EACH_PAGE_INDEXED(ph,i) {
		unsigned char *fb = free_bits[i];
		unsigned char *sb = snap_bits[i];
		for(int bid=gc_allocator_first_block(ph);bid<ph->block_count;bid++) {
			int byte = bid >> 3, bit = 1 << (bid & 7);
			bool reached = (ph->bmp[byte] & bit) != 0, marked = (ph->cm_bmp[byte] & bit) != 0;
			if( marked ) marked_bytes += gc_allocator_block_bytes(ph,bid);
			if( marked && !reached ) floating++;
			if( !reached || marked || (fb[byte] & bit) ) continue;
			misses++;
			if( misses <= 64 ) {
				char name[128] = "-";
				if( ph->page_kind == MEM_KIND_DYNAMIC ) gc_cards_type_name(*(hl_type**)gc_allocator_block(ph,bid),name,sizeof(name));
				fprintf(stderr,"GC-CM-MISS,cycle=%d,page_kind=%d,type=%s,size=%d,snapshot=%d,released=%d\n",gc_cm_cycles + 1,ph->page_kind,name,gc_allocator_block_bytes(ph,bid),(sb[byte] & bit) ? 1 : 0,ph->released ? 1 : 0);
			}
		}
	}
	for(int k=0;k<pages;k++) { free(free_bits[k]); free(snap_bits[k]); }
	free(free_bits);
	free(snap_bits);
	gc_cm_verify_misses += misses;
	if( gc_cm_log ) {
		fprintf(gc_cm_log,"GC-CM-VERIFY,cycle=%d,misses=%lld,floating=%lld,marked_bytes=%lld,counted_bytes=%lld\n",gc_cm_cycles + 1,
			(long long)misses,(long long)floating,(long long)marked_bytes,(long long)gc_cm_marked_bytes);
		fflush(gc_cm_log);
	}
	if( misses ) fflush(stderr);
	if( misses && gc_cm_verify >= 2 ) hl_fatal("A concurrent mark missed a reachable block (GC-CM-MISS)");
	// the live bytes the trigger reads come from the count
	if( marked_bytes != gc_cm_marked_bytes ) {
		fprintf(stderr,"GC-CM-COUNT,cycle=%d,marked_bytes=%lld,counted_bytes=%lld\n",gc_cm_cycles + 1,(long long)marked_bytes,
			(long long)gc_cm_marked_bytes);
		fflush(stderr);
		if( gc_cm_verify >= 2 ) hl_fatal("A concurrent mark counted other bytes than it marked (GC-CM-COUNT)");
	}
}

// The remark and the end of the collection. The caller holds the global lock.
static void gc_cm_finish( bool forced ) {
	double started = hl_sys_time();
	int64 allocated = gc_stats.total_allocated - gc_stats.last_mark;
	gc_cm_finishing = true;
	gc_stop_world(true);
	gc_cm_finishing = false;
	double stopped = hl_sys_time();
	gc_cm_local l = {0};
	gc_cm_mark_roots(&l);
	gc_cm_drain_stopped(&l);
	gc_cm_pause_workers();
	free(l.items);
	gc_cm_marked_bytes += l.marked;
	gc_cm_barrier(false);
	gc_cm_discard_work();
	double drained = hl_sys_time();
	int taken_runs = gc_cm_taken_count;
	gc_cm_marked_bytes += gc_cm_taken_bytes;
	gc_cm_unmark_unused();
	if( gc_cm_verify ) gc_cm_verify_marks();
	gc_cm_unused_count = 0;
	gc_allocator_cm_swap_marks();
	gc_cm_free_deferred();
	bool wake = gc_cm_clear_later();
	double swapped = hl_sys_time();
	gc_allocator_after_mark();
	gc_move_after_full_mark();
	gc_cm_cycles++;
	// a caller of hl_gc_major waiting for this mark (gc_cm_major)
	gc_cm_lock();
	gc_cm_notify();
	gc_cm_unlock();
	gc_census_after_mark(gc_stats.mark_count + 1);
	gc_stats.mark_count++;
	gc_stats.last_mark = gc_stats.total_allocated;
	gc_stats.last_mark_allocs = gc_stats.allocation_count;
	// What a sweep would leave allocated: the marked blocks and the pages' own space. Counted from the pages' free bytes, it
	// would sweep every page in the pause, which the allocator otherwise does lazily, a page at a time, after it.
	gc_live_bytes = gc_stats.pages_total_memory - gc_allocator_block_space + gc_cm_marked_bytes;
	gc_stop_world(false);
	double ended = hl_sys_time();
	if( wake ) gc_cm_wake_workers();
	double remark_ms = (ended - started) * 1000.0;
	gc_cm_record_pause(remark_ms);
	if( gc_cm_log ) {
		gc_cm_log_line(forced,remark_ms,(started - gc_cm_started_at) * 1000.0,allocated);
		fprintf(gc_cm_log,"GC-CM-REMARK,cycle=%d,stop_ms=%.3f,drain_ms=%.3f,marks_ms=%.3f,after_ms=%.3f,taken_runs=%d,live=%lld\n",
			gc_cm_cycles,(stopped - started) * 1000.0,(drained - stopped) * 1000.0,(swapped - drained) * 1000.0,(ended - swapped) * 1000.0,
			taken_runs,(long long)gc_live_bytes);
		fflush(gc_cm_log);
	}
}

// Drops a mark under way, with the world stopped: what it marked is forgotten, what was allocated during it counts as
// allocated for the next mark.
static void gc_cm_abort( void ) {
	if( !gc_cm_marking ) return;
	gc_cm_wait_cleared();
	gc_cm_pause_workers();
	gc_cm_barrier(false);
	gc_cm_discard_work();
	gc_cm_unused_count = 0;
	gc_cm_fold_bits();
	gc_cm_free_deferred();
	gc_cm_lock();
	gc_cm_notify();
	gc_cm_unlock();
	if( gc_cm_log ) {
		fprintf(gc_cm_log,"GC-CM-ABANDONED,cycle=%d\n",gc_cm_cycles);
		fflush(gc_cm_log);
	}
}

// hl_gc_trim and other callers that free pages outside a collection: drops a mark under way first.
static void gc_cm_abort_now( void ) {
	if( !gc_cm_marking ) return;
	gc_stop_world(true);
	gc_cm_abort();
	gc_stop_world(false);
}

/* The allocation slow path's collection check, with concurrent marking: starts a mark at the point a collection would
 * run, finishes it once the workers are done, or at once when the program has allocated a collection's worth during it. */
static void gc_cm_check( bool due, int64 since_start, int64 bytes_limit ) {
	if( gc_cm_marking ) {
		if( gc_cm_drained || since_start > bytes_limit || (gc_flags & GC_FORCE_MAJOR) )
			gc_cm_finish(!gc_cm_drained);
		return;
	}
	if( due ) gc_cm_start();
}

/*
	With a mark under way: waits for the workers to drain it, blocked, then finishes it. The caller holds the global lock,
	which it gives up meanwhile, so the other threads run on and can collect.
*/
static void gc_cm_complete( void ) {
	if( !gc_cm_marking ) return;
	int cycle = gc_cm_cycles;
	gc_global_lock(false);
	hl_blocking(true);
	gc_cm_lock();
	while( gc_cm_marking && gc_cm_cycles == cycle && !gc_cm_drained )
		gc_cm_wait();
	gc_cm_unlock();
	hl_blocking(false);
	gc_global_lock(true);
	if( gc_cm_marking && gc_cm_cycles == cycle ) gc_cm_finish(false);
}

/*
	hl_gc_major with concurrent marking: a full collection, a mark from a snapshot taken now, whose two pauses are short
	while the caller waits for the workers. HL_GC_CONCURRENT_EXPLICIT=0 collects with the world stopped instead. The caller
	holds the global lock.
*/
static bool gc_cm_explicit = true;
static bool gc_cm_major( void ) {
	if( !gc_cm_enabled || !gc_cm_explicit || !gc_is_active_now() ) return false;
	gc_cm_abort_now();
	double started = hl_sys_time();
	gc_cm_start();
	gc_cm_complete();
	if( gc_cm_log ) {
		fprintf(gc_cm_log,"GC-CM-EXPLICIT,cycle=%d,waited_ms=%.1f\n",gc_cm_cycles,(hl_sys_time() - started) * 1000.0);
		fflush(gc_cm_log);
	}
	return true;
}

// Fixed process settings determine the barrier used by all JIT code.
static const char *gc_cm_incompatible( void ) {
#	ifdef HL_GC_LIFETIME
	return "lifetime profiling";
#	endif
#	ifndef HL_THREADS
	return "a build without threads";
#	endif
#	ifdef HL_GC_LINES
	return "line pages";
#	endif
	// their code has no snapshot barrier, even while a policy has them off
	if( gc_young_static ) return "HL_GC_YOUNG";
	if( gc_cards_enabled ) return "HL_GC_CARDS";
	if( gc_measure_level ) return "HL_GC_MEASURE";
	if( gc_flags & GC_STRESS ) return "HL_GC_STRESS";
	if( gc_free_verify ) return "HL_GC_FREE_VERIFY";
	if( gc_move_stress ) return "evacuation";
	return NULL;
}

// Evacuation can be disabled at run time, after JIT code has been emitted.
static const char *gc_cm_unavailable( void ) {
	if( gc_evac_mode ) return "evacuation";
	return gc_cm_incompatible();
}

// Gives every page its second mark bits and turns concurrent marking on: before the first allocation, or once a collection
// with the world stopped has marked everything allocated before (gc_cm_set_enabled).
GC_COLD static void gc_cm_turn_on( void ) {
	const char *log = getenv("HL_GC_CONCURRENT_LOG");
	if( !gc_cm_log && log ) {
		if( strcmp(log,"1") == 0 ) gc_cm_log = stderr;
		else if( *log ) gc_cm_log = gc_cards_open(log);
		if( gc_cm_log ) gc_cards_print_process(gc_cm_log,"GC-CM-PROCESS");
	}
	// pages made before now get their second bits here; later ones in gc_page_attach
	GC_EACH_PAGE(ph) {
		if( ph->cm_bmp ) continue;
		ph->cm_bmp = (unsigned char*)calloc((ph->block_count + 7) >> 3,1);
		if( !ph->cm_bmp ) out_of_memory("mark bits");
	}
	gc_cm_enabled = true;
}

GC_COLD static void gc_cm_init( void ) {
	gc_cm_satb_code = gc_cm_incompatible() == NULL;
	const char *threads = getenv("HL_GC_CONCURRENT_THREADS");
	if( threads ) {
		gc_cm_nworkers = atoi(threads);
		if( gc_cm_nworkers < 1 ) gc_cm_nworkers = 1;
		if( gc_cm_nworkers > GC_CM_MAX_WORKERS ) gc_cm_nworkers = GC_CM_MAX_WORKERS;
	}
	const char *verify = getenv("HL_GC_CONCURRENT_VERIFY");
	gc_cm_verify = verify ? atoi(verify) : 0;
	const char *drop = getenv("HL_GC_CONCURRENT_TEST_DROP");
	gc_cm_test_drop = drop && strcmp(drop,"1") == 0;
	const char *explicit_mark = getenv("HL_GC_CONCURRENT_EXPLICIT");
	if( explicit_mark && strcmp(explicit_mark,"0") == 0 ) gc_cm_explicit = false;
	const char *on = getenv("HL_GC_CONCURRENT_MARK");
	bool enable = (on != NULL && *on != '\0') ? strcmp(on,"1") == 0 : hl_setup.gc_concurrent_mark;
	if( !enable ) return;
	const char *off = gc_cm_unavailable();
	if( off ) {
		fprintf(stderr,"HL_GC_CONCURRENT_MARK is off with %s\n",off);
		return;
	}
	gc_cm_turn_on();
}

// The workers, which wait for the first mark: once the collector's locks exist, or when it is turned on later.
static bool gc_cm_workers_started = false;
static void gc_cm_start_workers( void ) {
	if( !gc_cm_enabled || gc_cm_workers_started ) return;
	gc_cm_workers_started = true;
	gc_cm_sync_init();
	for(int i=0;i<gc_cm_nworkers;i++)
		hl_thread_start(gc_cm_worker_main,(void*)(int_val)i,false);
}

/*
	Turns concurrent marking on or off at run time, under the global lock. On: a collection with the world stopped first
	(see the top of the file). Off: a mark under way is dropped, the second mark bits go; the idle workers stay. Returns
	whether it is on, which this process's build or collector settings can keep off (gc_cm_unavailable).
*/
GC_COLD static bool gc_cm_set_locked( bool on ) {
	if( on == gc_cm_enabled ) return gc_cm_enabled;
	if( on ) {
		if( gc_cm_unavailable() ) return false;
		gc_young_policy_reset(false);
		gc_young_auto_want_off = true; // this collection turns them off, if they are on
		gc_major();
		gc_cm_turn_on();
		gc_cm_start_workers();
	} else {
		gc_cm_abort_now();
		gc_cm_wait_cleared();
		GC_EACH_PAGE(ph) {
			free(ph->cm_bmp);
			ph->cm_bmp = NULL;
		}
		gc_cm_enabled = false;
	}
	return gc_cm_enabled;
}

// Whether concurrent marking is on (HL_GC_CONCURRENT_MARK=1, hl_gc_set_concurrent_mark).
HL_PRIM bool hl_gc_get_concurrent_mark() {
	return gc_cm_enabled;
}

HL_PRIM bool hl_gc_set_concurrent_mark( bool enabled ) {
	gc_global_lock(true);
	bool on = gc_cm_set_locked(enabled);
	gc_global_lock(false);
	return on;
}

/* Arranges full and young collections and marking as `policy` (HL_GC_POLICY_*) says, and returns whether the collector
 * now follows it. All of it happens under the global lock: no collection sees half a policy. */
HL_PRIM bool hl_gc_set_policy( int policy ) {
	if( policy < HL_GC_POLICY_FULL_ONLY || policy > HL_GC_POLICY_CONCURRENT_MARK ) return false;
	bool done;
	gc_global_lock(true);
	if( policy == HL_GC_POLICY_CONCURRENT_MARK )
		done = gc_cm_set_locked(true);
	else {
		gc_cm_set_locked(false);
		if( policy == HL_GC_POLICY_FULL_ONLY ) {
			gc_young_turn_off();
			done = !gc_young_enabled;
		} else if( policy == HL_GC_POLICY_AUTO_YOUNG )
			done = gc_young_automatic();
		else
			done = gc_young_keep();
	}
	gc_global_lock(false);
	return done;
}
