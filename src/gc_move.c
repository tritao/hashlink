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

// Fast object identity hash for ObjectMap keys (always block starts): skips page/state lookup when blocks cannot move.
HL_API unsigned int hl_gc_obj_hash( void *ptr ) {
	if( !ptr ) return 0;
#ifndef HL_GC_LINES
	if( !gc_move_stress )
		return gc_mix_address(ptr);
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
}

// ------------------------- EVACUATION ENGINE (PHASE 5a + HL_GC_MOVE_STRESS) -----------

extern hl_type hlt_map;

static int gc_move_stress = 0;
static int gc_evac_mode = 0;
static int gc_evac_heap_pct = 78;     // trigger evacuation when line-heap live % < this
static int gc_evac_page_max_pct = 45; // candidate line pages with live % <= this
static int gc_evac_sparsity_pct = 25; // require reclaimable sparse-page bytes >= this % of mapped line heap
static int gc_evac_budget_pct = 20;   // max % of total live bytes to copy per full GC
static int64 gc_move_stress_total_moved = 0;
static int gc_move_stress_collections = 0;
static int gc_evac_collections = 0;

static void gc_move_init( void ) {
	const char *env = getenv("HL_GC_MOVE_STRESS");
	gc_move_stress = env ? atoi(env) : 0;
	if( gc_move_stress < 0 ) gc_move_stress = 0;

	const char *evac = getenv("HL_GC_EVAC");
#ifdef HL_GC_LINES
	gc_evac_mode = evac ? atoi(evac) : 1;
#else
	gc_evac_mode = evac ? atoi(evac) : 0;
#endif
	if( gc_evac_mode < 0 ) gc_evac_mode = 0;

	const char *hp = getenv("HL_GC_EVAC_HEAP_PCT");
	if( hp && atoi(hp) > 0 && atoi(hp) <= 100 ) gc_evac_heap_pct = atoi(hp);
	const char *pp = getenv("HL_GC_EVAC_MAX_PCT");
	if( pp && atoi(pp) > 0 && atoi(pp) <= 100 ) gc_evac_page_max_pct = atoi(pp);
	const char *sp = getenv("HL_GC_EVAC_SPARSITY_PCT");
	if( sp && atoi(sp) >= 0 && atoi(sp) <= 100 ) gc_evac_sparsity_pct = atoi(sp);
	const char *bp = getenv("HL_GC_EVAC_BUDGET_PCT");
	if( bp && atoi(bp) > 0 && atoi(bp) <= 100 ) gc_evac_budget_pct = atoi(bp);
}

HL_API int64 hl_gc_move_stress_moved_count( void ) {
	return gc_move_stress_total_moved;
}

typedef struct {
	void **keys;
	size_t capacity;
	size_t count;
} gc_move_ptr_set;

static void gc_move_set_init( gc_move_ptr_set *s, size_t cap ) {
	s->keys = (void**)calloc(cap, sizeof(void*));
	if( !s->keys ) out_of_memory("gc move pin set");
	s->capacity = cap;
	s->count = 0;
}

static void gc_move_set_free( gc_move_ptr_set *s ) {
	free(s->keys);
	s->keys = NULL;
	s->capacity = 0;
	s->count = 0;
}

static void gc_move_set_grow( gc_move_ptr_set *s ) {
	size_t new_cap = s->capacity ? s->capacity * 2 : 1024;
	void **next = (void**)calloc(new_cap, sizeof(void*));
	if( !next ) out_of_memory("gc move pin set");
	size_t mask = new_cap - 1;
	for(size_t i = 0; i < s->capacity; i++) {
		void *k = s->keys[i];
		if( !k ) continue;
		size_t slot = gc_move_ptr_slot(k, mask);
		while( next[slot] ) slot = (slot + 1) & mask;
		next[slot] = k;
	}
	free(s->keys);
	s->keys = next;
	s->capacity = new_cap;
}

static void gc_move_set_add( gc_move_ptr_set *s, void *ptr ) {
	if( !ptr ) return;
	if( (s->count + 1) * 10 >= s->capacity * 7 )
		gc_move_set_grow(s);
	size_t mask = s->capacity - 1;
	size_t slot = gc_move_ptr_slot(ptr, mask);
	while( true ) {
		void *cur = s->keys[slot];
		if( cur == ptr ) return;
		if( cur == NULL ) {
			s->keys[slot] = ptr;
			s->count++;
			return;
		}
		slot = (slot + 1) & mask;
	}
}

static HL_INLINE bool gc_move_set_has( const gc_move_ptr_set *s, void *ptr ) {
	if( !ptr || s->count == 0 ) return false;
	size_t mask = s->capacity - 1;
	size_t slot = gc_move_ptr_slot(ptr, mask);
	while( true ) {
		void *cur = s->keys[slot];
		if( cur == NULL ) return false;
		if( cur == ptr ) return true;
		slot = (slot + 1) & mask;
	}
}

// O(1) in-place forwarding lookup: a moved block on a candidate page has its bmp bit cleared
// and its new address stored directly in word 0 (`*(void**)old_ptr`).
static HL_INLINE void *gc_evac_lookup_fwd_ex( void *p, bool precise ) {
	if( !p ) return NULL;
	gc_pheader *tp = GC_GET_PAGE(p);
	if( !tp || !tp->evac_cand || !INPAGE(p, tp) ) return NULL;
	if( gc_allocator_evac_is_moved(tp, p, precise) )
		return *(void**)p;
	return NULL;
}

static HL_INLINE void *gc_evac_lookup_fwd( void *p ) {
	return gc_evac_lookup_fwd_ex(p, false);
}

static HL_INLINE int gc_ctz64( uint64_t bits ) {
#ifdef HL_VCC
	unsigned long tz;
	_BitScanForward64(&tz, bits);
	return (int)tz;
#else
	return __builtin_ctzll(bits);
#endif
}

/*
 * Shared layout decoder for Pass 1 (pin discovery) and Pass 3 (pointer fixup).
 * Mirrors gc_flush_mark in gc.c verbatim so both passes agree on every word.
 * Returns:
 *   0 = no pointer slots to scan/update
 *   1 = precise layout (*out_words, *out_pos, *out_nwords, *out_mark_bits)
 *   2 = conservative / unlayouted (all words 0..size/HL_WSIZE-1 pin their targets)
 */
static int gc_move_decode_layout( gc_pheader *ph, void *raw_block, int size,
	void ***out_words, int *out_pos, int *out_nwords, unsigned int **out_mark_bits ) {
	if( ph->page_kind == MEM_KIND_NOPTR ) return 0;
	int nwords = size / HL_WSIZE;
	void **words = (void**)raw_block;
	if( ph->page_kind != MEM_KIND_DYNAMIC ) {
		*out_words = words;
		*out_pos = 0;
		*out_nwords = nwords;
		*out_mark_bits = NULL;
		return 2;
	}
	hl_type *t = *(hl_type**)raw_block;
#ifdef GC_DEBUG
#	ifdef HL_64
	if( (int_val)t == 0xDDDDDDDDDDDDDDDD ) return 0;
#	else
	if( (int_val)t == 0xDDDDDDDD ) return 0;
#	endif
#endif
	if( !t ) return 0;
	if( t->mark_bits && t->kind != HFUN ) {
		unsigned int *mb = t->mark_bits;
		int pos = 0;
		if( t->kind == HENUM ) {
			mb += ((venum*)raw_block)->index;
			words += 2;
			nwords -= 2;
		} else {
			words++;
			pos++;
		}
		*out_words = words;
		*out_pos = pos;
		*out_nwords = nwords;
		*out_mark_bits = mb;
		return 1;
	}
	if( t == &hlt_array_storage ) {
		*out_words = words + 1;
		*out_pos = 1;
		*out_nwords = nwords;
		*out_mark_bits = NULL;
		return 1;
	}
	if( t->kind == HFUN ) {
		vclosure *cl = (vclosure*)raw_block;
		if( !cl->hasValue ) return 0;
		*out_mark_bits = cl->hasValue == 2 ? gc_closure_wrap_mark_bits : gc_closure_val_mark_bits;
		if( cl->hasValue != 2 ) nwords = (int)(sizeof(vclosure) / HL_WSIZE);
		*out_words = words + 1;
		*out_pos = 1;
		*out_nwords = nwords;
		return 1;
	}
	if( t->kind == HBYTES || t->kind == HDYN || t->kind == HTYPE || t->kind == HREF ||
		t->kind == HABSTRACT || t->kind == HNULL || t->kind == HMETHOD ) {
		*out_words = words + 1;
		*out_pos = 1;
		*out_nwords = (int)(sizeof(vdynamic) / HL_WSIZE);
		*out_mark_bits = gc_box_mark_bits;
		return 1;
	}
	*out_words = words;
	*out_pos = 0;
	*out_nwords = nwords;
	*out_mark_bits = NULL;
	return 2;
}

static HL_INLINE void gc_move_pin_if_cand( gc_move_ptr_set *pins, void *ptr ) {
	if( !ptr ) return;
	gc_pheader *p = GC_GET_PAGE(ptr);
	if( !p || !p->evac_cand || !INPAGE(ptr, p) ) return;
	int bid = gc_allocator_block_holding(p, (size_t)((unsigned char*)ptr - p->base));
	if( bid >= 0 )
		gc_move_set_add(pins, gc_allocator_block(p, bid));
}

ASAN_DISABLE
static void gc_move_pin_range( gc_move_ptr_set *pins, void *start, void *end ) {
	void **cur = (void**)start;
	while( (char*)cur + sizeof(void*) <= (char*)end )
		gc_move_pin_if_cand(pins, *cur++);
}

// Fast exact live-byte count on a page using 64-bit bitmap skips.
static int gc_evac_page_live_bytes( gc_pheader *ph ) {
	int first = gc_allocator_first_block(ph);
	int nbits = ph->block_count;
	int live = 0;
	int w_end = nbits >> 6;
	const uint64_t *words = (const uint64_t*)ph->bmp;
	for(int w = first >> 6; w < w_end; w++) {
		uint64_t bits = words[w];
		if( !bits ) continue;
		int base = w << 6;
		if( base < first ) bits &= ~((1ULL << (first - base)) - 1ULL);
		while( bits ) {
			int bid = base + gc_ctz64(bits);
			bits &= bits - 1;
			live += gc_allocator_block_bytes(ph, bid);
		}
	}
	for(int bid = w_end << 6; bid < nbits; bid++) {
		if( bid >= first && (ph->bmp[bid >> 3] & (1 << (bid & 7))) )
			live += gc_allocator_block_bytes(ph, bid);
	}
	return live;
}

typedef struct {
	gc_pheader *page;
	int live_bytes;
} gc_evac_cand_info;

static HL_INLINE int gc_evac_claim_batch( volatile int *next_idx, int batch ) {
#ifdef HL_VCC
	return (int)InterlockedExchangeAdd((long*)next_idx, batch);
#else
	return __atomic_fetch_add(next_idx, batch, __ATOMIC_RELAXED);
#endif
}

typedef struct {
	gc_pheader **pages;
	int *live_bytes;
	int count;
	volatile int next_idx;
} gc_evac_p0_ctx;

static void gc_evac_pass0_worker( int tid, void *raw_ctx ) {
	(void)tid;
	gc_evac_p0_ctx *ctx = (gc_evac_p0_ctx*)raw_ctx;
	const int batch = 32;
	while( true ) {
		int start = gc_evac_claim_batch(&ctx->next_idx, batch);
		if( start >= ctx->count ) break;
		int end = start + batch;
		if( end > ctx->count ) end = ctx->count;
		for(int i = start; i < end; i++)
			ctx->live_bytes[i] = gc_evac_page_live_bytes(ctx->pages[i]);
	}
}

// Selects sparse Immix line pages (16-bucket sparsity histogram, sparsest first) into `evac_cand`.
static int gc_evac_select_candidates( void ) {
#ifndef HL_GC_LINES
	return 0;
#else
	int cap = 512, nall = 0;
	gc_pheader **all_pages = (gc_pheader**)malloc(sizeof(gc_pheader*) * (size_t)cap);
	if( !all_pages ) out_of_memory("gc evac p0 pages");

	GC_EACH_PAGE(ph) {
		if( !ph->bmp ) continue;
		if( gc_allocator_page_part(ph) != GC_LINES_PART ) continue;
		if( ph->page_kind != MEM_KIND_DYNAMIC && ph->page_kind != MEM_KIND_NOPTR ) continue;
		if( nall == cap ) {
			cap *= 2;
			all_pages = (gc_pheader**)realloc(all_pages, sizeof(gc_pheader*) * (size_t)cap);
			if( !all_pages ) out_of_memory("gc evac p0 pages");
		}
		all_pages[nall++] = ph;
	}
	if( nall < 32 ) {
		free(all_pages);
		return 0;
	}

	int *live_arr = (int*)malloc(sizeof(int) * (size_t)nall);
	if( !live_arr ) out_of_memory("gc evac p0 live");
	gc_evac_p0_ctx p0 = { all_pages, live_arr, nall, 0 };
	gc_run_parallel(gc_evac_pass0_worker, &p0);

	int line_pages = 0;
	int64 total_live = 0;
	int64 total_usable = 0;
	int64 sparse_waste_bytes = 0;
	int bucket_counts[16] = {0};
	int cand_cap = 256, ncand_all = 0;
	gc_evac_cand_info *all = (gc_evac_cand_info*)malloc(sizeof(gc_evac_cand_info) * (size_t)cand_cap);
	if( !all ) out_of_memory("gc evac candidates");

	for(int i = 0; i < nall; i++) {
		int live = live_arr[i];
		if( live == 0 ) continue;
		gc_pheader *ph = all_pages[i];
		int usable = ph->page_size - (int)gc_allocator_block_offset(ph, gc_allocator_first_block(ph));
		line_pages++;
		total_live += live;
		total_usable += usable;
		int pct = (int)((int64)live * 100 / (usable > 0 ? usable : 1));
		if( pct <= gc_evac_page_max_pct ) {
			sparse_waste_bytes += (usable - live);
			int b = (live * 16) / (usable > 0 ? usable : 1);
			if( b > 15 ) b = 15;
			bucket_counts[b]++;
			if( ncand_all == cand_cap ) {
				cand_cap *= 2;
				all = (gc_evac_cand_info*)realloc(all, sizeof(gc_evac_cand_info) * (size_t)cand_cap);
				if( !all ) out_of_memory("gc evac candidates");
			}
			all[ncand_all].page = ph;
			all[ncand_all].live_bytes = live;
			ncand_all++;
		}
	}
	free(live_arr);
	free(all_pages);

	if( line_pages < 32 || ncand_all == 0 ||
		total_live * 100 >= total_usable * gc_evac_heap_pct ||
		sparse_waste_bytes * 100 < total_usable * gc_evac_sparsity_pct ) {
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
		gc_pheader *ph = all[i].page;
		int usable = ph->page_size - (int)gc_allocator_block_offset(ph, gc_allocator_first_block(ph));
		int b = (all[i].live_bytes * 16) / (usable > 0 ? usable : 1);
		if( b > 15 ) b = 15;
		sorted[offsets[b]++] = all[i];
	}
	free(all);

	int64 budget = (total_live * gc_evac_budget_pct) / 100;
	int64 planned = 0;
	int selected = 0;
	for(int i = 0; i < ncand_all; i++) {
		if( planned > 0 && planned + sorted[i].live_bytes > budget )
			break;
		sorted[i].page->evac_cand = 1;
		planned += sorted[i].live_bytes;
		selected++;
	}
	free(sorted);
	return selected;
#endif
}

// ------------------------- PARALLEL PASS 1d, PASS 2 & PASS 3 WORKERS ------------------

typedef struct {
	void **items;
	size_t count;
	size_t cap;
} gc_evac_pin_buf;

static void gc_evac_pin_buf_push( gc_evac_pin_buf *b, void *ptr ) {
	if( b->count == b->cap ) {
		b->cap = b->cap ? b->cap * 2 : 256;
		b->items = (void**)realloc(b->items, sizeof(void*) * b->cap);
		if( !b->items ) out_of_memory("gc evac pin buf");
	}
	b->items[b->count++] = ptr;
}

static HL_INLINE void gc_evac_pin_buf_if_cand( gc_evac_pin_buf *b, void *ptr ) {
	if( !ptr ) return;
	gc_pheader *p = GC_GET_PAGE(ptr);
	if( !p || !p->evac_cand || !INPAGE(ptr, p) ) return;
	int bid = gc_allocator_block_holding(p, (size_t)((unsigned char*)ptr - p->base));
	if( bid >= 0 )
		gc_evac_pin_buf_push(b, gc_allocator_block(p, bid));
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

typedef struct {
	gc_pheader **pages;
	int count;
	volatile int next_idx;
	const gc_move_ptr_set *pins;
	bool stress_all;
	gc_evac_pin_buf local_pins[GC_MAX_MARK_THREADS];
	gc_evac_cleanup_buf local_cleanup[GC_MAX_MARK_THREADS];
	int64 local_moved[GC_MAX_MARK_THREADS];
	int64 local_moved_bytes[GC_MAX_MARK_THREADS];
	int64 local_pinned[GC_MAX_MARK_THREADS];
	int64 local_rewritten[GC_MAX_MARK_THREADS];
} gc_evac_par_ctx;

static void gc_evac_scan_page_pins( gc_pheader *ph, gc_evac_pin_buf *pbuf ) {
	int first = gc_allocator_first_block(ph);
	int nbits = ph->block_count;
	int w_end = nbits >> 6;
	const uint64_t *bwords = (const uint64_t*)ph->bmp;
	bool is_dyn = (ph->page_kind == MEM_KIND_DYNAMIC);

	for(int w = first >> 6; w <= w_end; w++) {
		uint64_t bits;
		int base = w << 6;
		if( w < w_end ) {
			bits = bwords[w];
			if( !bits ) continue;
			if( base < first ) bits &= ~((1ULL << (first - base)) - 1ULL);
		} else {
			bits = 0;
			for(int bid = base; bid < nbits; bid++)
				if( bid >= first && (ph->bmp[bid >> 3] & (1 << (bid & 7))) )
					bits |= 1ULL << (bid - base);
			if( !bits ) break;
		}
		while( bits ) {
			int bid = base + gc_ctz64(bits);
			bits &= bits - 1;
			int size = gc_allocator_block_bytes(ph, bid);
			if( !size ) continue;
			void *block = gc_allocator_block(ph, bid);

			if( is_dyn ) {
				hl_type *t = *(hl_type**)block;
				if( t ) {
					gc_evac_pin_buf_if_cand(pbuf, t);
					if( t->kind == HVIRTUAL ) {
						vvirtual *vv = (vvirtual*)block;
						if( vv->value ) {
							gc_evac_pin_buf_if_cand(pbuf, vv->value);
							if( vv->value->t && vv->value->t->kind == HDYNOBJ ) {
								vdynobj *o = (vdynobj*)vv->value;
								gc_evac_pin_buf_if_cand(pbuf, o->raw_data);
								gc_evac_pin_buf_if_cand(pbuf, o->values);
							}
						}
						if( t->virt ) {
							void **vf = hl_vfields(vv);
							for(int f = 0; f < t->virt->nfields; f++)
								gc_evac_pin_buf_if_cand(pbuf, vf[f]);
						}
					}
				}
			}

			void **words;
			int pos, nwords;
			unsigned int *mark_bits;
			int mode = gc_move_decode_layout(ph, block, size, &words, &pos, &nwords, &mark_bits);
			if( mode == 0 ) continue;
			if( mode == 2 ) {
				while( pos < nwords ) {
					gc_evac_pin_buf_if_cand(pbuf, *words++);
					pos++;
				}
			} else {
				while( pos < nwords ) {
					if( mark_bits && (mark_bits[pos >> 5] & (1u << (pos & 31))) == 0 ) {
						pos++;
						words++;
						continue;
					}
					void *p = *words++;
					pos++;
					if( !p ) continue;
					gc_pheader *tp = GC_GET_PAGE(p);
					if( tp && tp->evac_cand && tp->page_kind == MEM_KIND_NOPTR && INPAGE(p, tp) && !gc_allocator_is_block_start(tp, p) ) {
						int tbid = gc_allocator_block_holding(tp, (size_t)((unsigned char*)p - tp->base));
						if( tbid >= 0 )
							gc_evac_pin_buf_push(pbuf, gc_allocator_block(tp, tbid));
					}
				}
			}
		}
	}
}

static void gc_evac_pass1_worker( int tid, void *raw_ctx ) {
	gc_evac_par_ctx *ctx = (gc_evac_par_ctx*)raw_ctx;
	gc_evac_pin_buf *pbuf = &ctx->local_pins[tid];
	const int batch = 32;
	while( true ) {
		int start = gc_evac_claim_batch(&ctx->next_idx, batch);
		if( start >= ctx->count ) break;
		int end = start + batch;
		if( end > ctx->count ) end = ctx->count;
		for(int i = start; i < end; i++)
			gc_evac_scan_page_pins(ctx->pages[i], pbuf);
	}
}

static void gc_evac_pass2_worker( int tid, void *raw_ctx ) {
	gc_evac_par_ctx *ctx = (gc_evac_par_ctx*)raw_ctx;
	const gc_move_ptr_set *pins = ctx->pins;
	bool stress_all = ctx->stress_all;
	gc_evac_cleanup_buf *cl = &ctx->local_cleanup[tid];
	int64 moved = 0, moved_bytes = 0, skipped_pinned = 0;
	const int batch = 16;

	while( true ) {
		int start = gc_evac_claim_batch(&ctx->next_idx, batch);
		if( start >= ctx->count ) break;
		int end = start + batch;
		if( end > ctx->count ) end = ctx->count;
		for(int i = start; i < end; i++) {
			gc_pheader *ph = ctx->pages[i];
			int first = gc_allocator_first_block(ph);
			int nbits = ph->block_count;
			int w_end = nbits >> 6;
			uint64_t *bwords = (uint64_t*)ph->bmp;
			bool is_dyn = (ph->page_kind == MEM_KIND_DYNAMIC);

			for(int w = first >> 6; w <= w_end; w++) {
				uint64_t bits;
				int base = w << 6;
				if( w < w_end ) {
					bits = bwords[w];
					if( !bits ) continue;
					if( base < first ) bits &= ~((1ULL << (first - base)) - 1ULL);
				} else {
					bits = 0;
					for(int bid = base; bid < nbits; bid++)
						if( bid >= first && (ph->bmp[bid >> 3] & (1 << (bid & 7))) )
							bits |= 1ULL << (bid - base);
					if( !bits ) break;
				}
				while( bits ) {
					int bid = base + gc_ctz64(bits);
					bits &= bits - 1;
					int size = gc_allocator_block_bytes(ph, bid);
					if( !size ) continue;
					void *old_ptr = gc_allocator_block(ph, bid);
					if( gc_move_set_has(pins, old_ptr) ) {
						skipped_pinned++;
						continue;
					}
					if( is_dyn ) {
						hl_type *t = *(hl_type**)old_ptr;
						if( !t || t->kind == HVIRTUAL ) {
							skipped_pinned++;
							continue;
						}
					}
					int alloc_sz = size;
					gc_pheader *dest_p = NULL;
					int dest_bid = -1;
					void *new_ptr = gc_allocator_alloc_evac_tid(tid, &alloc_sz, ph->page_kind, ph->owner_class,
						&dest_p, &dest_bid, gc_move_lock, gc_move_unlock);
					if( !new_ptr ) out_of_memory("gc evacuate");
					memcpy(new_ptr, old_ptr, (size_t)size);
					if( alloc_sz > size )
						memset((unsigned char*)new_ptr + size, 0, (size_t)(alloc_sz - size));
					dest_p->bmp[dest_bid >> 3] |= (unsigned char)(1 << (dest_bid & 7));
					if( hl_gc_card_table && MEM_HAS_PTR(ph->page_kind) )
						gc_young_note_old(new_ptr, alloc_sz);
					ph->bmp[bid >> 3] &= (unsigned char)~(1 << (bid & 7));
					if( ph->id_hash_state )
						hl_gc_move_record_relocation(old_ptr, new_ptr);
					*(void**)old_ptr = new_ptr;
					if( stress_all || is_dyn )
						gc_evac_cleanup_push(cl, old_ptr, size, is_dyn);
					moved++;
					moved_bytes += size;
				}
			}
		}
	}
	ctx->local_moved[tid] = moved;
	ctx->local_moved_bytes[tid] = moved_bytes;
	ctx->local_pinned[tid] = skipped_pinned;
}

// Fast layout decoder for Pass 3 on MEM_KIND_DYNAMIC pages: avoids calling gc_allocator_block_bytes
// when the object's type already gives its exact word count (HOBJ, HSTRUCT, HENUM, HDYNOBJ, HFUN, boxes).
static HL_INLINE int gc_move_decode_dyn_layout( gc_pheader *ph, int bid, void *raw_block,
	void ***out_words, int *out_pos, int *out_nwords, unsigned int **out_mark_bits ) {
	hl_type *t = *(hl_type**)raw_block;
#ifdef GC_DEBUG
#	ifdef HL_64
	if( (int_val)t == 0xDDDDDDDDDDDDDDDD ) return 0;
#	else
	if( (int_val)t == 0xDDDDDDDD ) return 0;
#	endif
#endif
	if( !t ) return 0;
	void **words = (void**)raw_block;
	if( t->mark_bits && t->kind != HFUN ) {
		unsigned int *mb = t->mark_bits;
		int pos = 0, size;
		if( t->kind == HOBJ || t->kind == HSTRUCT ) {
			size = t->obj->rt ? t->obj->rt->size : gc_allocator_block_bytes(ph, bid);
			*out_nwords = (size + HL_WSIZE - 1) / HL_WSIZE;
			words++;
			pos++;
		} else if( t->kind == HENUM ) {
			int idx = ((venum*)raw_block)->index;
			size = t->tenum->constructs[idx].size;
			mb += idx;
			*out_nwords = (size + HL_WSIZE - 1) / HL_WSIZE - 2;
			words += 2;
		} else if( t->kind == HDYNOBJ ) {
			*out_nwords = (int)(sizeof(vdynobj) / HL_WSIZE);
			words++;
			pos++;
		} else {
			size = gc_allocator_block_bytes(ph, bid);
			*out_nwords = size / HL_WSIZE;
			words++;
			pos++;
		}
		*out_words = words;
		*out_pos = pos;
		*out_mark_bits = mb;
		return 1;
	}
	if( t == &hlt_array_storage ) {
		int size = gc_allocator_block_bytes(ph, bid);
		*out_words = words + 1;
		*out_pos = 1;
		*out_nwords = size / HL_WSIZE;
		*out_mark_bits = NULL;
		return 1;
	}
	if( t->kind == HFUN ) {
		vclosure *cl = (vclosure*)raw_block;
		if( !cl->hasValue ) return 0;
		*out_mark_bits = cl->hasValue == 2 ? gc_closure_wrap_mark_bits : gc_closure_val_mark_bits;
		*out_nwords = cl->hasValue == 2 ? (int)(sizeof(vclosure_wrapper) / HL_WSIZE) : (int)(sizeof(vclosure) / HL_WSIZE);
		*out_words = words + 1;
		*out_pos = 1;
		return 1;
	}
	if( t->kind == HBYTES || t->kind == HDYN || t->kind == HTYPE || t->kind == HREF ||
		t->kind == HABSTRACT || t->kind == HNULL || t->kind == HMETHOD ) {
		*out_words = words + 1;
		*out_pos = 1;
		*out_nwords = (int)(sizeof(vdynamic) / HL_WSIZE);
		*out_mark_bits = gc_box_mark_bits;
		return 1;
	}
	return 2;
}

static int64 gc_evac_fixup_page( gc_pheader *ph ) {
	int first = gc_allocator_first_block(ph);
	int nbits = ph->block_count;
	int w_end = nbits >> 6;
	const uint64_t *bwords = (const uint64_t*)ph->bmp;
	int64 rewritten = 0;

	for(int w = first >> 6; w <= w_end; w++) {
		uint64_t bits;
		int base = w << 6;
		if( w < w_end ) {
			bits = bwords[w];
			if( !bits ) continue;
			if( base < first ) bits &= ~((1ULL << (first - base)) - 1ULL);
		} else {
			bits = 0;
			for(int bid = base; bid < nbits; bid++)
				if( bid >= first && (ph->bmp[bid >> 3] & (1 << (bid & 7))) )
					bits |= 1ULL << (bid - base);
			if( !bits ) break;
		}
		while( bits ) {
			int bid = base + gc_ctz64(bits);
			bits &= bits - 1;
			void *block = gc_allocator_block(ph, bid);
			hl_type *t = *(hl_type**)block;
			if( t == &hlt_map ) {
				void **mw = (void**)block;
				void *old_cells = mw[1];
				void *new_cells = gc_evac_lookup_fwd_ex(old_cells, false);
				if( new_cells ) {
					ptrdiff_t delta = (char*)new_cells - (char*)old_cells;
					if( mw[2] ) {
						mw[2] = (char*)mw[2] + delta;
						rewritten++;
					}
					if( mw[3] ) {
						mw[3] = (char*)mw[3] + delta;
						rewritten++;
					}
				}
			}
			void **words;
			int pos, nwords;
			unsigned int *mark_bits;
			int mode = gc_move_decode_dyn_layout(ph, bid, block, &words, &pos, &nwords, &mark_bits);
			if( mode != 1 ) continue;
			while( pos < nwords ) {
				if( mark_bits && (mark_bits[pos >> 5] & (1u << (pos & 31))) == 0 ) {
					pos++;
					words++;
					continue;
				}
				void *p = *words;
				if( p ) {
					void *np = gc_evac_lookup_fwd_ex(p, true);
					if( np ) {
						*words = np;
						rewritten++;
					}
				}
				words++;
				pos++;
			}
		}
	}
	return rewritten;
}

typedef struct {
	gc_evac_cleanup_buf *bufs;
	bool stress_all;
} gc_evac_pass4_ctx;

static void gc_evac_pass4_cleanup_worker( int tid, void *raw_ctx ) {
	gc_evac_pass4_ctx *ctx = (gc_evac_pass4_ctx*)raw_ctx;
	gc_evac_cleanup_item *items = ctx->bufs[tid].items;
	size_t n = ctx->bufs[tid].count;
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
	ctx->bufs[tid].items = NULL;
}

static void gc_evac_pass3_worker( int tid, void *raw_ctx ) {
	gc_evac_par_ctx *ctx = (gc_evac_par_ctx*)raw_ctx;
	int64 local = 0;
	const int batch = 32;
	while( true ) {
		int start = gc_evac_claim_batch(&ctx->next_idx, batch);
		if( start >= ctx->count ) break;
		int end = start + batch;
		if( end > ctx->count ) end = ctx->count;
		for(int i = start; i < end; i++)
			local += gc_evac_fixup_page(ctx->pages[i]);
	}
	ctx->local_rewritten[tid] = local;
}

static void gc_evacuate( bool stress_all ) {
	bool log_stats = (gc_evac_mode >= 2 || gc_move_stress >= 2);
	double t0 = log_stats ? hl_sys_time() : 0.0;

	// ---- Pass 0: select evacuation source pages (parallel on HL_GC_LINES) ----
	int cand_pages = 0;
	if( stress_all ) {
		GC_EACH_PAGE(ph) {
			if( !ph->bmp ) continue;
			if( ph->page_kind == MEM_KIND_FINALIZER || ph->page_kind == MEM_KIND_RAW ) continue;
			if( gc_allocator_page_part(ph) == GC_LARGE_PART ) continue;
			ph->evac_cand = 1;
			cand_pages++;
		}
	} else {
		cand_pages = gc_evac_select_candidates();
	}
	if( cand_pages == 0 ) return;
	double t1 = log_stats ? hl_sys_time() : 0.0;

	gc_move_ptr_set pins;
	gc_move_set_init(&pins, 1024);

	// ---- Pass 1: discover every pinned live block on candidate pages ----

	for(gc_pinned_list *l = gc_pinned_lists; l; l = l->next)
		gc_move_pin_range(&pins, l->values, l->values + l->count);
	for(int i = 0; i < gc_threads.count; i++) {
		hl_thread_info *t = gc_threads.threads[i];
		gc_move_pin_range(&pins, t->stack_cur, t->stack_top);
		gc_move_pin_range(&pins, &t->gc_regs, (void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1));
		gc_move_pin_range(&pins, &t->extra_stack_data, (void**)&t->extra_stack_data + t->extra_stack_size);
	}
	for(int i = 0; i < gc_roots_count; i++) {
		gc_move_pin_if_cand(&pins, gc_roots[i]);
		void *p = *gc_roots[i];
		if( p ) {
			gc_pheader *tp = GC_GET_PAGE(p);
			if( tp && tp->evac_cand && INPAGE(p, tp) ) {
				int tbid = gc_allocator_block_holding(tp, (size_t)((unsigned char*)p - tp->base));
				if( tbid >= 0 ) {
					void *tblock = gc_allocator_block(tp, tbid);
					if( p != tblock ) gc_move_set_add(&pins, tblock);
				}
			}
		}
	}
	if( gc_pin_table.count > 0 ) {
		for(size_t i = 0; i < gc_pin_table.capacity; i++) {
			void *b = gc_pin_table.entries[i].block;
			if( b && b != GC_MOVE_TOMBSTONE ) {
				gc_pheader *tp = GC_GET_PAGE(b);
				if( tp && tp->evac_cand )
					gc_move_set_add(&pins, b);
			}
		}
	}

	int p1_cap = 256, p1_count = 0;
	gc_pheader **p1_pages = (gc_pheader**)malloc(sizeof(gc_pheader*) * (size_t)p1_cap);
	if( !p1_pages ) out_of_memory("gc evac p1 pages");
	GC_EACH_PAGE(ph) {
		if( !ph->bmp || ph->page_kind == MEM_KIND_NOPTR ) continue;
		if( !stress_all && ph->page_kind == MEM_KIND_DYNAMIC && !ph->has_evac_pins ) continue;
		if( p1_count == p1_cap ) {
			p1_cap *= 2;
			p1_pages = (gc_pheader**)realloc(p1_pages, sizeof(gc_pheader*) * (size_t)p1_cap);
			if( !p1_pages ) out_of_memory("gc evac p1 pages");
		}
		p1_pages[p1_count++] = ph;
	}

	gc_evac_par_ctx par;
	memset(&par, 0, sizeof(par));
	par.pages = p1_pages;
	par.count = p1_count;
	gc_run_parallel(gc_evac_pass1_worker, &par);
	free(p1_pages);
	for(int t = 0; t < GC_MAX_MARK_THREADS; t++) {
		for(size_t k = 0; k < par.local_pins[t].count; k++)
			gc_move_set_add(&pins, par.local_pins[t].items[k]);
		free(par.local_pins[t].items);
	}
	double t2 = log_stats ? hl_sys_time() : 0.0;

	// ---- Pass 2: harvest already-empty resident pages into evac pool, then parallel evacuate ----

	if( !stress_all )
		gc_allocator_evac_harvest_empty();

	gc_pheader **cand_list = (gc_pheader**)malloc(sizeof(gc_pheader*) * (size_t)cand_pages);
	if( !cand_list ) out_of_memory("gc evac cand list");
	int cand_n = 0;
	gc_allocator_evac_begin();
	int nslots = gc_allocator_evac_slots();
	for(int pid = 0; pid < nslots; pid++) {
		for(gc_pheader *ph = gc_allocator_evac_saved_head(pid); ph; ph = ph->next_page) {
			if( ph->evac_cand ) cand_list[cand_n++] = ph;
		}
	}

	memset(&par, 0, sizeof(par));
	par.pages = cand_list;
	par.count = cand_n;
	par.pins = &pins;
	par.stress_all = stress_all;
	gc_run_parallel(gc_evac_pass2_worker, &par);
	free(cand_list);
	gc_allocator_evac_end();

	int64 moved = 0, moved_bytes = 0, skipped_pinned = 0;
	for(int t = 0; t < GC_MAX_MARK_THREADS; t++) {
		moved += par.local_moved[t];
		moved_bytes += par.local_moved_bytes[t];
		skipped_pinned += par.local_pinned[t];
	}
	gc_evac_cleanup_buf cleanup_bufs[GC_MAX_MARK_THREADS];
	memcpy(cleanup_bufs, par.local_cleanup, sizeof(cleanup_bufs));
	double t3 = log_stats ? hl_sys_time() : 0.0;

	// ---- Pass 3: parallel pointer fixup across all MEM_KIND_DYNAMIC pages ----

	int64 rewritten = 0;
	if( moved > 0 ) {
		for(int i = 0; i < gc_roots_count; i++) {
			void *np = gc_evac_lookup_fwd(*gc_roots[i]);
			if( np ) {
				*gc_roots[i] = np;
				rewritten++;
			}
		}
		int p3_cap = 256, p3_count = 0;
		gc_pheader **p3_pages = (gc_pheader**)malloc(sizeof(gc_pheader*) * (size_t)p3_cap);
		if( !p3_pages ) out_of_memory("gc evac p3 pages");
		GC_EACH_PAGE(ph) {
			if( !ph->bmp || ph->page_kind != MEM_KIND_DYNAMIC ) continue;
			if( p3_count == p3_cap ) {
				p3_cap *= 2;
				p3_pages = (gc_pheader**)realloc(p3_pages, sizeof(gc_pheader*) * (size_t)p3_cap);
				if( !p3_pages ) out_of_memory("gc evac p3 pages");
			}
			p3_pages[p3_count++] = ph;
		}
		memset(&par, 0, sizeof(par));
		par.pages = p3_pages;
		par.count = p3_count;
		gc_run_parallel(gc_evac_pass3_worker, &par);
		free(p3_pages);
		for(int t = 0; t < GC_MAX_MARK_THREADS; t++)
			rewritten += par.local_rewritten[t];
	}
	double t4 = log_stats ? hl_sys_time() : 0.0;

	// ---- Pass 4: clear forwarding pointers in parallel and drain unused evac pool ----
	// Emptied candidate pages are swept/released by gc_allocator_after_mark() immediately after gc_evacuate().
	gc_evac_pass4_ctx p4;
	p4.bufs = cleanup_bufs;
	p4.stress_all = stress_all;
	gc_run_parallel(gc_evac_pass4_cleanup_worker, &p4);

	if( !stress_all )
		gc_allocator_evac_drain_pool();

	GC_EACH_PAGE(ph) {
		if( ph->evac_cand ) ph->evac_cand = 0;
	}
	double t5 = log_stats ? hl_sys_time() : 0.0;

	if( stress_all ) {
		gc_move_stress_total_moved += moved;
		gc_move_stress_collections++;
		if( gc_move_stress >= 2 ) {
			fprintf(stderr, "GC-MOVE-STRESS,n=%d,moved=%lld,pinned=%lld,rewritten=%lld,ms=%.2f\n",
				gc_move_stress_collections, (long long)moved, (long long)skipped_pinned,
				(long long)rewritten, (t5 - t0) * 1000.0);
			fflush(stderr);
		}
	} else {
		gc_evac_collections++;
		if( gc_evac_mode >= 2 ) {
			fprintf(stderr, "GC-EVAC,n=%d,cand_pages=%d,moved=%lld,moved_bytes=%lld,pinned=%lld,rewritten=%lld,p0=%.1f,p1=%.1f,p2=%.1f,p3=%.1f,p4=%.1f,evac_ms=%.2f\n",
				gc_evac_collections, cand_pages, (long long)moved, (long long)moved_bytes,
				(long long)skipped_pinned, (long long)rewritten,
				(t1 - t0) * 1000.0, (t2 - t1) * 1000.0, (t3 - t2) * 1000.0,
				(t4 - t3) * 1000.0, (t5 - t4) * 1000.0, (t5 - t0) * 1000.0);
			fflush(stderr);
		}
	}

	gc_move_set_free(&pins);
}
