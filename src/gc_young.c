/* Included by gc.c, after the mark. Collections of the blocks allocated since the last collection, by sticky marks.
 *
 * HL_GC_YOUNG=1: mark bits are kept from one collection to the next, so a block allocated since the last collection is
 * the one without a mark. A young collection marks from the roots, the stacks and the old blocks on dirty cards, and
 * follows only blocks it newly marks; what stays unmarked is freed as before. Old blocks that died stay until a full
 * collection, which clears the marks first, as every collection did before.
 *
 * The card table (hl_gc_card_table, a byte per 512 bytes) says where old blocks lie: the mark sets the cards of each
 * block it scans, and a full collection clears them all before it marks. The write barrier, compiled code inline, makes a
 * card that holds an old block dirty; a young collection follows the old blocks on the dirty cards of the heap's pages.
 * A young collection must not miss a store: tests/integration/test-gc-cards.sh checks the barrier's coverage.
 *
 * Young collections come where the default collector would collect (HL_GC_MIN_TRIGGER, the mark threshold, or live x
 * the ratio hl_gc_set_live_ratio sets), and cost what is young; HL_GC_YOUNG_TRIGGER=<bytes> sets the allocation between
 * two instead. A full collection runs instead once
 * the bytes that young collections kept since the last full one pass max(HL_GC_MIN_TRIGGER, live x ratio), the ratio
 * being the one hl_gc_set_live_ratio sets, or 0.5.
 * HL_GC_YOUNG_VERIFY=1 checks each young collection against a full mark from scratch: a block the full mark reaches
 * that the young one left unmarked would have been freed while live. Each is reported as
 *     GC-YOUNG-MISS,collection=N,page_kind=P,kind=K,type=NAME,size=BYTES
 * and HL_GC_YOUNG_VERIFY=2 makes the first one fatal.
 * HL_GC_YOUNG_LOG=<file> (a %p in it is the process id) writes one line per collection:
 *     GC-YOUNG,n=N,full=0|1,pause_ms=T,marked_bytes=B,old_growth=G,dirty_cards=C,card_blocks=K,card_bytes=B,card_large_bytes=L
 */

#define GC_YOUNG_CARD_BITS HL_GC_CARD_BITS

unsigned char *hl_gc_card_table = NULL;

static int gc_young_verify;
static FILE *gc_young_log;
static int64 gc_young_old_growth;
static int64 gc_young_live_after_full;
static int gc_young_count, gc_young_full_count;
// what the cards gave the last young collection to follow: dirty cards, the old blocks on them and their bytes, and
// the bytes of those over a card
static int64 gc_young_dirty_cards, gc_young_card_blocks, gc_young_card_bytes, gc_young_card_large_bytes;
static int64 gc_young_misses;
// the bytes the last young collection marked
static int64 gc_young_marked;
// The finalizer blocks allocated since the last collection: the only ones a young collection can find dead.
static void **gc_young_finalizers;
static int gc_young_finalizer_count, gc_young_finalizer_max;

static int gc_young_card_count( gc_pheader *ph ) {
	return (ph->page_size + (1 << GC_YOUNG_CARD_BITS) - 1) >> GC_YOUNG_CARD_BITS;
}

// The card of `card` (counted from the page's base) of a page: pages are aligned on more than a card.
static unsigned char *gc_young_card( gc_pheader *ph, size_t card ) {
	return hl_gc_card_table + ((((uintptr_t)ph->base >> GC_YOUNG_CARD_BITS) + card) & HL_GC_CARD_MASK);
}

static void gc_young_free_page( gc_pheader *ph ) {
	free(ph->young_revived);
	ph->young_revived = NULL;
}

static void gc_young_init( void ) {
	const char *young = getenv("HL_GC_YOUNG");
	gc_young_enabled = young && strcmp(young,"1") == 0;
	if( !gc_young_enabled ) return;
	if( gc_incremental_enabled || gc_cards_enabled || gc_measure_level >= 2 )
		hl_fatal("HL_GC_YOUNG uses the write barrier, which HL_GC_INCREMENTAL, HL_GC_CARDS and HL_GC_MEASURE=2 also own");
	const char *trigger = getenv("HL_GC_YOUNG_TRIGGER");
	if( trigger && atoll(trigger) > 0 ) gc_young_trigger = atoll(trigger);
	const char *verify = getenv("HL_GC_YOUNG_VERIFY");
	gc_young_verify = verify ? atoi(verify) : 0;
	gc_young_log = gc_cards_open(getenv("HL_GC_YOUNG_LOG"));
	if( gc_young_log ) gc_cards_print_process(gc_young_log,"GC-YOUNG-PROCESS");
	// only the entries of the heap's addresses are ever written
	size_t table = (size_t)HL_GC_CARD_MASK + 1;
#	ifdef HL_WIN
	hl_gc_card_table = (unsigned char*)VirtualAlloc(NULL,table,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
#	else
	void *cards = mmap(NULL,table,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);
	hl_gc_card_table = cards == MAP_FAILED ? NULL : (unsigned char*)cards;
#	endif
	if( !hl_gc_card_table ) out_of_memory("card table");
	hl_gc_write_barrier_active = 1;
}

/* Called by the allocator, under its lock, for each run of free blocks it hands out. With young collections the page is
 * one that changed since the last collection, and the run's marks are cleared: a conservative word can mark a free
 * block, and a block handed out marked would be old at birth, and the stores that fill a new block take no barrier. A
 * young collection rebuilds only the free lists of the pages that changed, so another page's free blocks keep such
 * marks until they are handed out. */
static void gc_young_taken( gc_pheader *ph, int bid, int count ) {
	if( !gc_young_enabled ) return;
	ph->alloc.allocated = 1;
	for(int b=bid;b<bid+count;b++) {
		ph->bmp[b>>3] &= ~(1<<(b&7));
		if( ph->young_revived ) ph->young_revived[b>>3] &= ~(1<<(b&7));
	}
}

// Called by gc_alloc_var, under the collector's lock.
static void gc_young_add_finalizer( void *block ) {
	if( gc_young_finalizer_count == gc_young_finalizer_max ) {
		int max = gc_young_finalizer_max ? gc_young_finalizer_max * 2 : 256;
		void **grown = (void**)realloc(gc_young_finalizers,sizeof(void*) * max);
		if( !grown ) out_of_memory("finalizer list");
		gc_young_finalizers = grown;
		gc_young_finalizer_max = max;
	}
	gc_young_finalizers[gc_young_finalizer_count++] = block;
}

// As gc_call_finalizers, over the finalizer blocks allocated since the last collection.
static void gc_young_call_finalizers( void ) {
	for(int i=0;i<gc_young_finalizer_count;i++) {
		unsigned char *ptr = (unsigned char*)gc_young_finalizers[i];
		gc_pheader *ph = GC_GET_PAGE(ptr);
		// its page was released since, and the memory may belong to another page now
		if( !ph || !INPAGE(ptr,ph) || ph->page_kind != MEM_KIND_FINALIZER ) continue;
		gc_allocator_page_data *p = &ph->alloc;
		int bid = (int)((ptr - ph->base) / p->block_size);
		if( !p->sizes || !p->sizes[bid] || (ph->bmp[bid>>3] & (1<<(bid&7))) ) continue;
		void *finalizer = *(void**)ptr;
		p->sizes[bid] = 0;
		if( finalizer )
			((void(*)(void *))finalizer)(ptr);
	}
	gc_young_finalizer_count = 0;
}

// The block holding the byte at `offset`, or -1 when no block does.
static int gc_young_block_of( gc_pheader *ph, size_t offset ) {
	gc_allocator_page_data *p = &ph->alloc;
	int bid = p->size_bits ? (int)(offset >> p->size_bits) : (int)(offset / (size_t)p->block_size);
	if( bid < p->first_block || bid >= p->max_blocks ) return -1;
	if( p->sizes ) {
		int start = bid, lowest = bid - 255;
		if( lowest < p->first_block ) lowest = p->first_block;
		while( p->sizes[bid] == 0 ) {
			if( bid == lowest ) return -1;
			bid--;
		}
		if( bid + p->sizes[bid] <= start ) return -1; // a free run between two blocks
	}
	return bid;
}

/* The barrier, on any thread and with no lock: the cards of the bytes stored that hold an old block become dirty.
 * Compiled code marks the card of the first byte only: a young collection follows the whole of each old block on a dirty
 * card, so one card of the block stored into is enough. */
static void gc_young_record( void *address, size_t bytes ) {
	uintptr_t first = (uintptr_t)address >> GC_YOUNG_CARD_BITS, last = ((uintptr_t)address + bytes - 1) >> GC_YOUNG_CARD_BITS;
	for(uintptr_t card=first;card<=last;card++) {
		unsigned char *entry = hl_gc_card_table + (card & HL_GC_CARD_MASK);
		if( *entry == HL_GC_CARD_OLD ) *entry = HL_GC_CARD_DIRTY;
	}
}

// Called by the mark for each block it scans, which is old from now on: its cards hold an old block.
static void gc_young_note_old( void *block, int size ) {
	uintptr_t first = (uintptr_t)block >> GC_YOUNG_CARD_BITS, last = ((uintptr_t)block + size - 1) >> GC_YOUNG_CARD_BITS;
	for(uintptr_t card=first;card<=last;card++) {
		unsigned char *entry = hl_gc_card_table + (card & HL_GC_CARD_MASK);
		if( !*entry ) *entry = HL_GC_CARD_OLD;
	}
}

// Pushes every marked block that starts on or crosses a dirty card, once, for the mark to follow.
static void gc_young_push_cards( void ) {
	GC_STACK_BEGIN(&global_mark_stack);
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) {
			if( !MEM_HAS_PTR(ph->page_kind) ) continue;
			gc_allocator_page_data *p = &ph->alloc;
			int count = gc_young_card_count(ph), pushed = -1;
			for(int card=0;card<count;card++) {
				unsigned char *entry = gc_young_card(ph,card);
				// clean cards eight at a time, where the page's entries run on
				if( ((uintptr_t)entry & 7) == 0 && card + 8 <= count && entry + 8 <= hl_gc_card_table + HL_GC_CARD_MASK + 1 ) {
					uint64 entries;
					memcpy(&entries,entry,8);
					if( !(entries & 0x0202020202020202ULL) ) {
						card += 7;
						continue;
					}
				}
				if( *entry != HL_GC_CARD_DIRTY ) continue;
				gc_young_dirty_cards++;
				size_t from = (size_t)card << GC_YOUNG_CARD_BITS, to = from + (1 << GC_YOUNG_CARD_BITS);
				if( to > (size_t)ph->page_size ) to = ph->page_size;
				int bid = gc_young_block_of(ph,from);
				if( bid < 0 ) {
					// the card starts in a free run or in the page's header: begin at the first block after it
					bid = (int)(from / (size_t)p->block_size);
					if( bid < p->first_block ) bid = p->first_block;
				}
				while( bid < p->max_blocks && (size_t)bid * p->block_size < to ) {
					int units = p->sizes ? p->sizes[bid] : 1;
					if( units == 0 ) {
						bid++;
						continue;
					}
					if( bid > pushed && (ph->bmp[bid>>3] & (1<<(bid&7))) ) {
						void *block = ph->base + (size_t)bid * p->block_size;
						size_t bytes = (size_t)units * p->block_size;
						gc_young_card_blocks++;
						gc_young_card_bytes += bytes;
						if( bytes > (1 << GC_YOUNG_CARD_BITS) ) gc_young_card_large_bytes += bytes;
						pushed = bid;
						GC_PUSH_GEN(block,ph);
					}
					bid += units;
				}
			}
		}
	GC_STACK_END();
}

// Each card of the heap's pages that holds a pointer: to `keep` & its entry, a word at a time.
static void gc_young_mask_cards( uint64 keep ) {
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) {
			if( !MEM_HAS_PTR(ph->page_kind) ) continue;
			size_t count = gc_young_card_count(ph), first = gc_young_card(ph,0) - hl_gc_card_table;
			for(size_t card=0;card<count;) {
				unsigned char *entry = hl_gc_card_table + ((first + card) & HL_GC_CARD_MASK);
				if( ((uintptr_t)entry & 7) == 0 && card + 8 <= count && entry + 8 <= hl_gc_card_table + HL_GC_CARD_MASK + 1 ) {
					uint64 entries;
					memcpy(&entries,entry,8);
					entries &= keep;
					memcpy(entry,&entries,8);
					card += 8;
				} else {
					*entry &= (unsigned char)keep;
					card++;
				}
			}
		}
}

// After a young collection: the dirty cards still hold their old blocks.
static void gc_young_clear_cards( void ) {
	gc_young_mask_cards(0x0101010101010101ULL);
}

// The image holding `code` and the offset into its file, from /proc/self/maps.
static void gc_young_code_location( void *code, char *out, int size ) {
#	ifdef __linux__
	FILE *f = fopen("/proc/self/maps","r");
	if( !f ) return;
	char line[700];
	uintptr_t address = (uintptr_t)code;
	while( fgets(line,sizeof(line),f) ) {
		unsigned long start, end, offset;
		char path[600] = "";
		if( sscanf(line,"%lx-%lx %*s %lx %*s %*s %599s",&start,&end,&offset,path) < 3 ) continue;
		if( address < start || address >= end ) continue;
		snprintf(out,size,"%s+0x%lx",path,(unsigned long)(address - start + offset));
		break;
	}
	fclose(f);
#	else
	snprintf(out,size,"%p",code);
#	endif
}

#define GC_YOUNG_MISS_TRACE 16
static void *gc_young_missed[GC_YOUNG_MISS_TRACE];
static int gc_young_missed_count;

static void gc_young_report_miss( gc_pheader *ph, int bid ) {
	if( gc_young_missed_count < GC_YOUNG_MISS_TRACE )
		gc_young_missed[gc_young_missed_count++] = ph->base + (size_t)bid * ph->alloc.block_size;
	gc_allocator_page_data *p = &ph->alloc;
	hl_type *t = ph->page_kind == MEM_KIND_DYNAMIC ? *(hl_type**)(ph->base + (size_t)bid * p->block_size) : NULL;
	char name[128];
	gc_cards_type_name(t,name,sizeof(name));
	FILE *out = gc_young_log ? gc_young_log : stderr;
	// A finalizer block starts with its finalizer, which says what the block is: its image and offset there, for
	// addr2line. The finalizers are static functions, which have no name at run time.
	char finalizer[600] = "";
	if( ph->page_kind == MEM_KIND_FINALIZER )
		gc_young_code_location(*(void**)(ph->base + (size_t)bid * p->block_size),finalizer,sizeof(finalizer));
	fprintf(out,"GC-YOUNG-MISS,collection=%d,page_kind=%d,kind=%d,type=%s,size=%d,finalizer=%s\n",gc_young_count,ph->page_kind,
		t ? (int)t->kind : -1,name,p->sizes ? p->sizes[bid] * p->block_size : p->block_size,finalizer);
	fflush(out);
	gc_young_misses++;
}

/* For the first missed blocks, every word of a live block that points at one: the store that wrote it is the one the
 * barrier did not see. `young_marks` are the young collection's marks, by page in gc_pages order. */
static void gc_young_trace_referrers( unsigned char **young_marks ) {
	FILE *out = gc_young_log ? gc_young_log : stderr;
	int i = 0;
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page,i++) {
			if( !MEM_HAS_PTR(ph->page_kind) ) continue;
			gc_allocator_page_data *p = &ph->alloc;
			for(int bid=p->first_block;bid<p->max_blocks;bid++) {
				if( !(ph->bmp[bid>>3] & (1<<(bid&7))) || (p->sizes && !p->sizes[bid]) ) continue;
				void **block = (void**)(ph->base + (size_t)bid * p->block_size);
				int words = (p->sizes ? p->sizes[bid] * p->block_size : p->block_size) / HL_WSIZE;
				for(int w=0;w<words;w++) {
					void *v = block[w];
					if( !v ) continue;
					for(int k=0;k<gc_young_missed_count;k++) {
						void *m = gc_young_missed[k];
						gc_pheader *mp = GC_GET_PAGE(m);
						int size = mp->alloc.sizes ? mp->alloc.sizes[((unsigned char*)m - mp->base) / mp->alloc.block_size] * mp->alloc.block_size : mp->alloc.block_size;
						if( (unsigned char*)v < (unsigned char*)m || (unsigned char*)v >= (unsigned char*)m + size ) continue;
						hl_type *t = ph->page_kind == MEM_KIND_DYNAMIC ? (hl_type*)block[0] : NULL;
						char name[128];
						gc_cards_type_name(t,name,sizeof(name));
						bool old = (young_marks[i][bid>>3] & (1<<(bid&7))) != 0;
						size_t card = ((size_t)((unsigned char*)(block + w) - ph->base)) >> GC_YOUNG_CARD_BITS;
						fprintf(out,"GC-YOUNG-REFERRER,collection=%d,missed=%d,page_kind=%d,kind=%d,type=%s,word=%d,size=%d,old=%d,card_dirty=%d\n",
							gc_young_count,k,ph->page_kind,t ? (int)t->kind : -1,name,w,words * HL_WSIZE,old ? 1 : 0,
							*gc_young_card(ph,card) ? 1 : 0);
					}
				}
			}
		}
	fflush(out);
}

/* For the check, per page in gc_pages order: the free blocks, taken before the young mark. A conservative word can mark a
 * free block, and a mark then follows its stale words to other free or reused blocks: what only free blocks reach is
 * garbage either way, so the check leaves free blocks out. The free blocks are those on the free list, and on a page not
 * allocated from since the last sweep (its free list not rebuilt yet), also every unmarked block. */
static unsigned char **gc_young_free_maps( void ) {
	int pages = 0, i = 0;
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) pages++;
	unsigned char **maps = (unsigned char**)malloc(sizeof(unsigned char*) * (pages ? pages : 1));
	if( !maps ) out_of_memory("young check");
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) {
			gc_freelist *fl = &ph->alloc.free;
			maps[i] = (unsigned char*)calloc((ph->alloc.max_blocks + 7) >> 3,1);
			if( !maps[i] ) out_of_memory("young check");
			for(int k=fl->current;k<fl->count;k++) {
				gc_fl *run = GET_FL(fl,k);
				for(int b=run->pos;b<run->pos+run->count;b++) maps[i][b>>3] |= 1<<(b&7);
			}
			if( ph->alloc.need_flush ) {
				int bytes = (ph->alloc.max_blocks + 7) >> 3;
				for(int b=0;b<bytes;b++) maps[i][b] |= ~ph->bmp[b];
				// no bit past the last block, which nothing would clear
				if( ph->alloc.max_blocks & 7 ) maps[i][bytes - 1] &= (1 << (ph->alloc.max_blocks & 7)) - 1;
			}
			i++;
		}
	return maps;
}

static void gc_young_free_maps_release( unsigned char **maps ) {
	int i = 0;
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) free(maps[i++]);
	free(maps);
}

/* A mark that a conservative word leads to a free block follows that block's stale words, to blocks freed since and
 * maybe allocated again as young ones; its marks on free blocks are cleared again when the page's free list is rebuilt.
 * The revived block is garbage, and stays marked until a full collection finds it unreachable, so it may hold words to
 * young blocks that no barrier recorded, and a later check reaching it through the same stale word would report those.
 * After each mark, the revived blocks are the marked ones that were free before it, or revived already; the check leaves
 * them out as it does free blocks. Only blocks with pointers can lead anywhere. */
static void gc_young_note_revived( unsigned char **free_maps ) {
	int i = 0;
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page,i++) {
			if( !MEM_HAS_PTR(ph->page_kind) ) continue;
			int bytes = (ph->alloc.max_blocks + 7) >> 3;
			if( !ph->young_revived ) {
				ph->young_revived = (unsigned char*)calloc(bytes,1);
				if( !ph->young_revived ) out_of_memory("young check");
			}
			for(int b=0;b<bytes;b++) ph->young_revived[b] = (ph->young_revived[b] | free_maps[i][b]) & ph->bmp[b];
		}
}

// The free blocks before a full mark, for gc_young_after_full_mark.
static unsigned char **gc_young_full_free_maps;

static void gc_young_before_full_mark( void ) {
	if( !gc_young_enabled ) return;
	if( gc_young_verify ) gc_young_full_free_maps = gc_young_free_maps();
	// the mark sets the cards of the blocks it finds live again
	gc_young_mask_cards(0);
}

// Once a collection is done with the pages: none has been allocated from since.
static void gc_young_pages_settled( void ) {
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) ph->alloc.allocated = 0;
}

/* After any full mark, the collection's or one a tool asked for: every live block is old and no card is dirty. */
static void gc_young_after_full_mark( void ) {
	if( !gc_young_enabled ) return;
	if( gc_young_full_free_maps ) {
		gc_young_note_revived(gc_young_full_free_maps);
		gc_young_free_maps_release(gc_young_full_free_maps);
		gc_young_full_free_maps = NULL;
	}
	gc_young_clear_cards();
	gc_young_pages_settled(); // a full collection flushes and sweeps every page
	gc_young_finalizer_count = 0; // a full collection walks every finalizer block
	gc_young_old_growth = 0;
	gc_young_live_after_full = gc_marked_bytes;
}

// With the young marks made, marks from scratch and reports each block that mark reaches and the young one did not.
static void gc_young_check( unsigned char **free_maps ) {
	int pages = 0, pid, i = 0;
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) pages++;
	unsigned char **saved = (unsigned char**)malloc(sizeof(unsigned char*) * (pages ? pages : 1));
	if( !saved ) out_of_memory("young check");
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) {
			int bytes = (ph->alloc.max_blocks + 7) >> 3;
			saved[i] = (unsigned char*)malloc(bytes);
			if( !saved[i] ) out_of_memory("young check");
			memcpy(saved[i],ph->bmp,bytes);
			MZERO(ph->bmp,bytes);
			i++;
		}
	// free and revived blocks count as marked, so the mark does not follow them, and are unmarked after
	i = 0;
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page,i++)
			for(int b=0;b<(ph->alloc.max_blocks + 7) >> 3;b++) {
				if( ph->young_revived ) free_maps[i][b] |= ph->young_revived[b];
				ph->bmp[b] |= free_maps[i][b];
			}
	int64 marked = gc_marked_bytes;
	gc_mark_from_roots();
	gc_mark_drain();
	i = 0;
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page,i++)
			for(int b=0;b<(ph->alloc.max_blocks + 7) >> 3;b++) ph->bmp[b] &= ~free_maps[i][b];
	int64 misses = gc_young_misses;
	gc_young_missed_count = 0;
	i = 0;
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) {
			gc_allocator_page_data *p = &ph->alloc;
			for(int bid=p->first_block;bid<p->max_blocks;bid++) {
				unsigned char bit = 1 << (bid&7);
				if( (ph->bmp[bid>>3] & bit) && !(saved[i][bid>>3] & bit) ) gc_young_report_miss(ph,bid);
			}
			i++;
		}
	if( gc_young_missed_count ) gc_young_trace_referrers(saved);
	// The young marks stay, with the blocks the full mark adds: the sweep frees nothing live, so each miss reported later
	// has a cause of its own, not a block freed here and allocated again. Dead old blocks wait for a full collection,
	// which runs their finalizers.
	i = 0;
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) {
			int bytes = (ph->alloc.max_blocks + 7) >> 3;
			for(int b=0;b<bytes;b++) ph->bmp[b] |= saved[i][b];
			free(saved[i]);
			i++;
		}
	free(saved);
	gc_young_note_revived(free_maps);
	gc_young_free_maps_release(free_maps);
	gc_marked_bytes = marked;
	if( gc_young_verify >= 2 && gc_young_misses > misses ) hl_fatal("A young collection left a live block unmarked (GC-YOUNG-MISS)");
}

// The last young collection's stages: stop, prepare, cards, roots and stacks, drain, finalizers and empty pages.
static double gc_young_stages[6];

static void gc_young_log_line( bool full, double pause ) {
	if( !gc_young_log ) return;
	if( !full )
		fprintf(gc_young_log,"GC-YOUNG-STAGES,n=%d,stop_ms=%.4f,prepare_ms=%.4f,cards_ms=%.4f,roots_ms=%.4f,drain_ms=%.4f,sweep_ms=%.4f\n",
			gc_young_count + gc_young_full_count,gc_young_stages[0] * 1000,gc_young_stages[1] * 1000,gc_young_stages[2] * 1000,
			gc_young_stages[3] * 1000,gc_young_stages[4] * 1000,gc_young_stages[5] * 1000);
	fprintf(gc_young_log,"GC-YOUNG,n=%d,full=%d,pause_ms=%.4f,marked_bytes=%lld,old_growth=%lld,live_after_full=%lld,dirty_cards=%lld,card_blocks=%lld,card_bytes=%lld,card_large_bytes=%lld\n",
		gc_young_count + gc_young_full_count,full ? 1 : 0,pause * 1000,(long long)(full ? gc_marked_bytes : gc_young_marked),(long long)gc_young_old_growth,
		(long long)gc_young_live_after_full,(long long)gc_young_dirty_cards,(long long)gc_young_card_blocks,
		(long long)gc_young_card_bytes,(long long)gc_young_card_large_bytes);
	fflush(gc_young_log);
}

static void gc_young_collect( void ) {
	double started = hl_sys_time();
	gc_stats.last_mark = gc_stats.total_allocated;
	gc_stats.last_mark_allocs = gc_stats.allocation_count;
	MZERO(gc_class_allocated,sizeof(gc_class_allocated));
	MZERO(gc_class_allocations,sizeof(gc_class_allocations));
	gc_stop_world(true);
	double stopped = hl_sys_time();
	gc_young_count++;
	// Only the pages allocated from since the last collection hold young blocks, and only they can change: the rest is
	// counted, flushed and swept as it was.
	gc_young_collecting = true;
	int64 marked_before = gc_count_marked_bytes(true);
	unsigned char **free_maps = gc_young_verify ? gc_young_free_maps() : NULL;
	// as gc_allocator_before_mark, without clearing the marks
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++) {
		gc_free_pages[pid] = gc_pages[pid];
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page)
			if( ph->alloc.allocated ) ph->alloc.need_flush = true;
	}
	gc_young_dirty_cards = gc_young_card_blocks = gc_young_card_bytes = gc_young_card_large_bytes = 0;
	double prepared = hl_sys_time();
	gc_young_push_cards();
	double carded = hl_sys_time();
	gc_mark_from_roots();
	double rooted = hl_sys_time();
	gc_mark_drain();
	double drained = hl_sys_time();
	gc_young_marked = gc_count_marked_bytes(true) - marked_before;
	gc_young_old_growth += gc_young_marked;
	if( free_maps ) gc_young_check(free_maps);
	double checked = hl_sys_time();
	gc_young_clear_cards();
	gc_allocator_after_mark();
	gc_young_collecting = false;
	gc_young_pages_settled();
	double swept = hl_sys_time();
	gc_stop_world(false);
	double ended = hl_sys_time();
	gc_young_stages[0] = stopped - started;
	gc_young_stages[1] = prepared - stopped;
	gc_young_stages[2] = carded - prepared;
	gc_young_stages[3] = rooted - carded;
	gc_young_stages[4] = drained - rooted;
	gc_young_stages[5] = swept - checked;
	gc_young_log_line(false,ended - started - (checked - drained));
}

// Whether the old blocks kept since the last full collection call for one now.
static bool gc_young_full_due( void ) {
	double ratio = gc_live_ratio > 0 ? gc_live_ratio : 0.5;
	int64 limit = (int64)(gc_young_live_after_full * ratio);
	if( limit < gc_min_trigger_bytes ) limit = gc_min_trigger_bytes;
	return gc_young_old_growth > limit;
}
