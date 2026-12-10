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
