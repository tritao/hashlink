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
static int gc_evac_budget_pct = 35;   // max % of total live bytes to copy per full GC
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

typedef struct {
	void *old_ptr;
	void *new_ptr;
} gc_fwd_entry;

typedef struct {
	gc_fwd_entry *entries;
	size_t capacity;
	size_t count;
} gc_fwd_table;

static void gc_fwd_init( gc_fwd_table *t, size_t cap ) {
	t->entries = (gc_fwd_entry*)calloc(cap, sizeof(gc_fwd_entry));
	if( !t->entries ) out_of_memory("gc forwarding table");
	t->capacity = cap;
	t->count = 0;
}

static void gc_fwd_free( gc_fwd_table *t ) {
	free(t->entries);
	t->entries = NULL;
	t->capacity = 0;
	t->count = 0;
}

static void gc_fwd_grow( gc_fwd_table *t ) {
	size_t new_cap = t->capacity ? t->capacity * 2 : 1024;
	gc_fwd_entry *next = (gc_fwd_entry*)calloc(new_cap, sizeof(gc_fwd_entry));
	if( !next ) out_of_memory("gc forwarding table");
	size_t mask = new_cap - 1;
	for(size_t i = 0; i < t->capacity; i++) {
		void *k = t->entries[i].old_ptr;
		if( !k ) continue;
		size_t slot = gc_move_ptr_slot(k, mask);
		while( next[slot].old_ptr ) slot = (slot + 1) & mask;
		next[slot] = t->entries[i];
	}
	free(t->entries);
	t->entries = next;
	t->capacity = new_cap;
}

static void gc_fwd_put( gc_fwd_table *t, void *old_ptr, void *new_ptr ) {
	if( (t->count + 1) * 10 >= t->capacity * 7 )
		gc_fwd_grow(t);
	size_t mask = t->capacity - 1;
	size_t slot = gc_move_ptr_slot(old_ptr, mask);
	while( t->entries[slot].old_ptr ) slot = (slot + 1) & mask;
	t->entries[slot].old_ptr = old_ptr;
	t->entries[slot].new_ptr = new_ptr;
	t->count++;
}

static HL_INLINE void *gc_fwd_get( const gc_fwd_table *t, void *old_ptr ) {
	if( !old_ptr || t->count == 0 ) return NULL;
	size_t mask = t->capacity - 1;
	size_t slot = gc_move_ptr_slot(old_ptr, mask);
	while( true ) {
		void *cur = t->entries[slot].old_ptr;
		if( cur == NULL ) return NULL;
		if( cur == old_ptr ) return t->entries[slot].new_ptr;
		slot = (slot + 1) & mask;
	}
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
	// Other MEM_KIND_DYNAMIC without mark_bits (e.g. HARRAY / varray): conservative.
	*out_words = words;
	*out_pos = 0;
	*out_nwords = nwords;
	*out_mark_bits = NULL;
	return 2;
}

static void gc_move_pin_if_cand( gc_move_ptr_set *pins, void *ptr ) {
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
#ifdef HL_VCC
			unsigned long tz;
			_BitScanForward64(&tz, bits);
			int bid = base + (int)tz;
#else
			int bid = base + __builtin_ctzll(bits);
#endif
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

// Selects sparse Immix line pages (16-bucket sparsity histogram, sparsest first) into `evac_cand`.
// Returns number of candidate pages selected (0 if heap is already compact).
static int gc_evac_select_candidates( void ) {
#ifndef HL_GC_LINES
	return 0;
#else
	int line_pages = 0;
	int64 total_live = 0;
	int64 total_usable = 0;
	int bucket_counts[16] = {0};

	// First pass: count total line-heap occupancy and bucket counts (exact live bytes per page).
	int cap = 256, ncand_all = 0;
	gc_evac_cand_info *all = (gc_evac_cand_info*)malloc(sizeof(gc_evac_cand_info) * (size_t)cap);
	if( !all ) out_of_memory("gc evac candidates");

	GC_EACH_PAGE(ph) {
		if( !ph->bmp ) continue;
		if( gc_allocator_page_part(ph) != GC_LINES_PART ) continue;
		if( ph->page_kind != MEM_KIND_DYNAMIC && ph->page_kind != MEM_KIND_NOPTR ) continue;
		int usable = ph->page_size - (int)gc_allocator_block_offset(ph, gc_allocator_first_block(ph));
		int live = gc_evac_page_live_bytes(ph);
		if( live == 0 ) continue; // already completely empty; gc_flush_empty_pages reclaims it for free
		line_pages++;
		total_live += live;
		total_usable += usable;
		int pct = (int)((int64)live * 100 / (usable > 0 ? usable : 1));
		if( pct <= gc_evac_page_max_pct ) {
			int b = (live * 16) / (usable > 0 ? usable : 1);
			if( b > 15 ) b = 15;
			bucket_counts[b]++;
			if( ncand_all == cap ) {
				cap *= 2;
				all = (gc_evac_cand_info*)realloc(all, sizeof(gc_evac_cand_info) * (size_t)cap);
				if( !all ) out_of_memory("gc evac candidates");
			}
			all[ncand_all].page = ph;
			all[ncand_all].live_bytes = live;
			ncand_all++;
		}
	}

	if( line_pages < 32 || ncand_all == 0 || total_live * 100 >= total_usable * gc_evac_heap_pct ) {
		free(all);
		return 0;
	}

	// Bucket-sort candidates from sparsest (bucket 0) to densest so we reclaim maximum pages per byte copied.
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

static void gc_evacuate( bool stress_all ) {
	double t_start = (gc_evac_mode >= 2 || gc_move_stress >= 2) ? hl_sys_time() : 0.0;

	// ---- Pass 0: select evacuation source pages (set ph->evac_cand = 1) ----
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

	gc_move_ptr_set pins;
	gc_fwd_table fwd;
	gc_move_set_init(&pins, 1024);
	gc_fwd_init(&fwd, stress_all ? 4096 : 2048);

	// ---- Pass 1: discover every pinned live block on candidate pages ----

	// 1a. Conservative roots: gc_pinned_lists and thread stacks / saved registers.
	for(gc_pinned_list *l = gc_pinned_lists; l; l = l->next)
		gc_move_pin_range(&pins, l->values, l->values + l->count);
	for(int i = 0; i < gc_threads.count; i++) {
		hl_thread_info *t = gc_threads.threads[i];
		gc_move_pin_range(&pins, t->stack_cur, t->stack_top);
		gc_move_pin_range(&pins, &t->gc_regs, (void**)&t->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1));
		gc_move_pin_range(&pins, &t->extra_stack_data, (void**)&t->extra_stack_data + t->extra_stack_size);
	}

	// 1b. Exact roots: pin any interior-pointer target or heap-resident root holder on candidate pages.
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

	// 1c. Explicit native pins (hl_gc_pin).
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

	// 1d. Heap scan: targets of conservative/unlayouted blocks, interior heap pointers,
	//     and HVIRTUAL derived field targets.
	GC_EACH_PAGE(ph) {
		if( !ph->bmp ) continue;
		if( ph->page_kind == MEM_KIND_NOPTR ) continue;
		for(int bid = gc_allocator_first_block(ph); bid < ph->block_count; bid++) {
			if( (ph->bmp[bid >> 3] & (1 << (bid & 7))) == 0 ) continue;
			int size = gc_allocator_block_bytes(ph, bid);
			if( !size ) continue;
			void *block = gc_allocator_block(ph, bid);

			if( ph->page_kind == MEM_KIND_DYNAMIC ) {
				hl_type *t = *(hl_type**)block;
				if( t ) {
					gc_move_pin_if_cand(&pins, t);
					if( t->kind == HVIRTUAL ) {
						vvirtual *vv = (vvirtual*)block;
						if( vv->value ) {
							gc_move_pin_if_cand(&pins, vv->value);
							if( vv->value->t && vv->value->t->kind == HDYNOBJ ) {
								vdynobj *o = (vdynobj*)vv->value;
								gc_move_pin_if_cand(&pins, o->raw_data);
								gc_move_pin_if_cand(&pins, o->values);
							}
						}
						if( t->virt ) {
							void **vf = hl_vfields(vv);
							for(int f = 0; f < t->virt->nfields; f++)
								gc_move_pin_if_cand(&pins, vf[f]);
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
					gc_move_pin_if_cand(&pins, *words++);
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
					if( tp && tp->evac_cand && INPAGE(p, tp) ) {
						int tbid = gc_allocator_block_holding(tp, (size_t)((unsigned char*)p - tp->base));
						if( tbid >= 0 ) {
							void *tblock = gc_allocator_block(tp, tbid);
							if( p != tblock ) gc_move_set_add(&pins, tblock);
						}
					}
				}
			}
		}
	}

	// ---- Pass 2: evacuate every unpinned, movable live block on candidate pages ----

	int64 moved = 0;
	int64 moved_bytes = 0;
	int64 skipped_pinned = 0;
	gc_allocator_evac_begin();
	int nslots = gc_allocator_evac_slots();
	for(int pid = 0; pid < nslots; pid++) {
		for(gc_pheader *ph = gc_allocator_evac_saved_head(pid); ph; ph = ph->next_page) {
			if( !ph->evac_cand ) continue;
			for(int bid = gc_allocator_first_block(ph); bid < ph->block_count; bid++) {
				if( (ph->bmp[bid >> 3] & (1 << (bid & 7))) == 0 ) continue;
				int size = gc_allocator_block_bytes(ph, bid);
				if( !size ) continue;
				void *old_ptr = gc_allocator_block(ph, bid);
				if( gc_move_set_has(&pins, old_ptr) ) {
					skipped_pinned++;
					continue;
				}
				if( ph->page_kind == MEM_KIND_DYNAMIC ) {
					hl_type *t = *(hl_type**)old_ptr;
					if( !t || t->kind == HVIRTUAL ) {
						skipped_pinned++;
						continue;
					}
				}
				int alloc_sz = size;
				void *new_ptr = gc_allocator_alloc(&alloc_sz, ph->page_kind, ph->owner_class);
				if( !new_ptr ) out_of_memory("gc evacuate");
				memcpy(new_ptr, old_ptr, (size_t)size);
				if( alloc_sz > size )
					memset((unsigned char*)new_ptr + size, 0, (size_t)(alloc_sz - size));
				gc_pheader *dest_p = GC_GET_PAGE(new_ptr);
				int dest_bid = gc_allocator_get_block_id(dest_p, new_ptr);
				dest_p->bmp[dest_bid >> 3] |= (unsigned char)(1 << (dest_bid & 7));
				if( hl_gc_card_table && MEM_HAS_PTR(ph->page_kind) )
					gc_young_note_old(new_ptr, alloc_sz);
				ph->bmp[bid >> 3] &= (unsigned char)~(1 << (bid & 7));
				hl_gc_move_record_relocation(old_ptr, new_ptr);
				gc_fwd_put(&fwd, old_ptr, new_ptr);
				if( stress_all ) {
					if( ph->page_kind == MEM_KIND_DYNAMIC ) {
						*(void**)old_ptr = NULL;
						if( size > (int)sizeof(void*) )
							memset((unsigned char*)old_ptr + sizeof(void*), 0xDF, (size_t)(size - (int)sizeof(void*)));
					} else {
						memset(old_ptr, 0xDF, (size_t)size);
					}
				} else if( ph->page_kind == MEM_KIND_DYNAMIC ) {
					*(void**)old_ptr = NULL;
				}
				moved++;
				moved_bytes += size;
			}
		}
	}
	gc_allocator_evac_end();

	// ---- Pass 3: rewrite all exact roots and precise heap pointer slots ----

	int64 rewritten = 0;
	if( moved > 0 ) {
		for(int i = 0; i < gc_roots_count; i++) {
			void *p = *gc_roots[i];
			if( !p ) continue;
			gc_pheader *tp = GC_GET_PAGE(p);
			if( tp && tp->evac_cand ) {
				void *np = gc_fwd_get(&fwd, p);
				if( np ) {
					*gc_roots[i] = np;
					rewritten++;
				}
			}
		}
		GC_EACH_PAGE(ph) {
			if( !ph->bmp ) continue;
			if( ph->page_kind != MEM_KIND_DYNAMIC ) continue;
			for(int bid = gc_allocator_first_block(ph); bid < ph->block_count; bid++) {
				if( (ph->bmp[bid >> 3] & (1 << (bid & 7))) == 0 ) continue;
				int size = gc_allocator_block_bytes(ph, bid);
				if( !size ) continue;
				void *block = gc_allocator_block(ph, bid);
				hl_type *t = *(hl_type**)block;
				if( t == &hlt_map ) {
					void **mw = (void**)block;
					void *old_cells = mw[1];
					gc_pheader *cp = old_cells ? GC_GET_PAGE(old_cells) : NULL;
					if( cp && cp->evac_cand ) {
						void *new_cells = gc_fwd_get(&fwd, old_cells);
						if( new_cells && mw[2] ) {
							mw[2] = (char*)mw[2] + ((char*)new_cells - (char*)old_cells);
							rewritten++;
						}
					}
				}
				void **words;
				int pos, nwords;
				unsigned int *mark_bits;
				int mode = gc_move_decode_layout(ph, block, size, &words, &pos, &nwords, &mark_bits);
				if( mode != 1 ) continue;
				while( pos < nwords ) {
					if( mark_bits && (mark_bits[pos >> 5] & (1u << (pos & 31))) == 0 ) {
						pos++;
						words++;
						continue;
					}
					void *p = *words;
					if( p ) {
						gc_pheader *tp = GC_GET_PAGE(p);
						if( tp && tp->evac_cand ) {
							void *np = gc_fwd_get(&fwd, p);
							if( np ) {
								*words = np;
								rewritten++;
							}
						}
					}
					words++;
					pos++;
				}
			}
		}
	}

	// Clear evac_cand flags on all pages.
	GC_EACH_PAGE(ph) {
		if( ph->evac_cand ) ph->evac_cand = 0;
	}

	if( stress_all ) {
		gc_move_stress_total_moved += moved;
		gc_move_stress_collections++;
		if( gc_move_stress >= 2 ) {
			fprintf(stderr, "GC-MOVE-STRESS,n=%d,moved=%lld,pinned=%lld,rewritten=%lld\n",
				gc_move_stress_collections, (long long)moved, (long long)skipped_pinned, (long long)rewritten);
			fflush(stderr);
		}
	} else {
		gc_evac_collections++;
		if( gc_evac_mode >= 2 ) {
			double evac_ms = (hl_sys_time() - t_start) * 1000.0;
			fprintf(stderr, "GC-EVAC,n=%d,cand_pages=%d,moved=%lld,moved_bytes=%lld,pinned=%lld,rewritten=%lld,evac_ms=%.2f\n",
				gc_evac_collections, cand_pages, (long long)moved, (long long)moved_bytes,
				(long long)skipped_pinned, (long long)rewritten, evac_ms);
			fflush(stderr);
		}
	}

	gc_fwd_free(&fwd);
	gc_move_set_free(&pins);
}
