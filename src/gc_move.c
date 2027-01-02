/*
 * Phase 4 moving prerequisites:
 *   1. Stable address-independent identity hash (`hl_gc_identity_hash`) using a
 *      lazily-allocated 2-bit per-block side state (`UNHASHED`, `HASHED`,
 *      `HASHED_MOVED`) plus a compact side table for relocated hashed blocks.
 *   2. Thread-safe, refcounted native pinning contract (`hl_gc_pin`,
 *      `hl_gc_unpin`, `hl_gc_is_pinned`) integrated with GC root marking so
 *      pinned blocks stay both alive and unmoved across collections.
 *   3. Non-movability and derived-interior-pointer classification
 *      (`hl_gc_can_move`, `hl_gc_move_record_relocation`) covering finalizer
 *      blocks, raw/unlayouted blocks, large blocks, explicit native pins, and
 *      interior-pointer-bearing structures (`HVIRTUAL`, `hlt_map`).
 */

#define GC_ID_UNHASHED     0
#define GC_ID_HASHED       1
#define GC_ID_HASHED_MOVED 2

#define GC_MOVE_TOMBSTONE ((void*)(uintptr_t)1)

static volatile int gc_move_spinlock = 0;

static HL_INLINE void gc_move_lock( void ) {
#ifdef HL_VCC
	while( _InterlockedExchange((long*)&gc_move_spinlock, 1) != 0 ) {}
#else
	while( __sync_lock_test_and_set(&gc_move_spinlock, 1) != 0 ) {}
#endif
}

static HL_INLINE void gc_move_unlock( void ) {
#ifdef HL_VCC
	_InterlockedExchange((long*)&gc_move_spinlock, 0);
#else
	__sync_lock_release(&gc_move_spinlock);
#endif
}

static HL_INLINE unsigned char *gc_move_load_state( gc_pheader *p ) {
#ifdef HL_VCC
	return (unsigned char*)InterlockedCompareExchangePointer((void* volatile*)&p->id_hash_state, NULL, NULL);
#else
	return __atomic_load_n(&p->id_hash_state, __ATOMIC_ACQUIRE);
#endif
}

static HL_INLINE void gc_move_store_state( gc_pheader *p, unsigned char *s ) {
#ifdef HL_VCC
	InterlockedExchangePointer((void* volatile*)&p->id_hash_state, s);
#else
	__atomic_store_n(&p->id_hash_state, s, __ATOMIC_RELEASE);
#endif
}

static HL_INLINE unsigned int gc_mix_address( const void *ptr ) {
	uintptr_t x = (uintptr_t)ptr;
	uint32_t h = (uint32_t)(x >> 3) ^ (uint32_t)(x >> 20);
	h ^= h >> 16;
	h *= 0x7feb352du;
	h ^= h >> 15;
	h *= 0x846ca68bu;
	h ^= h >> 16;
	return h ? h : 1u;
}

static HL_INLINE size_t gc_move_ptr_slot( const void *ptr, size_t mask ) {
	uintptr_t x = (uintptr_t)ptr;
	uint64_t h = (uint64_t)x * 0x9E3779B97F4A7C15ULL;
	return (size_t)((h >> 32) ^ h) & mask;
}

// Resolve any heap pointer (start or interior) to its page, block id, and block start.
static HL_INLINE bool gc_move_resolve_block( void *ptr, gc_pheader **out_page, int *out_bid, void **out_block ) {
	if( !ptr ) return false;
	gc_pheader *p = GC_GET_PAGE(ptr);
	if( !p || !INPAGE(ptr, p) ) return false;
	int bid = gc_allocator_block_holding(p, (size_t)((unsigned char*)ptr - p->base));
	if( bid < 0 ) return false;
	*out_page = p;
	*out_bid = bid;
	*out_block = gc_allocator_block(p, bid);
	return true;
}

// ------------------------- MOVED IDENTITY HASH TABLE ----------------------------------

typedef struct {
	void *block;
	unsigned int hash;
} gc_moved_hash_entry;

static struct {
	gc_moved_hash_entry *entries;
	size_t capacity;
	size_t count;
	size_t used; // count + tombstones
} gc_moved_hashes = { NULL, 0, 0, 0 };

static void gc_moved_hashes_rehash( size_t new_cap ) {
	gc_moved_hash_entry *old_entries = gc_moved_hashes.entries;
	size_t old_cap = gc_moved_hashes.capacity;
	gc_moved_hash_entry *next = (gc_moved_hash_entry*)calloc(new_cap, sizeof(gc_moved_hash_entry));
	if( !next ) out_of_memory("gc moved hashes");
	size_t mask = new_cap - 1;
	size_t count = 0;
	for(size_t i = 0; i < old_cap; i++) {
		void *b = old_entries[i].block;
		if( !b || b == GC_MOVE_TOMBSTONE ) continue;
		size_t slot = gc_move_ptr_slot(b, mask);
		while( next[slot].block ) slot = (slot + 1) & mask;
		next[slot] = old_entries[i];
		count++;
	}
	free(old_entries);
	gc_moved_hashes.entries = next;
	gc_moved_hashes.capacity = new_cap;
	gc_moved_hashes.count = count;
	gc_moved_hashes.used = count;
}

static void gc_moved_hashes_put_locked( void *block, unsigned int hash ) {
	if( gc_moved_hashes.capacity == 0 )
		gc_moved_hashes_rehash(64);
	else if( (gc_moved_hashes.used + 1) * 10 >= gc_moved_hashes.capacity * 7 ) {
		size_t next_cap = gc_moved_hashes.count * 2 >= gc_moved_hashes.capacity
			? gc_moved_hashes.capacity * 2
			: gc_moved_hashes.capacity;
		gc_moved_hashes_rehash(next_cap);
	}
	size_t mask = gc_moved_hashes.capacity - 1;
	size_t slot = gc_move_ptr_slot(block, mask);
	size_t first_tomb = (size_t)-1;
	while( true ) {
		void *cur = gc_moved_hashes.entries[slot].block;
		if( cur == block ) {
			gc_moved_hashes.entries[slot].hash = hash;
			return;
		}
		if( cur == NULL ) {
			size_t dst = first_tomb != (size_t)-1 ? first_tomb : slot;
			if( first_tomb == (size_t)-1 ) gc_moved_hashes.used++;
			gc_moved_hashes.entries[dst].block = block;
			gc_moved_hashes.entries[dst].hash = hash;
			gc_moved_hashes.count++;
			return;
		}
		if( cur == GC_MOVE_TOMBSTONE && first_tomb == (size_t)-1 )
			first_tomb = slot;
		slot = (slot + 1) & mask;
	}
}

static unsigned int gc_moved_hashes_get_locked( void *block ) {
	if( gc_moved_hashes.count == 0 ) return 0;
	size_t mask = gc_moved_hashes.capacity - 1;
	size_t slot = gc_move_ptr_slot(block, mask);
	while( true ) {
		void *cur = gc_moved_hashes.entries[slot].block;
		if( cur == NULL ) return 0;
		if( cur == block ) return gc_moved_hashes.entries[slot].hash;
		slot = (slot + 1) & mask;
	}
}

static unsigned int gc_moved_hashes_remove_locked( void *block ) {
	if( gc_moved_hashes.count == 0 ) return 0;
	size_t mask = gc_moved_hashes.capacity - 1;
	size_t slot = gc_move_ptr_slot(block, mask);
	while( true ) {
		void *cur = gc_moved_hashes.entries[slot].block;
		if( cur == NULL ) return 0;
		if( cur == block ) {
			unsigned int h = gc_moved_hashes.entries[slot].hash;
			gc_moved_hashes.entries[slot].block = GC_MOVE_TOMBSTONE;
			gc_moved_hashes.entries[slot].hash = 0;
			gc_moved_hashes.count--;
			return h;
		}
		slot = (slot + 1) & mask;
	}
}

static unsigned char *gc_move_ensure_state( gc_pheader *p ) {
	unsigned char *s = gc_move_load_state(p);
	if( s ) return s;
	size_t bytes = (size_t)((p->block_count + 3) >> 2);
	if( bytes == 0 ) bytes = 1;
	unsigned char *fresh = (unsigned char*)calloc(bytes, 1);
	if( !fresh ) out_of_memory("gc id hash state");
	gc_move_lock();
	s = p->id_hash_state;
	if( !s ) {
		gc_move_store_state(p, fresh);
		s = fresh;
		fresh = NULL;
	}
	gc_move_unlock();
	if( fresh ) free(fresh);
	return s;
}

HL_API unsigned int hl_gc_identity_hash( void *ptr ) {
	if( !ptr ) return 0;
	gc_pheader *p;
	int bid;
	void *block;
	if( !gc_move_resolve_block(ptr, &p, &bid, &block) )
		return gc_mix_address(ptr);
	unsigned char *state = gc_move_ensure_state(p);
	int byte_idx = bid >> 2;
	int shift = (bid & 3) * 2;
	unsigned char s = (state[byte_idx] >> shift) & 3;
	if( s == GC_ID_HASHED )
		return gc_mix_address(block);
	if( s == GC_ID_UNHASHED ) {
#ifdef HL_VCC
		_InterlockedOr8((char*)&state[byte_idx], (char)(GC_ID_HASHED << shift));
#else
		__atomic_fetch_or(&state[byte_idx], (unsigned char)(GC_ID_HASHED << shift), __ATOMIC_RELAXED);
#endif
		return gc_mix_address(block);
	}
	// GC_ID_HASHED_MOVED: hash is preserved in gc_moved_hashes.
	gc_move_lock();
	unsigned int h = gc_moved_hashes_get_locked(block);
	gc_move_unlock();
	return h ? h : gc_mix_address(block);
}

static int gc_move_stress;

// Whether hl_gc_compact may move blocks (hl_gc_allow_moving): an object's hash is then recorded, to stay its own when it moves.
static bool gc_moving_allowed = false;
// Set once an object's address was given as its hash, which a move would change.
static bool gc_hashed_by_address = false;

// Lets hl_gc_compact move blocks. False, and nothing may move, when an object was hashed by its address before.
HL_API bool hl_gc_allow_moving( void ) {
	if( gc_hashed_by_address ) return false;
	gc_moving_allowed = true;
	return true;
}

// Fast object identity hash for ObjectMap keys (always block starts): skips page/state lookup when blocks cannot move.
HL_API unsigned int hl_gc_obj_hash( void *ptr ) {
	if( !ptr ) return 0;
#ifndef HL_GC_LINES
	if( !gc_move_stress && !gc_moving_allowed ) {
		if( !gc_hashed_by_address ) gc_hashed_by_address = true;
		return gc_mix_address(ptr);
	}
#endif
	return hl_gc_identity_hash(ptr);
}

// Called by Phase 5a evacuation (and tests) when a block is copied from `old_ptr` to `new_ptr`.
HL_API void hl_gc_move_record_relocation( void *old_ptr, void *new_ptr ) {
	if( !old_ptr || !new_ptr || old_ptr == new_ptr ) return;
	gc_pheader *old_p, *new_p;
	int old_bid, new_bid;
	void *old_block, *new_block;
	if( !gc_move_resolve_block(old_ptr, &old_p, &old_bid, &old_block) ) return;
	if( !gc_move_resolve_block(new_ptr, &new_p, &new_bid, &new_block) ) return;
	if( old_block == new_block ) return;

	unsigned char *old_state = gc_move_load_state(old_p);
	if( !old_state ) return;
	int old_byte = old_bid >> 2;
	int old_shift = (old_bid & 3) * 2;
	unsigned char s = (old_state[old_byte] >> old_shift) & 3;
	if( s == GC_ID_UNHASHED ) return;

	unsigned char *new_state = gc_move_ensure_state(new_p);
	int new_byte = new_bid >> 2;
	int new_shift = (new_bid & 3) * 2;

	gc_move_lock();
	unsigned int h;
	if( s == GC_ID_HASHED )
		h = gc_mix_address(old_block);
	else {
		h = gc_moved_hashes_remove_locked(old_block);
		if( !h ) h = gc_mix_address(old_block);
	}
	old_state[old_byte] = (unsigned char)(old_state[old_byte] & ~(3u << old_shift));
	new_state[new_byte] = (unsigned char)((new_state[new_byte] & ~(3u << new_shift)) | (GC_ID_HASHED_MOVED << new_shift));
	gc_moved_hashes_put_locked(new_block, h);
	gc_move_unlock();
}

// ------------------------- NATIVE PIN TABLE -------------------------------------------

typedef struct {
	void *block;
	uint32_t refcount;
} gc_pin_entry;

static struct {
	gc_pin_entry *entries;
	size_t capacity;
	size_t count;
	size_t used; // count + tombstones
} gc_pin_table = { NULL, 0, 0, 0 };

static void gc_pin_table_rehash( size_t new_cap ) {
	gc_pin_entry *old_entries = gc_pin_table.entries;
	size_t old_cap = gc_pin_table.capacity;
	gc_pin_entry *next = (gc_pin_entry*)calloc(new_cap, sizeof(gc_pin_entry));
	if( !next ) out_of_memory("gc pin table");
	size_t mask = new_cap - 1;
	size_t count = 0;
	for(size_t i = 0; i < old_cap; i++) {
		void *b = old_entries[i].block;
		if( !b || b == GC_MOVE_TOMBSTONE ) continue;
		size_t slot = gc_move_ptr_slot(b, mask);
		while( next[slot].block ) slot = (slot + 1) & mask;
		next[slot] = old_entries[i];
		count++;
	}
	free(old_entries);
	gc_pin_table.entries = next;
	gc_pin_table.capacity = new_cap;
	gc_pin_table.count = count;
	gc_pin_table.used = count;
}

HL_API void hl_gc_pin( void *ptr ) {
	gc_pheader *p;
	int bid;
	void *block;
	if( !gc_move_resolve_block(ptr, &p, &bid, &block) ) return;

	gc_move_lock();
	if( gc_pin_table.capacity == 0 )
		gc_pin_table_rehash(64);
	else if( (gc_pin_table.used + 1) * 10 >= gc_pin_table.capacity * 7 ) {
		size_t next_cap = gc_pin_table.count * 2 >= gc_pin_table.capacity
			? gc_pin_table.capacity * 2
			: gc_pin_table.capacity;
		gc_pin_table_rehash(next_cap);
	}
	size_t mask = gc_pin_table.capacity - 1;
	size_t slot = gc_move_ptr_slot(block, mask);
	size_t first_tomb = (size_t)-1;
	while( true ) {
		void *cur = gc_pin_table.entries[slot].block;
		if( cur == block ) {
			gc_pin_table.entries[slot].refcount++;
			gc_move_unlock();
			return;
		}
		if( cur == NULL ) {
			size_t dst = first_tomb != (size_t)-1 ? first_tomb : slot;
			if( first_tomb == (size_t)-1 ) gc_pin_table.used++;
			gc_pin_table.entries[dst].block = block;
			gc_pin_table.entries[dst].refcount = 1;
			gc_pin_table.count++;
			gc_move_unlock();
			return;
		}
		if( cur == GC_MOVE_TOMBSTONE && first_tomb == (size_t)-1 )
			first_tomb = slot;
		slot = (slot + 1) & mask;
	}
}

HL_API void hl_gc_unpin( void *ptr ) {
	gc_pheader *p;
	int bid;
	void *block;
	if( !gc_move_resolve_block(ptr, &p, &bid, &block) ) return;

	gc_move_lock();
	if( gc_pin_table.count > 0 ) {
		size_t mask = gc_pin_table.capacity - 1;
		size_t slot = gc_move_ptr_slot(block, mask);
		while( true ) {
			void *cur = gc_pin_table.entries[slot].block;
			if( cur == NULL ) break;
			if( cur == block ) {
				if( --gc_pin_table.entries[slot].refcount == 0 ) {
					gc_pin_table.entries[slot].block = GC_MOVE_TOMBSTONE;
					gc_pin_table.count--;
				}
				break;
			}
			slot = (slot + 1) & mask;
		}
	}
	gc_move_unlock();
}

static bool gc_pin_table_contains_locked( void *block ) {
	if( gc_pin_table.count == 0 ) return false;
	size_t mask = gc_pin_table.capacity - 1;
	size_t slot = gc_move_ptr_slot(block, mask);
	while( true ) {
		void *cur = gc_pin_table.entries[slot].block;
		if( cur == NULL ) return false;
		if( cur == block ) return true;
		slot = (slot + 1) & mask;
	}
}

HL_API bool hl_gc_is_pinned( void *ptr ) {
	if( !ptr ) return false;
	if( gc_pin_table.count == 0 ) return false;
	gc_pheader *p;
	int bid;
	void *block;
	if( !gc_move_resolve_block(ptr, &p, &bid, &block) ) return false;
	gc_move_lock();
	bool pinned = gc_pin_table_contains_locked(block);
	gc_move_unlock();
	return pinned;
}

// ------------------------- MOVABILITY CLASSIFICATION ----------------------------------

/*
 * Reports whether a GC heap block is eligible to move during evacuation (Phase 5a).
 * Non-movable blocks:
 *   - non-heap / NULL pointers
 *   - MEM_KIND_FINALIZER (may embed native resources or registered root slots)
 *   - MEM_KIND_RAW (unlayouted conservative blocks)
 *   - Large blocks (dedicated pages; moving brings no fragmentation benefit)
 *   - Explicitly pinned blocks (`hl_gc_pin`)
 *   - `HVIRTUAL` blocks (carry self-interior or derived field pointers in `hl_vfields`)
 */
HL_API bool hl_gc_can_move( void *ptr ) {
	gc_pheader *p;
	int bid;
	void *block;
	if( !gc_move_resolve_block(ptr, &p, &bid, &block) ) return false;
	if( p->page_kind == MEM_KIND_FINALIZER || p->page_kind == MEM_KIND_RAW ) return false;
	if( gc_allocator_page_part(p) == GC_LARGE_PART ) return false;
	if( gc_pin_table.count > 0 ) {
		gc_move_lock();
		bool pinned = gc_pin_table_contains_locked(block);
		gc_move_unlock();
		if( pinned ) return false;
	}
	if( p->page_kind == MEM_KIND_DYNAMIC ) {
		hl_type *t = *(hl_type**)block;
		if( t && t->kind == HVIRTUAL ) return false;
	}
	return true;
}

// ------------------------- GC LIFECYCLE HOOKS -----------------------------------------

// Marks every explicitly pinned block as a root during both full and young collections.
static void gc_move_mark_pinned( void ) {
	if( gc_pin_table.count == 0 ) return;
	gc_move_lock();
	GC_STACK_BEGIN(&global_mark_stack);
	for(size_t i = 0; i < gc_pin_table.capacity; i++) {
		void *block = gc_pin_table.entries[i].block;
		if( !block || block == GC_MOVE_TOMBSTONE ) continue;
		gc_pheader *page = GC_GET_PAGE(block);
		if( !page || !INPAGE(block, page) ) continue;
		int bid = gc_allocator_get_block_id(page, block);
		if( bid >= 0 && (page->bmp[bid >> 3] & (1 << (bid & 7))) == 0 ) {
			page->bmp[bid >> 3] |= 1 << (bid & 7);
			GC_PUSH_GEN(block, page);
		}
	}
	GC_STACK_END();
	gc_move_unlock();
}

// Sweeps dead relocated-hash entries after a full mark so reused slots never inherit stale HASHED_MOVED bits.
static void gc_move_after_full_mark( void ) {
	if( gc_moved_hashes.count == 0 ) return;
	gc_move_lock();
	for(size_t i = 0; i < gc_moved_hashes.capacity; i++) {
		void *block = gc_moved_hashes.entries[i].block;
		if( !block || block == GC_MOVE_TOMBSTONE ) continue;
		gc_pheader *page = GC_GET_PAGE(block);
		bool alive = false;
		int bid = -1;
		if( page && INPAGE(block, page) ) {
			bid = gc_allocator_get_block_id(page, block);
			if( bid >= 0 && (page->bmp[bid >> 3] & (1 << (bid & 7))) )
				alive = true;
		}
		if( !alive ) {
			if( page && bid >= 0 && page->id_hash_state ) {
				int shift = (bid & 3) * 2;
				page->id_hash_state[bid >> 2] = (unsigned char)(page->id_hash_state[bid >> 2] & ~(3u << shift));
			}
			gc_moved_hashes.entries[i].block = GC_MOVE_TOMBSTONE;
			gc_moved_hashes.entries[i].hash = 0;
			gc_moved_hashes.count--;
		}
	}
	gc_move_unlock();
}

static void gc_move_free_page( gc_pheader *ph ) {
	if( ph->id_hash_state ) {
		free(ph->id_hash_state);
		ph->id_hash_state = NULL;
	}
	ph->evac_state = NULL;
}

// ------------------------- SINGLE-PASS EVACUATING MARK ENGINE -------------------------

extern hl_type hlt_map;

static int gc_move_stress = 0;
static int gc_evac_mode = 0;
static int gc_evac_heap_pct = 78;     // trigger evacuation when line-heap live % < this
static int gc_evac_page_max_pct = 20; // candidate line pages with live % <= this (5:1 ROI; line recycling handles 20-45%)
static int gc_evac_sparsity_pct = 25; // require reclaimable sparse-page bytes >= this % of mapped line heap
static int gc_evac_budget_pct = 20;   // max % of total live lines to evacuate per full GC
static int64 gc_move_stress_total_moved = 0;
static int gc_move_stress_collections = 0;
static int gc_evac_collections = 0;

static bool gc_evac_active = false;

GC_COLD static void gc_move_init( void ) {
	const char *env = gc_getenv("HL_GC_MOVE_STRESS");
	gc_move_stress = env ? atoi(env) : 0;
	if( gc_move_stress < 0 ) gc_move_stress = 0;

	const char *evac = gc_getenv("HL_GC_EVAC");
#ifdef HL_GC_LINES
	gc_evac_mode = evac ? atoi(evac) : 1;
#else
	gc_evac_mode = evac ? atoi(evac) : 0;
#endif
	if( gc_evac_mode < 0 ) gc_evac_mode = 0;

	const char *hp = gc_getenv("HL_GC_EVAC_HEAP_PCT");
	if( hp && atoi(hp) > 0 && atoi(hp) <= 100 ) gc_evac_heap_pct = atoi(hp);
	const char *pp = gc_getenv("HL_GC_EVAC_MAX_PCT");
	if( pp && atoi(pp) > 0 && atoi(pp) <= 100 ) gc_evac_page_max_pct = atoi(pp);
	const char *sp = gc_getenv("HL_GC_EVAC_SPARSITY_PCT");
	if( sp && atoi(sp) >= 0 && atoi(sp) <= 100 ) gc_evac_sparsity_pct = atoi(sp);
	const char *bp = gc_getenv("HL_GC_EVAC_BUDGET_PCT");
	if( bp && atoi(bp) > 0 && atoi(bp) <= 100 ) gc_evac_budget_pct = atoi(bp);
}

HL_API int64 hl_gc_move_stress_moved_count( void ) {
	return gc_move_stress_total_moved;
}

// 2-bit per-block atomic evacuation state on candidate pages (`ph->evac_state`):
//   00 = unvisited, 01 = claiming/copying, 10 = moved (*(void**)old_ptr == new_ptr), 11 = pinned in place.
#define EVAC_UNVISITED 0u
#define EVAC_CLAIMING  1u
#define EVAC_MOVED     2u
#define EVAC_PINNED    3u

static HL_INLINE void gc_evac_cpu_pause( void ) {
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
	_mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__)
	__asm__ __volatile__("yield");
#endif
}

static HL_INLINE unsigned char gc_evac_state_load( gc_pheader *tp, int bid ) {
	unsigned char *byte = &tp->evac_state[bid >> 2];
	int shift = (bid & 3) * 2;
#ifdef HL_VCC
	unsigned char v = *(volatile unsigned char*)byte;
	_ReadBarrier();
	return (unsigned char)((v >> shift) & 3u);
#else
	return (unsigned char)((__atomic_load_n(byte, __ATOMIC_ACQUIRE) >> shift) & 3u);
#endif
}

// With the statistics on (gc_evac_mode 2), the blocks pinned before the mark and their bytes, by the partition and kind of
// their page: what a conservative reference keeps where it lies, and so the candidate pages a compaction cannot empty.
static volatile int gc_evac_pin_blocks[GC_PARTITIONS][4];
static volatile int64 gc_evac_pin_bytes[GC_PARTITIONS][4];

static HL_INLINE void gc_evac_state_set_pinned( gc_pheader *tp, int bid ) {
	unsigned char *byte = &tp->evac_state[bid >> 2];
	int shift = (bid & 3) * 2;
	unsigned char bits = (unsigned char)(EVAC_PINNED << shift);
#ifdef HL_VCC
	unsigned char before = (unsigned char)_InterlockedOr8((char*)byte, (char)bits);
#else
	unsigned char before = __atomic_fetch_or(byte, bits, __ATOMIC_RELAXED);
#endif
	if( gc_evac_mode >= 2 && ((before >> shift) & 3u) == 0 ) {
		int part = gc_allocator_page_part(tp), kind = tp->page_kind & 3;
#ifdef HL_VCC
		_InterlockedExchangeAdd((volatile long*)&gc_evac_pin_blocks[part][kind], 1);
		_InterlockedExchangeAdd64((volatile __int64*)&gc_evac_pin_bytes[part][kind], gc_allocator_block_bytes(tp, bid));
#else
		__atomic_fetch_add(&gc_evac_pin_blocks[part][kind], 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gc_evac_pin_bytes[part][kind], (int64)gc_allocator_block_bytes(tp, bid), __ATOMIC_RELAXED);
#endif
	}
}

static HL_INLINE unsigned char gc_evac_state_try_claim( gc_pheader *tp, int bid ) {
	unsigned char *byte = &tp->evac_state[bid >> 2];
	int shift = (bid & 3) * 2;
	unsigned char mask = (unsigned char)(3u << shift);
#ifdef HL_VCC
	while( true ) {
		char cur = *(volatile char*)byte;
		unsigned char st = ((unsigned char)cur >> shift) & 3u;
		if( st != EVAC_UNVISITED ) return st;
		char next = (char)(((unsigned char)cur & ~mask) | (EVAC_CLAIMING << shift));
		if( _InterlockedCompareExchange8(byte, next, cur) == cur )
			return EVAC_UNVISITED;
	}
#else
	unsigned char cur = __atomic_load_n(byte, __ATOMIC_ACQUIRE);
	while( true ) {
		unsigned char st = (cur >> shift) & 3u;
		if( st != EVAC_UNVISITED ) return st;
		unsigned char next = (unsigned char)((cur & ~mask) | (EVAC_CLAIMING << shift));
		if( __atomic_compare_exchange_n(byte, &cur, next, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) )
			return EVAC_UNVISITED;
	}
#endif
}

static HL_INLINE void gc_evac_state_publish( gc_pheader *tp, int bid, unsigned char new_state ) {
	unsigned char *byte = &tp->evac_state[bid >> 2];
	int shift = (bid & 3) * 2;
	unsigned char mask = (unsigned char)(3u << shift);
#ifdef HL_VCC
	_WriteBarrier();
	while( true ) {
		char cur = *(volatile char*)byte;
		char next = (char)(((unsigned char)cur & ~mask) | (new_state << shift));
		if( _InterlockedCompareExchange8(byte, next, cur) == cur )
			return;
	}
#else
	unsigned char cur = __atomic_load_n(byte, __ATOMIC_RELAXED);
	while( true ) {
		unsigned char next = (unsigned char)((cur & ~mask) | (new_state << shift));
		if( __atomic_compare_exchange_n(byte, &cur, next, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED) )
			return;
	}
#endif
}

static HL_INLINE unsigned char gc_evac_state_wait( gc_pheader *tp, int bid ) {
	unsigned char st;
	do {
		gc_evac_cpu_pause();
		st = gc_evac_state_load(tp, bid);
	} while( st == EVAC_CLAIMING );
	return st;
}

typedef struct {
	void *old_ptr;
	int size;
	unsigned char is_dyn;
} gc_evac_cleanup_item;

typedef struct {
	gc_evac_cleanup_item *items;
	size_t count;
	size_t cap;
} gc_evac_cleanup_buf;

static HL_INLINE void gc_evac_cleanup_push( gc_evac_cleanup_buf *b, void *old_ptr, int size, bool is_dyn ) {
	if( b->count == b->cap ) {
		b->cap = b->cap ? b->cap * 2 : 1024;
		b->items = (gc_evac_cleanup_item*)realloc(b->items, sizeof(gc_evac_cleanup_item) * b->cap);
		if( !b->items ) out_of_memory("gc evac cleanup");
	}
	b->items[b->count].old_ptr = old_ptr;
	b->items[b->count].size = size;
	b->items[b->count].is_dyn = (unsigned char)is_dyn;
	b->count++;
}

// What one mark thread counts and keeps for the cleanup, on cache lines of its own: it writes here for every reference it
// rewrites, and threads that shared a line would wait for each other each time.
typedef struct {
	gc_evac_cleanup_buf cleanup;
	int64 moved;
	int64 moved_bytes;
	int64 pinned;
	int64 rewritten;
	char padding[128];
} gc_evac_local;

static struct {
	gc_pheader **cand_pages;
	int cand_count;
	int pin_raw_pages;
	int pin_dyn_pages;
	unsigned char *state_slab;
	size_t state_slab_cap;
	bool stress_all;
	bool log_stats;
	double t_start;
	double t_select;
	double t_pin;
	char padding[128];
	gc_evac_local local[GC_MAX_MARK_THREADS];
} gc_evac_ctx;

static HL_INLINE int gc_evac_claim_batch( volatile int *next_idx, int batch ) {
#ifdef HL_VCC
	return (int)InterlockedExchangeAdd((long*)next_idx, batch);
#else
	return __atomic_fetch_add(next_idx, batch, __ATOMIC_RELAXED);
#endif
}

typedef struct {
	gc_pheader *page;
	int live_lines;
} gc_evac_cand_info;

// Pre-mark candidate selection (0 ms Pass 0): uses `ph->alloc.live_lines` recorded during the previous GC's
// flush / gc_allocator_before_mark, with zero bitmap scanning.
static int gc_evac_select_candidates_pre_mark( gc_pheader ***out_cands ) {
#ifndef HL_GC_LINES
	(void)out_cands;
	return 0;
#else
	int line_pages = 0;
	int64 total_live_lines = 0;
	int64 total_usable_lines = 0;
	int64 sparse_waste_lines = 0;
	int bucket_counts[16] = {0};
	int cand_cap = 256, ncand_all = 0;
	gc_evac_cand_info *all = (gc_evac_cand_info*)malloc(sizeof(gc_evac_cand_info) * (size_t)cand_cap);
	if( !all ) out_of_memory("gc evac candidates");

	GC_EACH_PAGE(ph) {
		if( !ph->bmp || ph->released ) continue;
		if( gc_allocator_page_part(ph) != GC_LINES_PART ) continue;
		if( ph->page_kind != MEM_KIND_DYNAMIC && ph->page_kind != MEM_KIND_NOPTR ) continue;
		if( ph->owner_class == GC_UNREWRITABLE_CLASS ) continue;
		int live, usable_lines;
		if( !gc_allocator_line_stats(ph, &live, &usable_lines) ) continue;
		line_pages++;
		total_live_lines += live;
		total_usable_lines += usable_lines;
		int pct = (live * 100) / usable_lines;
		if( pct <= gc_evac_page_max_pct ) {
			sparse_waste_lines += (usable_lines - live);
			int b = (live * 16) / usable_lines;
			if( b > 15 ) b = 15;
			bucket_counts[b]++;
			if( ncand_all == cand_cap ) {
				cand_cap *= 2;
				all = (gc_evac_cand_info*)realloc(all, sizeof(gc_evac_cand_info) * (size_t)cand_cap);
				if( !all ) out_of_memory("gc evac candidates");
			}
			all[ncand_all].page = ph;
			all[ncand_all].live_lines = live;
			ncand_all++;
		}
	}

	if( line_pages < 32 || ncand_all == 0 ||
		total_live_lines * 100 >= total_usable_lines * gc_evac_heap_pct ||
		sparse_waste_lines * 100 < total_usable_lines * gc_evac_sparsity_pct ) {
		free(all);
		return 0;
	}

	int offsets[16];
	int acc = 0;
	for(int b = 0; b < 16; b++) {
		offsets[b] = acc;
		acc += bucket_counts[b];
	}
	gc_evac_cand_info *sorted = (gc_evac_cand_info*)malloc(sizeof(gc_evac_cand_info) * (size_t)ncand_all);
	if( !sorted ) out_of_memory("gc evac sorted");
	for(int i = 0; i < ncand_all; i++) {
		int dummy_live = 0, usable_lines = 1;
		gc_allocator_line_stats(all[i].page, &dummy_live, &usable_lines);
		int b = (all[i].live_lines * 16) / usable_lines;
		if( b > 15 ) b = 15;
		sorted[offsets[b]++] = all[i];
	}
	free(all);

	int64 budget = (total_live_lines * gc_evac_budget_pct) / 100;
	int64 planned = 0;
	int selected = 0;
	gc_pheader **cands = (gc_pheader**)malloc(sizeof(gc_pheader*) * (size_t)ncand_all);
	if( !cands ) out_of_memory("gc evac cand list");
	for(int i = 0; i < ncand_all; i++) {
		if( planned > 0 && planned + sorted[i].live_lines > budget )
			break;
		gc_pheader *ph = sorted[i].page;
		ph->evac_cand = 1;
		cands[selected++] = ph;
		planned += sorted[i].live_lines;
	}
	free(sorted);
	*out_cands = cands;
	return selected;
#endif
}

// ------------------------- PRE-MARK CONSERVATIVE PINNING ------------------------------

static HL_INLINE void gc_evac_pin_if_cand( void *ptr ) {
	if( !ptr ) return;
	gc_pheader *p = GC_GET_PAGE(ptr);
	if( !p || !p->evac_cand || !INPAGE(ptr, p) ) return;
	int bid = gc_allocator_block_holding(p, (size_t)((unsigned char*)ptr - p->base));
	if( bid >= 0 )
		gc_evac_state_set_pinned(p, bid);
}

ASAN_DISABLE
static void gc_evac_pin_range( void *start, void *end ) {
	void **cur = (void**)start;
	while( (char*)cur + sizeof(void*) <= (char*)end )
		gc_evac_pin_if_cand(*cur++);
}

static void gc_evac_pin_unrewritable_page( gc_pheader *ph ) {
	if( ph->page_kind == MEM_KIND_RAW || ph->page_kind == MEM_KIND_FINALIZER ) {
		size_t off = gc_allocator_block_offset(ph, gc_allocator_first_block(ph));
		gc_evac_pin_range(ph->base + off, ph->base + ph->page_size);
		return;
	}
	// MEM_KIND_DYNAMIC page with has_unrewritable == 1: scan HVIRTUAL and unlayouted/mode-2 blocks.
	int first = gc_allocator_first_block(ph);
	int nbits = ph->block_count;
#ifdef HL_GC_LINES
	if( gc_allocator_is_line_page(ph) ) {
		int bid = gc_lines_next_start(ph, first, nbits);
		while( bid < nbits ) {
			int size = gc_lines_units_fast(ph, bid) << GC_ALIGN_BITS;
			void *block = ph->base + ((size_t)bid << GC_ALIGN_BITS);
			hl_type *t = *(hl_type**)block;
#ifdef GC_DEBUG
#	ifdef HL_64
			if( (int_val)t == 0xDDDDDDDDDDDDDDDD ) t = NULL;
#	else
			if( (int_val)t == 0xDDDDDDDD ) t = NULL;
#	endif
#endif
			if( t ) {
				if( t->kind == HVIRTUAL ) {
					vvirtual *vv = (vvirtual*)block;
					if( vv->value ) {
						gc_evac_pin_if_cand(vv->value);
						gc_pheader *vp = GC_GET_PAGE(vv->value);
						if( vp && vp->page_kind == MEM_KIND_DYNAMIC && INPAGE(vv->value, vp) && gc_allocator_is_block_start(vp, vv->value) ) {
							hl_type *vt = *(hl_type**)vv->value;
							if( vt == &hlt_dynobj ) {
								vdynobj *o = (vdynobj*)vv->value;
								gc_evac_pin_if_cand(o->raw_data);
								gc_evac_pin_if_cand(o->values);
							}
						}
					}
					if( t->virt && (size_t)size >= sizeof(vvirtual) + (size_t)t->virt->nfields * sizeof(void*) ) {
						void **vf = hl_vfields(vv);
						for(int f = 0; f < t->virt->nfields; f++)
							gc_evac_pin_if_cand(vf[f]);
					}
				} else if( gc_type_is_unrewritable(t) ) {
					gc_evac_pin_range(block, (unsigned char*)block + size);
				}
			}
			bid = gc_lines_next_start(ph, bid + 1, nbits);
		}
		return;
	}
#endif
	for(int bid = first; bid < nbits; bid++) {
		int size = gc_allocator_block_bytes(ph, bid);
		if( !size ) continue;
		void *block = gc_allocator_block(ph, bid);
		hl_type *t = *(hl_type**)block;
#ifdef GC_DEBUG
#	ifdef HL_64
		if( (int_val)t == 0xDDDDDDDDDDDDDDDD ) t = NULL;
#	else
		if( (int_val)t == 0xDDDDDDDD ) t = NULL;
#	endif
#endif
		if( !t ) continue;
		if( t->kind == HVIRTUAL ) {
			vvirtual *vv = (vvirtual*)block;
			if( vv->value ) {
				gc_evac_pin_if_cand(vv->value);
				gc_pheader *vp = GC_GET_PAGE(vv->value);
				if( vp && vp->page_kind == MEM_KIND_DYNAMIC && INPAGE(vv->value, vp) && gc_allocator_is_block_start(vp, vv->value) ) {
					hl_type *vt = *(hl_type**)vv->value;
					if( vt == &hlt_dynobj ) {
						vdynobj *o = (vdynobj*)vv->value;
						gc_evac_pin_if_cand(o->raw_data);
						gc_evac_pin_if_cand(o->values);
					}
				}
			}
			if( t->virt && (size_t)size >= sizeof(vvirtual) + (size_t)t->virt->nfields * sizeof(void*) ) {
				void **vf = hl_vfields(vv);
				for(int f = 0; f < t->virt->nfields; f++)
					gc_evac_pin_if_cand(vf[f]);
			}
		} else if( gc_type_is_unrewritable(t) ) {
			gc_evac_pin_range(block, (unsigned char*)block + size);
		}
	}
}

typedef struct {
	gc_pheader **pages;
	int count;
	volatile int next_idx;
} gc_evac_pin_ctx;

static void gc_evac_pin_worker( int tid, void *raw_ctx ) {
	(void)tid;
	gc_evac_pin_ctx *ctx = (gc_evac_pin_ctx*)raw_ctx;
	const int batch = 16;
	while( true ) {
		int start = gc_evac_claim_batch(&ctx->next_idx, batch);
		if( start >= ctx->count ) break;
		int end = start + batch;
		if( end > ctx->count ) end = ctx->count;
		for(int i = start; i < end; i++)
			gc_evac_pin_unrewritable_page(ctx->pages[i]);
	}
}

static void gc_evac_pre_mark_pin( void ) {
	for(gc_pinned_list *l = gc_pinned_lists; l; l = l->next)
		gc_evac_pin_range(l->values, l->values + l->count);
	for(int i = 0; i < gc_threads.count; i++) {
		hl_thread_info *t = gc_threads.threads[i];
		gc_evac_pin_range(t->stack_cur, t->stack_top);
		gc_evac_pin_range(&t->gc_regs, (void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1));
		gc_evac_pin_range(&t->extra_stack_data, (void**)&t->extra_stack_data + t->extra_stack_size);
	}
	for(int i = 0; i < gc_roots_count; i++) {
		gc_evac_pin_if_cand(gc_roots[i]);
		void *p = *gc_roots[i];
		if( p ) {
			gc_pheader *tp = GC_GET_PAGE(p);
			if( tp && tp->evac_cand && INPAGE(p, tp) ) {
				int tbid = gc_allocator_block_holding(tp, (size_t)((unsigned char*)p - tp->base));
				if( tbid >= 0 && p != gc_allocator_block(tp, tbid) )
					gc_evac_state_set_pinned(tp, tbid);
			}
		}
	}
	if( gc_pin_table.count > 0 ) {
		for(size_t i = 0; i < gc_pin_table.capacity; i++) {
			void *b = gc_pin_table.entries[i].block;
			if( b && b != GC_MOVE_TOMBSTONE ) {
				gc_pheader *tp = GC_GET_PAGE(b);
				if( tp && tp->evac_cand && INPAGE(b, tp) ) {
					int tbid = gc_allocator_get_block_id(tp, b);
					if( tbid >= 0 )
						gc_evac_state_set_pinned(tp, tbid);
				}
			}
		}
	}

	int pin_cap = 128, pin_count = 0;
	int pin_raw = 0, pin_dyn = 0;
	gc_pheader **pin_pages = (gc_pheader**)malloc(sizeof(gc_pheader*) * (size_t)pin_cap);
	if( !pin_pages ) out_of_memory("gc evac pin pages");
	GC_EACH_PAGE(ph) {
		if( !ph->bmp || ph->released || ph->page_kind == MEM_KIND_NOPTR ) continue;
		if( ph->page_kind == MEM_KIND_DYNAMIC && !ph->has_unrewritable ) continue;
		if( ph->page_kind == MEM_KIND_DYNAMIC ) pin_dyn++; else pin_raw++;
		if( pin_count == pin_cap ) {
			pin_cap *= 2;
			pin_pages = (gc_pheader**)realloc(pin_pages, sizeof(gc_pheader*) * (size_t)pin_cap);
			if( !pin_pages ) out_of_memory("gc evac pin pages");
		}
		pin_pages[pin_count++] = ph;
	}
	gc_evac_ctx.pin_raw_pages = pin_raw;
	gc_evac_ctx.pin_dyn_pages = pin_dyn;
	if( pin_count > 0 ) {
		if( pin_count >= 8 ) {
			gc_evac_pin_ctx pctx = { pin_pages, pin_count, 0 };
			gc_run_parallel(gc_evac_pin_worker, &pctx);
		} else {
			for(int i = 0; i < pin_count; i++)
				gc_evac_pin_unrewritable_page(pin_pages[i]);
		}
	}
	free(pin_pages);
}

/*
	Compaction (hl_gc_compact). Survivors of a phase lie a few to a page, and a page goes back only once it is empty. Right
	after a full collection the marks tell what each page holds, so a second one moves what the sparsest pages hold together
	and gives those pages back. It copies at most the caller's limit, as the copies are mapped before the pages they leave are
	released. A page over three quarters full is left alone: copying it costs more than the space it frees is worth. Below
	that the space adds up: a long-lived heap's survivors leave most of its lost space in pages over half full. The pages
	chosen are moved only when they give back what the caller asks, a floor in bytes and a part of the heap the collection
	left: the move is a second collection of the whole heap, which a small or tightly packed one does not repay.
*/
#define GC_COMPACT_MAX_PCT 75

static gc_pheader **gc_compact_pages = NULL;
static int gc_compact_count = 0;

typedef struct {
	gc_pheader *page;
	int live;
	int pct;
} gc_compact_page;

static int gc_compact_order( const void *a, const void *b ) {
	return ((const gc_compact_page*)a)->pct - ((const gc_compact_page*)b)->pct;
}

// Chooses the pages the next collection empties, the sparsest first, from the marks of the one that just ended: none when
// together they would give back less than `least_freed` bytes or `least_fraction` of the heap.
static void gc_compact_select( double limit, double least_freed, double least_fraction ) {
	int count = 0, cap = 1024;
	double heap = 0;
	gc_compact_page *all = (gc_compact_page*)malloc(sizeof(gc_compact_page) * (size_t)cap);
	if( !all ) out_of_memory("gc compact");
	GC_EACH_PAGE(ph) {
		if( !ph->released ) heap += ph->page_size;
		if( !ph->bmp || ph->released ) continue;
		if( ph->page_kind != MEM_KIND_DYNAMIC && ph->page_kind != MEM_KIND_NOPTR ) continue;
		if( ph->owner_class == GC_UNREWRITABLE_CLASS || gc_allocator_page_part(ph) == GC_LARGE_PART ) continue;
		int live = (int)gc_allocator_marked_bytes(ph,ph->bmp);
		int pct = (int)((int64)live * 100 / ph->page_size);
		if( live == 0 || pct > GC_COMPACT_MAX_PCT ) continue;
		if( count == cap ) {
			cap *= 2;
			all = (gc_compact_page*)realloc(all, sizeof(gc_compact_page) * (size_t)cap);
			if( !all ) out_of_memory("gc compact");
		}
		all[count].page = ph;
		all[count].live = live;
		all[count++].pct = pct;
	}
	qsort(all, (size_t)count, sizeof(gc_compact_page), gc_compact_order);
	double copied = 0, freed = 0;
	int chosen = 0;
	while( chosen < count && copied + all[chosen].live <= limit ) {
		copied += all[chosen].live;
		freed += all[chosen].page->page_size - all[chosen].live;
		chosen++;
	}
	if( freed < least_freed || freed < least_fraction * heap )
		chosen = 0;
	if( chosen > 0 ) {
		gc_compact_pages = (gc_pheader**)malloc(sizeof(gc_pheader*) * (size_t)chosen);
		if( !gc_compact_pages ) out_of_memory("gc compact");
		for(int i = 0; i < chosen; i++)
			gc_compact_pages[i] = all[i].page;
	}
	gc_compact_count = chosen;
	free(all);
}

static void gc_evac_prepare( bool stress_all ) {
	bool log_stats = (gc_evac_mode >= 2 || gc_move_stress >= 2);
	double t0 = log_stats ? hl_sys_time() : 0.0;

	gc_pheader **cands = NULL;
	int cand_count = 0;
	if( stress_all ) {
		int cap = 128;
		cands = (gc_pheader**)malloc(sizeof(gc_pheader*) * (size_t)cap);
		if( !cands ) out_of_memory("gc evac stress cands");
		GC_EACH_PAGE(ph) {
			if( !ph->bmp || ph->released ) continue;
			if( ph->page_kind == MEM_KIND_FINALIZER || ph->page_kind == MEM_KIND_RAW ) continue;
			if( gc_allocator_page_part(ph) == GC_LARGE_PART ) continue;
			ph->evac_cand = 1;
			if( cand_count == cap ) {
				cap *= 2;
				cands = (gc_pheader**)realloc(cands, sizeof(gc_pheader*) * (size_t)cap);
				if( !cands ) out_of_memory("gc evac stress cands");
			}
			cands[cand_count++] = ph;
		}
		if( cand_count == 0 ) {
			free(cands);
			return;
		}
	} else if( gc_compact_count > 0 ) {
		cands = gc_compact_pages;
		cand_count = gc_compact_count;
		for(int i = 0; i < cand_count; i++)
			cands[i]->evac_cand = 1;
		gc_compact_pages = NULL;
		gc_compact_count = 0;
	} else {
		cand_count = gc_evac_select_candidates_pre_mark(&cands);
		if( cand_count == 0 ) return;
	}
	unsigned char *prev_slab = gc_evac_ctx.state_slab;
	size_t prev_slab_cap = gc_evac_ctx.state_slab_cap;
	memset(&gc_evac_ctx, 0, sizeof(gc_evac_ctx));
	gc_evac_ctx.state_slab = prev_slab;
	gc_evac_ctx.state_slab_cap = prev_slab_cap;

	size_t total_st = 0;
	for(int i = 0; i < cand_count; i++) {
		size_t b = (size_t)((cands[i]->block_count + 3) >> 2);
		total_st += b ? b : 1;
	}
	if( total_st > gc_evac_ctx.state_slab_cap ) {
		free(gc_evac_ctx.state_slab);
		gc_evac_ctx.state_slab = (unsigned char*)malloc(total_st);
		if( !gc_evac_ctx.state_slab ) out_of_memory("gc evac state slab");
		gc_evac_ctx.state_slab_cap = total_st;
	}
	memset(gc_evac_ctx.state_slab, 0, total_st);
	size_t st_off = 0;
	for(int i = 0; i < cand_count; i++) {
		size_t b = (size_t)((cands[i]->block_count + 3) >> 2);
		if( !b ) b = 1;
		cands[i]->evac_state = gc_evac_ctx.state_slab + st_off;
		st_off += b;
	}
	double t1 = log_stats ? hl_sys_time() : 0.0;

	gc_evac_ctx.cand_pages = cands;
	gc_evac_ctx.cand_count = cand_count;
	gc_evac_ctx.stress_all = stress_all;
	gc_evac_ctx.log_stats = log_stats;
	gc_evac_ctx.t_start = t0;
	gc_evac_ctx.t_select = t1;

	gc_evac_pre_mark_pin();

	if( !stress_all )
		gc_allocator_evac_harvest_empty();
	gc_allocator_evac_begin();
	gc_evac_ctx.t_pin = log_stats ? hl_sys_time() : 0.0;
	gc_evac_active = true;
}

// ------------------------- SINGLE-PASS EVACUATING MARK --------------------------------

// Resolves a precise pointer slot `*slot` targeting candidate page `page`:
// atomically claims/copies/forwards `old_ptr -> new_ptr`, rewrites `*slot`, and returns the block to push
// (or NULL if nothing needs to be pushed to the mark stack).
static HL_INLINE void *gc_evac_handle_cand_ptr( gc_pheader *page, void **slot, void *p, int tid, gc_pheader **out_push_page ) {
	void *old_ptr = p;
	ptrdiff_t interior_off = 0;
	int bid = gc_allocator_evac_resolve(page, p, &old_ptr, &interior_off);
	if( bid < 0 ) return NULL;

	unsigned char st = gc_evac_state_load(page, bid);
	if( st == EVAC_UNVISITED ) {
		st = gc_evac_state_try_claim(page, bid);
		if( st == EVAC_UNVISITED ) {
			bool is_dyn = (page->page_kind == MEM_KIND_DYNAMIC);
			bool can_move = true;
			if( is_dyn ) {
				hl_type *t = *(hl_type**)old_ptr;
				if( !t || t->kind == HVIRTUAL )
					can_move = false;
			}
			int size = can_move ? gc_allocator_block_bytes(page, bid) : 0;
			if( !size ) can_move = false;
			if( !can_move ) {
				atomic_bit_set(&page->bmp[bid >> 3], 1 << (bid & 7));
				gc_evac_state_publish(page, bid, EVAC_PINNED);
				gc_evac_ctx.local[tid].pinned++;
				if( MEM_HAS_PTR(page->page_kind) ) {
					*out_push_page = page;
					return old_ptr;
				}
				return NULL;
			}
			int alloc_sz = size;
			gc_pheader *dest_p = NULL;
			int dest_bid = -1;
			void *new_ptr = gc_allocator_alloc_evac_tid(tid, &alloc_sz, page->page_kind, page->owner_class,
				&dest_p, &dest_bid, gc_move_lock, gc_move_unlock);
			if( !new_ptr ) out_of_memory("gc evacuate");
			memcpy(new_ptr, old_ptr, (size_t)size);
			if( alloc_sz > size )
				memset((unsigned char*)new_ptr + size, 0, (size_t)(alloc_sz - size));
			atomic_bit_set(&dest_p->bmp[dest_bid >> 3], 1 << (dest_bid & 7));
			if( page->id_hash_state )
				hl_gc_move_record_relocation(old_ptr, new_ptr);
			*(void**)old_ptr = new_ptr;
			gc_evac_state_publish(page, bid, EVAC_MOVED);
			if( gc_evac_ctx.stress_all || is_dyn )
				gc_evac_cleanup_push(&gc_evac_ctx.local[tid].cleanup, old_ptr, size, is_dyn);
			gc_evac_ctx.local[tid].moved++;
			gc_evac_ctx.local[tid].moved_bytes += size;
			*slot = (char*)new_ptr + interior_off;
			gc_evac_ctx.local[tid].rewritten++;
			if( MEM_HAS_PTR(dest_p->page_kind) ) {
				*out_push_page = dest_p;
				return new_ptr;
			}
			return NULL;
		}
	}
	if( st == EVAC_CLAIMING )
		st = gc_evac_state_wait(page, bid);
	if( st == EVAC_MOVED ) {
		void *new_ptr = *(void**)old_ptr;
		*slot = (char*)new_ptr + interior_off;
		gc_evac_ctx.local[tid].rewritten++;
		return NULL;
	}
	// EVAC_PINNED: mark in place (pre-mark pin left bmp == 0 so dead pinned blocks are still reclaimed).
	if( atomic_bit_set(&page->bmp[bid >> 3], 1 << (bid & 7)) ) {
		gc_evac_ctx.local[tid].pinned++;
		if( MEM_HAS_PTR(page->page_kind) ) {
			*out_push_page = page;
			return old_ptr;
		}
	}
	return NULL;
}

static void gc_evac_mark_roots( void ) {
	GC_STACK_BEGIN(&global_mark_stack);
	for(int i = 0; i < gc_roots_count; i++) {
		void *p = *gc_roots[i];
		if( !p ) continue;
		gc_pheader *page = GC_GET_PAGE(p);
		if( !page || !INPAGE(p, page) ) continue;
		if( page->evac_cand ) {
			gc_pheader *push_page = NULL;
			void *push_ptr = gc_evac_handle_cand_ptr(page, gc_roots[i], p, 0, &push_page);
			if( push_ptr )
				GC_PUSH_GEN(push_ptr, push_page);
		} else {
			int bid = gc_allocator_get_block_id(page, p);
			if( bid >= 0 && (page->bmp[bid >> 3] & (1 << (bid & 7))) == 0 ) {
				page->bmp[bid >> 3] |= 1 << (bid & 7);
				GC_PUSH_GEN(p, page);
			}
		}
	}
	GC_STACK_END();
}

static int gc_flush_mark_evac( gc_mstack *stack, int tid ) {
	GC_STACK_BEGIN(stack);
	if( !__current_stack ) return 0;
	int count = 0;
	void *ahead[GC_MARK_AHEAD];
	int ahead_first = 0, ahead_count = 0;
	while( true ) {
		while( ahead_count < GC_MARK_AHEAD && __current_stack[-1] ) {
			void *next = *--__current_stack;
			DRAM_PREFETCH(next);
			ahead[(ahead_first + ahead_count++) & (GC_MARK_AHEAD - 1)] = next;
		}
		if( !ahead_count ) break;
		void **block = (void**)ahead[ahead_first];
		ahead_first = (ahead_first + 1) & (GC_MARK_AHEAD - 1);
		ahead_count--;
		gc_pheader *page = GC_GET_PAGE(block);
		unsigned int *mark_bits = NULL;
		int pos = 0, nwords;
		if( (++count & (GC_MARK_SHARE_EVERY - 1)) == 0 && gc_mark_pool_wanted() ) {
			GC_STACK_END();
			gc_mark_pool_give(stack);
			GC_STACK_RESUME();
		}
		int size;
		bool precise_slots = false;
		void **map_words = NULL;
		void *map_old_cells = NULL;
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
			if( !t ) continue;
			if( t == &hlt_map ) {
				map_words = block;
				map_old_cells = block[1];
			}
			if( t->mark_bits && t->kind != HFUN ) {
				mark_bits = t->mark_bits;
				precise_slots = true;
				if( t->kind == HOBJ || t->kind == HSTRUCT ) {
					size = t->obj->rt ? t->obj->rt->size : gc_allocator_fast_block_size(page, block);
					if( hl_gc_card_table ) gc_young_note_old(block, size);
					nwords = (size + HL_WSIZE - 1) / HL_WSIZE;
					block++;
					pos++;
				} else if( t->kind == HENUM ) {
					int idx = ((venum*)block)->index;
					size = t->tenum->constructs[idx].size;
					if( hl_gc_card_table ) gc_young_note_old(block, size);
					nwords = (size + HL_WSIZE - 1) / HL_WSIZE - 2;
					mark_bits += idx;
					block += 2;
				} else if( t->kind == HDYNOBJ ) {
					size = (int)sizeof(vdynobj);
					if( hl_gc_card_table ) gc_young_note_old(block, size);
					nwords = (int)(sizeof(vdynobj) / HL_WSIZE);
					block++;
					pos++;
				} else {
					size = gc_allocator_fast_block_size(page, block);
					if( hl_gc_card_table ) gc_young_note_old(block, size);
					nwords = size / HL_WSIZE;
					block++;
					pos++;
				}
			} else if( t == &hlt_array_storage ) {
				precise_slots = true;
				size = gc_allocator_fast_block_size(page, block);
				if( hl_gc_card_table ) gc_young_note_old(block, size);
				nwords = size / HL_WSIZE;
				block++;
				pos++;
			} else if( t->kind == HFUN ) {
				vclosure *cl = (vclosure*)block;
				if( !cl->hasValue ) continue;
				mark_bits = cl->hasValue == 2 ? gc_closure_wrap_mark_bits : gc_closure_val_mark_bits;
				precise_slots = true;
				size = cl->hasValue == 2 ? (int)sizeof(vclosure_wrapper) : (int)sizeof(vclosure);
				if( hl_gc_card_table ) gc_young_note_old(block, size);
				nwords = size / HL_WSIZE;
				block++;
				pos++;
			} else if( t->kind == HBYTES || t->kind == HDYN || t->kind == HTYPE || t->kind == HREF || t->kind == HABSTRACT || t->kind == HNULL || t->kind == HMETHOD ) {
				mark_bits = gc_box_mark_bits;
				precise_slots = true;
				size = (int)sizeof(vdynamic);
				if( hl_gc_card_table ) gc_young_note_old(block, size);
				nwords = (int)(sizeof(vdynamic) / HL_WSIZE);
				block++;
				pos++;
			} else {
				size = gc_allocator_fast_block_size(page, block);
				if( hl_gc_card_table ) gc_young_note_old(block, size);
				nwords = size / HL_WSIZE;
			}
		} else {
			size = gc_allocator_fast_block_size(page, block);
			if( hl_gc_card_table ) gc_young_note_old(block, size);
			nwords = size / HL_WSIZE;
		}
#		else
		size = gc_allocator_fast_block_size(page, block);
		if( hl_gc_card_table ) gc_young_note_old(block, size);
		nwords = size / HL_WSIZE;
#		endif
		while( pos < nwords ) {
			if( mark_bits && (mark_bits[pos >> 5] & (1u << (pos & 31))) == 0 ) {
				pos++;
				block++;
				continue;
			}
			void **slot = block++;
			void *p = *slot;
			pos++;
			if( !p ) continue;
			page = GC_GET_PAGE(p);
			if( !page || !INPAGE(p, page) ) continue;
			if( page->evac_cand && precise_slots ) {
				gc_pheader *push_page = NULL;
				void *push_ptr = gc_evac_handle_cand_ptr(page, slot, p, tid, &push_page);
				if( push_ptr ) {
					DRAM_PREFETCH(push_ptr);
					GC_PUSH_GEN(push_ptr, push_page);
				}
			} else {
				int bid = gc_allocator_mark_bid(page, p);
				if( bid >= 0 ) {
					if( atomic_bit_set(&page->bmp[bid >> 3], 1 << (bid & 7)) ) {
						if( MEM_HAS_PTR(page->page_kind) ) DRAM_PREFETCH(p);
						GC_PUSH_GEN(p, page);
					}
				}
			}
		}
		if( map_words && map_words[1] != map_old_cells ) {
			ptrdiff_t delta = (char*)map_words[1] - (char*)map_old_cells;
			if( map_words[2] ) {
				map_words[2] = (char*)map_words[2] + delta;
				gc_evac_ctx.local[tid].rewritten++;
			}
			if( map_words[3] ) {
				map_words[3] = (char*)map_words[3] + delta;
				gc_evac_ctx.local[tid].rewritten++;
			}
		}
	}
	GC_STACK_END();
	return count;
}

// ------------------------- POST-MARK EVACUATION CLEANUP -------------------------------

typedef struct {
	gc_evac_local *locals;
	bool stress_all;
} gc_evac_cleanup_ctx;

static void gc_evac_cleanup_worker( int tid, void *raw_ctx ) {
	gc_evac_cleanup_ctx *ctx = (gc_evac_cleanup_ctx*)raw_ctx;
	gc_evac_cleanup_item *items = ctx->locals[tid].cleanup.items;
	size_t n = ctx->locals[tid].cleanup.count;
	if( !items ) return;
	if( ctx->stress_all ) {
		for(size_t i = 0; i < n; i++) {
			void *op = items[i].old_ptr;
			int sz = items[i].size;
			if( items[i].is_dyn ) {
				*(void**)op = NULL;
				if( sz > (int)sizeof(void*) )
					memset((unsigned char*)op + sizeof(void*), 0xDF, (size_t)(sz - (int)sizeof(void*)));
			} else {
				memset(op, 0xDF, (size_t)sz);
			}
		}
	} else {
		for(size_t i = 0; i < n; i++)
			*(void**)items[i].old_ptr = NULL;
	}
	free(items);
	ctx->locals[tid].cleanup.items = NULL;
	ctx->locals[tid].cleanup.count = 0;
	ctx->locals[tid].cleanup.cap = 0;
}

static void gc_evac_finish( void ) {
	bool log_stats = gc_evac_ctx.log_stats;
	bool stress_all = gc_evac_ctx.stress_all;
	double t_mark_end = log_stats ? hl_sys_time() : 0.0;

	gc_evac_active = false;
	gc_allocator_evac_end();

	gc_evac_cleanup_ctx cctx = { gc_evac_ctx.local, stress_all };
	gc_run_parallel(gc_evac_cleanup_worker, &cctx);

	for(int i = 0; i < gc_evac_ctx.cand_count; i++) {
		gc_pheader *ph = gc_evac_ctx.cand_pages[i];
		ph->evac_cand = 0;
		ph->evac_state = NULL;
	}
	free(gc_evac_ctx.cand_pages);
	gc_evac_ctx.cand_pages = NULL;
	free(gc_evac_ctx.state_slab);
	gc_evac_ctx.state_slab = NULL;
	gc_evac_ctx.state_slab_cap = 0;

	if( !stress_all )
		gc_allocator_evac_drain_pool();

	int64 moved = 0, moved_bytes = 0, pinned = 0, rewritten = 0;
	for(int t = 0; t < GC_MAX_MARK_THREADS; t++) {
		moved += gc_evac_ctx.local[t].moved;
		moved_bytes += gc_evac_ctx.local[t].moved_bytes;
		pinned += gc_evac_ctx.local[t].pinned;
		rewritten += gc_evac_ctx.local[t].rewritten;
	}

	double t_end = log_stats ? hl_sys_time() : 0.0;
	if( stress_all ) {
		gc_move_stress_total_moved += moved;
		gc_move_stress_collections++;
		if( gc_move_stress >= 2 ) {
			fprintf(stderr, "GC-MOVE-STRESS,n=%d,cand_pages=%d,moved=%lld,pinned=%lld,rewritten=%lld,ms=%.2f\n",
				gc_move_stress_collections, gc_evac_ctx.cand_count, (long long)moved, (long long)pinned,
				(long long)rewritten, (t_end - gc_evac_ctx.t_start) * 1000.0);
			fflush(stderr);
		}
	} else {
		gc_evac_collections++;
		if( gc_evac_mode >= 2 ) {
			fprintf(stderr, "GC-EVAC,n=%d,cand_pages=%d,pin_raw=%d,pin_dyn=%d,moved=%lld,moved_bytes=%lld,pinned=%lld,rewritten=%lld,sel=%.1f,pin=%.1f,mark_evac=%.1f,clean=%.1f,evac_overhead_ms=%.2f\n",
				gc_evac_collections, gc_evac_ctx.cand_count, gc_evac_ctx.pin_raw_pages, gc_evac_ctx.pin_dyn_pages,
				(long long)moved, (long long)moved_bytes,
				(long long)pinned, (long long)rewritten,
				(gc_evac_ctx.t_select - gc_evac_ctx.t_start) * 1000.0,
				(gc_evac_ctx.t_pin - gc_evac_ctx.t_select) * 1000.0,
				(t_mark_end - gc_evac_ctx.t_pin) * 1000.0,
				(t_end - t_mark_end) * 1000.0,
				((gc_evac_ctx.t_pin - gc_evac_ctx.t_start) + (t_end - t_mark_end)) * 1000.0);
			for(int part=0;part<GC_PARTITIONS;part++)
				for(int kind=0;kind<4;kind++)
					if( gc_evac_pin_blocks[part][kind] ) {
						fprintf(stderr, "GC-EVAC-PINS,n=%d,class=%d,kind=%d,blocks=%d,bytes=%lld\n", gc_evac_collections, part, kind,
							gc_evac_pin_blocks[part][kind], (long long)gc_evac_pin_bytes[part][kind]);
						gc_evac_pin_blocks[part][kind] = 0;
						gc_evac_pin_bytes[part][kind] = 0;
					}
			fflush(stderr);
		}
	}
}
