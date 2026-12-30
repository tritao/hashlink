/* Included by gc.c, after the mark. Young collections using sticky marks.
 *
 * HL_GC_YOUNG=1: mark bits are kept from one collection to the next, so a block allocated since the last collection is
 * the one without a mark. A young collection marks from the roots, the stacks and the old blocks on dirty cards, and
 * follows only blocks it newly marks; what stays unmarked is freed as before. Old blocks that died stay until a full
 * collection, which clears the marks first, as every collection did before.
 *
 * HL_GC_YOUNG_AGE=2 retraces first survivors at the next young collection. Only the second survival counts
 * toward old growth. Finalizers promote immediately and a full collection promotes everything it keeps.
 * The log adds GC-YOUNG-AGE,n=N,survivors=B,promoted=B with first survivors and promotions in bytes.
 *
 * The card table (hl_gc_card_table, a byte per 512 bytes) says where old blocks lie: the mark sets the cards of each
 * block it scans, and a full collection clears them all before it marks. The write barrier, compiled code inline, makes a
 * card that holds an old block dirty; a young collection follows the old blocks on the dirty cards of the heap's pages.
 * A young collection must not miss a store: tests/integration/test-gc-cards.sh checks the barrier's coverage.
 *
 * Young collections come where the default collector would collect (HL_GC_MIN_TRIGGER, the mark threshold, or live x
 * the ratio hl_gc_set_live_ratio sets), and cost what is young; HL_GC_YOUNG_TRIGGER=<bytes> sets the allocation between
 * two instead. With no fixed trigger, HL_GC_YOUNG_TARGET_PCT=1..99 requests experimental feedback
 * pacing based on the share of time spent in automatic young pauses. A full collection runs once
 * the bytes that young collections promoted since the last full one pass max(HL_GC_MIN_TRIGGER, live x ratio), the ratio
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

static int gc_young_target_pct;
static double gc_young_resumed;
static int gc_young_verify;
static FILE *gc_young_log;
static int64 gc_young_old_growth;
static int64 gc_young_live_after_full;
static int gc_young_count, gc_young_full_count;
// what the cards gave the last young collection to follow: dirty cards, the old blocks on them and their bytes, and
// the bytes of those over a card
static int64 gc_young_dirty_cards, gc_young_card_blocks, gc_young_card_bytes, gc_young_card_large_bytes;
static int64 gc_young_misses;
// young collections since the last full one, and the seconds they paused the program
static double gc_young_auto_paused;
static int gc_young_auto_collections;
// the bytes the last young collection marked
static int64 gc_young_marked;
// The finalizer blocks allocated since the last collection: the only ones a young collection can find dead.
static void **gc_young_finalizers;
static int gc_young_finalizer_count, gc_young_finalizer_max;
// HL_GC_YOUNG=1 configured them; a policy may still turn them off and on again (gc_young_auto_before_full)
static bool gc_young_static;
// the policy FullOnly: off until another policy, whatever they would cost or HL_GC_YOUNG says
static bool gc_young_forbidden;
// the card table while turned on and off at run time; kept mapped, as compiled code may hold its address
static unsigned char *gc_young_auto_cards;

// The systems whose JIT code may turn young collections on (gc_young_jit_default).
#if (defined(__linux__) || defined(__APPLE__)) && defined(HL_64) && defined(HL_THREADS) && !defined(__ANDROID__) && !defined(HL_GC_LINES) && !defined(HL_GC_LIFETIME)
#	define GC_YOUNG_BUILD 1
#else
#	define GC_YOUNG_BUILD 0
#endif

static int gc_young_card_count( gc_pheader *ph ) {
	return (ph->page_size + (1 << GC_YOUNG_CARD_BITS) - 1) >> GC_YOUNG_CARD_BITS;
}

// The card of `card` (counted from the page's base) of a page: pages are aligned on more than a card.
static unsigned char *gc_young_card( gc_pheader *ph, size_t card ) {
	return hl_gc_card_table + ((((uintptr_t)ph->base >> GC_YOUNG_CARD_BITS) + card) & HL_GC_CARD_MASK);
}

// With delayed promotion, the mark allocation also holds a first-survival bitmap and,
// on pointer pages, one byte per card for the preceding collection's dirty set.
// A finalizer must stay in the generation tracked by its one-shot finalizer list.
static size_t gc_young_history_size( gc_pheader *ph ) {
	if( ph->page_kind == MEM_KIND_FINALIZER ) return 0;
	return ((ph->block_count + 7) >> 3) + (MEM_HAS_PTR(ph->page_kind) ? gc_young_card_count(ph) : 0);
}

static unsigned char *gc_young_survivors( gc_pheader *ph ) {
	return ph->mark_bmp + ((ph->block_count + 7) >> 3);
}

// Clear the first survivors' sticky marks so the ordinary root and card walk must
// prove them live again. Save the pre-mark set in the same scratch space.
static void gc_young_begin_age( void ) {
	GC_EACH_PAGE(ph) {
		if( ph->page_kind == MEM_KIND_FINALIZER || ph->released ) continue;
		unsigned char *age = gc_young_survivors(ph);
		int bytes = (ph->block_count + 7) >> 3;
		if( !gc_allocator_page_allocated(ph) ) {
			if( is_zero(age,bytes) ) continue;
			gc_allocator_revisit_page(ph);
		}
		for(int i=0;i<bytes;i++) {
			unsigned char prior = ph->bmp[i];
			ph->bmp[i] = prior & ~age[i];
			age[i] = prior;
		}
	}
}

// Only blocks absent before this mark are first survivors. The rest keep their
// marks through subsequent young collections, until a full mark.
static int64 gc_young_finish_age( void ) {
	int64 survivors = 0;
	GC_EACH_PAGE(ph) {
		if( !gc_allocator_page_allocated(ph) || ph->page_kind == MEM_KIND_FINALIZER || ph->released ) continue;
		unsigned char *age = gc_young_survivors(ph);
		int bytes = (ph->block_count + 7) >> 3;
		for(int i=0;i<bytes;i++) age[i] = ph->bmp[i] & ~age[i];
		survivors += gc_allocator_marked_bytes(ph,age);
	}
	return survivors;
}

static void gc_young_free_page( gc_pheader *ph ) {
	free(ph->young_revived);
	ph->young_revived = NULL;
	free(ph->young_free);
	ph->young_free = NULL;
}

static void gc_young_open_log( void ) {
	gc_young_log = gc_cards_open(getenv("HL_GC_YOUNG_LOG"));
	if( gc_young_log ) gc_cards_print_process(gc_young_log,"GC-YOUNG-PROCESS");
}

// Only the entries of the heap's addresses are ever written. NULL when the system has no room for it.
static unsigned char *gc_young_map_cards( void ) {
	size_t table = (size_t)HL_GC_CARD_MASK + 1;
#	ifdef HL_WIN
	return (unsigned char*)VirtualAlloc(NULL,table,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
#	else
	void *cards = mmap(NULL,table,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);
	return cards == MAP_FAILED ? NULL : (unsigned char*)cards;
#	endif
}

GC_COLD static void gc_young_init( void ) {
	const char *young = getenv("HL_GC_YOUNG");
	gc_young_delay = false;
	gc_young_static = gc_young_forbidden = false;
	gc_young_enabled = young && strcmp(young,"1") == 0;
	if( !gc_young_enabled ) return;
	if( gc_cards_enabled || gc_measure_level >= 2 )
		hl_fatal("HL_GC_YOUNG uses the write barrier, which HL_GC_CARDS and HL_GC_MEASURE=2 also own");
	const char *age = getenv("HL_GC_YOUNG_AGE");
	gc_young_delay = age && strcmp(age,"2") == 0;
	const char *trigger = getenv("HL_GC_YOUNG_TRIGGER");
	if( trigger && atoll(trigger) > 0 ) gc_young_trigger = atoll(trigger);
	const char *target = getenv("HL_GC_YOUNG_TARGET_PCT");
	if( target && !gc_young_trigger ) {
		char *end;
		long pct = strtol(target,&end,10);
		if( *end == 0 && pct > 0 && pct < 100 ) gc_young_target_pct = (int)pct;
	}
	const char *verify = getenv("HL_GC_YOUNG_VERIFY");
	gc_young_verify = verify ? atoi(verify) : 0;
	gc_young_open_log();
	hl_gc_card_table = gc_young_map_cards();
	if( !hl_gc_card_table ) out_of_memory("card table");
	gc_young_auto_cards = hl_gc_card_table;
	gc_young_static = true;
	hl_gc_write_barrier_active = 1;
}

/* Called by the allocator, under its lock, for each run of free blocks it hands out. With young collections the page is
 * one that changed since the last collection, and the run's marks are cleared: a conservative word can mark a free
 * block, and a block handed out marked would be old at birth, and the stores that fill a new block take no barrier.
 * Free blocks keep such marks until then, which only keeps their page from counting as empty. */
static void gc_young_taken( gc_pheader *ph, int bid, int count ) {
	if( !gc_young_enabled ) return;
	gc_bits_clear(ph->bmp,bid,count);
	if( ph->young_revived ) gc_bits_clear(ph->young_revived,bid,count);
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
		gc_allocator_finalize_block(ph,ptr);
	}
	gc_young_finalizer_count = 0;
}

/* The barrier, on any thread and with no lock: the card of the first byte stored becomes dirty if it holds an old block.
 * A store lies in one block, and a young collection follows the whole of each old block on a dirty card, so one card of
 * the block stored into is enough. Compiled code and hl_gc_record_write do the same inline. */
static void gc_young_record( void *address, size_t bytes ) {
	(void)bytes;
	unsigned char *entry = hl_gc_card_table + (((uintptr_t)address >> GC_YOUNG_CARD_BITS) & HL_GC_CARD_MASK);
	if( *entry == HL_GC_CARD_OLD ) *entry = HL_GC_CARD_DIRTY;
}

// Track stores into every scanned block, including first survivors that can promote at the next mark.
static HL_INLINE void gc_young_note_old( void *block, int size ) {
	uintptr_t first = (uintptr_t)block >> GC_YOUNG_CARD_BITS, last = ((uintptr_t)block + size - 1) >> GC_YOUNG_CARD_BITS;
	for(uintptr_t card=first;card<=last;card++) {
		unsigned char *entry = hl_gc_card_table + (card & HL_GC_CARD_MASK);
		if( !*entry ) *entry = HL_GC_CARD_OLD;
	}
}

// Pushes every marked block that starts on or crosses a dirty card, once, for the mark to follow.
static void gc_young_push_cards( void ) {
	GC_STACK_BEGIN(&global_mark_stack);
	GC_EACH_PAGE(ph) {
		if( !MEM_HAS_PTR(ph->page_kind) ) continue;
		// An old-to-young edge may be unchanged when its target is retraced.
		// Replay each dirty card once, including cards of parents promoted now.
		unsigned char *previous = gc_young_delay ? gc_young_survivors(ph) + ((ph->block_count + 7) >> 3) : NULL;
		int count = gc_young_card_count(ph), pushed = -1;
		// With no sticky marks there is no old source to push. First survivors
		// can still promote during this mark, so save their writes for replay.
		// A page straddling the card table boundary takes the ordinary path.
		unsigned char *first = gc_young_card(ph,0);
		if( previous && (size_t)count <= HL_GC_CARD_MASK + 1 - (size_t)(first - hl_gc_card_table)
			&& is_zero(ph->bmp,(ph->block_count + 7) >> 3) ) {
			memcpy(previous,first,count);
			continue;
		}
		for(int card=0;card<count;card++) {
			unsigned char *entry = gc_young_card(ph,card);
			unsigned char dirty = *entry;
			// clean cards eight at a time, where the page's entries run on
			if( ((uintptr_t)entry & 7) == 0 && card + 8 <= count && entry + 8 <= hl_gc_card_table + HL_GC_CARD_MASK + 1 ) {
				uint64 entries;
				memcpy(&entries,entry,8);
				if( previous ) {
					uint64 saved;
					memcpy(&saved,previous + card,8);
					entries |= saved;
				}
				if( !(entries & 0x0202020202020202ULL) ) {
					card += 7;
					continue;
				}
			}
			if( previous ) {
				dirty |= previous[card];
				previous[card] = *entry;
			}
			if( dirty != HL_GC_CARD_DIRTY ) continue;
			gc_young_dirty_cards++;
			size_t from = (size_t)card << GC_YOUNG_CARD_BITS, to = from + (1 << GC_YOUNG_CARD_BITS);
			if( to > (size_t)ph->page_size ) to = ph->page_size;
			int bid = gc_allocator_block_holding(ph,from);
			if( bid < 0 ) {
				// the card starts in a free run or in the page's header: begin at the first block after it
				bid = gc_allocator_block_index(ph,from);
				if( bid < gc_allocator_first_block(ph) ) bid = gc_allocator_first_block(ph);
			}
			while( bid < ph->block_count && gc_allocator_block_offset(ph,bid) < to ) {
				size_t bytes = (size_t)gc_allocator_block_bytes(ph,bid);
				if( bytes == 0 ) {
					bid++;
					continue;
				}
				if( bid > pushed && (ph->bmp[bid>>3] & (1<<(bid&7))) ) {
					void *block = gc_allocator_block(ph,bid);
					gc_young_card_blocks++;
					gc_young_card_bytes += bytes;
					if( bytes > (1 << GC_YOUNG_CARD_BITS) ) gc_young_card_large_bytes += bytes;
					pushed = bid;
					GC_PUSH_GEN(block,ph);
				}
				bid = gc_allocator_next_block(ph,bid);
			}
		}
	}
	GC_STACK_END();
}

// Each card of the heap's pages that holds a pointer: to `keep` & its entry, a word at a time.
static void gc_young_mask_cards( uint64 keep ) {
	GC_EACH_PAGE(ph) {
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
GC_COLD static void gc_young_code_location( void *code, char *out, int size ) {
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

GC_COLD static void gc_young_report_miss( gc_pheader *ph, int bid ) {
	if( gc_young_missed_count < GC_YOUNG_MISS_TRACE )
		gc_young_missed[gc_young_missed_count++] = gc_allocator_block(ph,bid);
	hl_type *t = ph->page_kind == MEM_KIND_DYNAMIC ? *(hl_type**)(gc_allocator_block(ph,bid)) : NULL;
	char name[128];
	gc_cards_type_name(t,name,sizeof(name));
	FILE *out = gc_young_log ? gc_young_log : stderr;
	// A finalizer block starts with its finalizer, which says what the block is: its image and offset there, for
	// addr2line. The finalizers are static functions, which have no name at run time.
	char finalizer[600] = "";
	if( ph->page_kind == MEM_KIND_FINALIZER )
		gc_young_code_location(*(void**)(gc_allocator_block(ph,bid)),finalizer,sizeof(finalizer));
	fprintf(out,"GC-YOUNG-MISS,collection=%d,page_kind=%d,kind=%d,type=%s,size=%d,finalizer=%s\n",gc_young_count,ph->page_kind,
		t ? (int)t->kind : -1,name,gc_allocator_block_bytes(ph,bid),finalizer);
	fflush(out);
	gc_young_misses++;
}

/* For the first missed blocks, every word of a live block that points at one: the store that wrote it is the one the
 * barrier did not see. `young_marks` are the young collection's marks, by page in gc_pages order. */
static void gc_young_trace_referrers( unsigned char **young_marks ) {
	FILE *out = gc_young_log ? gc_young_log : stderr;
	int i = 0;
	GC_EACH_PAGE_INDEXED(ph,i) {
		if( !MEM_HAS_PTR(ph->page_kind) ) continue;
		for(int bid=gc_allocator_first_block(ph);bid<ph->block_count;bid++) {
			if( !(ph->bmp[bid>>3] & (1<<(bid&7))) || (!gc_allocator_block_bytes(ph,bid)) ) continue;
			void **block = (void**)(gc_allocator_block(ph,bid));
			int words = (gc_allocator_block_bytes(ph,bid)) / HL_WSIZE;
			for(int w=0;w<words;w++) {
				void *v = block[w];
				if( !v ) continue;
				for(int k=0;k<gc_young_missed_count;k++) {
					void *m = gc_young_missed[k];
					gc_pheader *mp = GC_GET_PAGE(m);
					int size = gc_allocator_fast_block_size(mp,m);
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

/* For the check, on each page (young_free): the free blocks, taken before the mark. A conservative word can mark a free
 * block, and a mark then follows its stale words to other free or reused blocks: what only free blocks reach is garbage
 * either way, so the check leaves free blocks out. The free blocks are those on the free list, and on a page not
 * allocated from since the last sweep (its free list not rebuilt yet), also every unmarked block. The blocks the threads'
 * allocation buffers had reserved and not handed out are free too, and on no list: they are noted when the
 * buffers are emptied (gc_young_note_unused), as the world stops or their thread ends, and stay noted until a collection.
 * They are kept on the page, not by its place in the page lists: a full mark that evacuates takes empty pages out of the
 * lists, frees some and adds others. A page added during the mark has none. */
static unsigned char *gc_young_free_bits( gc_pheader *ph ) {
	if( !ph->young_free ) {
		ph->young_free = (unsigned char*)calloc((ph->block_count + 7) >> 3,1);
		if( !ph->young_free ) out_of_memory("young check");
	}
	return ph->young_free;
}

static void gc_young_take_free_bits( void ) {
	GC_EACH_PAGE(ph) gc_allocator_free_bits(ph,gc_young_free_bits(ph));
}

static void gc_young_note_unused_run( gc_pheader *ph, int bid, int count ) {
	gc_bits_set(gc_young_free_bits(ph),bid,count);
}

// Before thread `t`'s buffers are emptied: the world is stopping, or the thread is ending.
static void gc_young_note_unused( hl_thread_info *t ) {
#	ifdef GC_TLAB
	if( (gc_young_enabled || gc_young_auto || gc_young_static) && gc_young_verify ) gc_tlab_each_unused(t,gc_young_note_unused_run);
#	else
	(void)t;
#	endif
}

static void gc_young_drop_free_bits( void ) {
	GC_EACH_PAGE(ph) {
		free(ph->young_free);
		ph->young_free = NULL;
	}
}

/* A mark that a conservative word leads to a free block follows that block's stale words, to blocks freed since and
 * maybe allocated again as young ones; its marks on free blocks are cleared when the blocks are handed out.
 * The revived block is garbage, and stays marked until a full collection finds it unreachable, so it may hold words to
 * young blocks that no barrier recorded, and a later check reaching it through the same stale word would report those.
 * After each mark, the revived blocks are the marked ones that were free before it, or revived already; the check leaves
 * them out as it does free blocks. Only blocks with pointers can lead anywhere. */
static void gc_young_note_revived( void ) {
	GC_EACH_PAGE(ph) {
		if( !MEM_HAS_PTR(ph->page_kind) || !ph->young_free ) continue;
		int bytes = (ph->block_count + 7) >> 3;
		if( !ph->young_revived ) {
			ph->young_revived = (unsigned char*)calloc(bytes,1);
			if( !ph->young_revived ) out_of_memory("young check");
		}
		for(int b=0;b<bytes;b++) ph->young_revived[b] = (ph->young_revived[b] | ph->young_free[b]) & ph->bmp[b];
	}
}

static void gc_young_before_full_mark( void ) {
	if( !gc_young_enabled ) return;
	if( gc_young_verify ) gc_young_take_free_bits();
	// the mark sets the cards of the blocks it finds live again
	gc_young_mask_cards(0);
	if( gc_young_delay ) {
		GC_EACH_PAGE(ph) {
			if( ph->page_kind != MEM_KIND_FINALIZER )
				memset(gc_young_survivors(ph),0,gc_young_history_size(ph));
		}
	}
}

/* After any full mark, the collection's or one a tool asked for: every live block is old and no card is dirty. */
static void gc_young_after_full_mark( void ) {
	if( !gc_young_enabled ) return;
	if( gc_young_verify ) {
		gc_young_note_revived();
		gc_young_drop_free_bits();
	}
	gc_young_clear_cards();
	gc_allocator_pages_settled(); // a full collection flushes and sweeps every page
	gc_young_finalizer_count = 0; // a full collection walks every finalizer block
	gc_young_old_growth = 0;
	gc_young_live_after_full = gc_marked_bytes;
}

// With the young marks made, marks from scratch and reports each block that mark reaches and the young one did not.
static void gc_young_check( void ) {
	int pages = 0, i = 0;
	GC_EACH_PAGE(ph) pages++;
	unsigned char **saved = (unsigned char**)malloc(sizeof(unsigned char*) * (pages ? pages : 1));
	if( !saved ) out_of_memory("young check");
	GC_EACH_PAGE(ph) {
		int bytes = (ph->block_count + 7) >> 3;
		saved[i] = (unsigned char*)malloc(bytes);
		if( !saved[i] ) out_of_memory("young check");
		memcpy(saved[i],ph->bmp,bytes);
		MZERO(ph->bmp,bytes);
		i++;
	}
	// free and revived blocks count as marked, so the mark does not follow them, and are unmarked after
	GC_EACH_PAGE(ph) {
		if( !ph->young_free ) continue;
		for(int b=0;b<(ph->block_count + 7) >> 3;b++) {
			if( ph->young_revived ) ph->young_free[b] |= ph->young_revived[b];
			ph->bmp[b] |= ph->young_free[b];
		}
	}
	int64 marked = gc_marked_bytes;
	gc_mark_from_roots();
	gc_mark_drain();
	GC_EACH_PAGE(ph) {
		if( !ph->young_free ) continue;
		for(int b=0;b<(ph->block_count + 7) >> 3;b++) ph->bmp[b] &= ~ph->young_free[b];
	}
	int64 misses = gc_young_misses;
	gc_young_missed_count = 0;
	i = 0;
	GC_EACH_PAGE(ph) {
		for(int bid=gc_allocator_first_block(ph);bid<ph->block_count;bid++) {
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
	GC_EACH_PAGE(ph) {
		int bytes = (ph->block_count + 7) >> 3;
		for(int b=0;b<bytes;b++) ph->bmp[b] |= saved[i][b];
		free(saved[i]);
		i++;
	}
	free(saved);
	gc_young_note_revived();
	gc_young_drop_free_bits();
	gc_marked_bytes = marked;
	if( gc_young_verify >= 2 && gc_young_misses > misses ) hl_fatal("A young collection left a live block unmarked (GC-YOUNG-MISS)");
}

/* Young collections turned on at run time.
 *
 * Programs may turn them on unless HL_GC_YOUNG is set to something else than auto: those compiled to C on Linux x86-64, those
 * the JIT compiles on Linux and macOS (gc_young_jit_default). Not on Android, where nothing checks the natives of the host's
 * library. C code's stores test for a card table in any case. In JIT code that makes each store longer, which a large program
 * pays in compile time and memory even when they are never turned on, so the process decides once, before the JIT compiles its
 * first function: not with hl --gc-full-only, nor when concurrent marking is on or natives bar them by then. JIT code without
 * it bars them.
 *
 * The write barrier costs every pointer store a little more while young collections are on, and most programs collect
 * too seldom, or keep too little, to win that back. So a process starts with full collections only, and its stores cost
 * what they always did. When four automatic collections in a row (more after each time it did not pay) paused it for at
 * least GC_YOUNG_AUTO_SHARE of the time since the one before, what it keeps is being marked over and over: the next full
 * collection turns young collections on.
 *
 * They are turned on and off only inside a full collection, with the world stopped, before its mark. Turning on, that mark
 * leaves every live block marked, hence old, and gives its card an entry, so no store made before matters. Turning off, it
 * marks from scratch and reads no card. No thread is between a barrier's test and its store then: neither has a safepoint.
 * Compiled code tests hl_gc_write_barrier_active, then hl_gc_card_table, on every store (jit_emit.c, gc_write.h), so code
 * compiled before keeps working.
 *
 * Memory: the bytes promoted since the last full collection count against the allocation the next young one waits for
 * (gc_young_auto_limit), down to the minimum trigger the program set, which is never undercut. A full collection comes once
 * they are over 1/GC_YOUNG_AUTO_GROWTH of the trigger, so the heap outgrows what full collections alone would need by
 * about that much, and after GC_YOUNG_AUTO_CYCLE young ones in any case: old blocks that die, and their finalizers, wait no
 * longer than that. When two or more young collections paused the program for over half as long as the same number of full
 * ones would have, or little is alive, they are turned off again, for longer each time.
 *
 * Never with a native library, or natives of the host program, that do not declare HL_GC_BARRIER_STORES; with concurrent
 * marking; or with a setting that owns the barrier or checks full collections (gc_cm_incompatible).
 *
 * A policy (hl_gc_set_policy) turns them off and on the same way, those of HL_GC_YOUNG=1 too.
 *
 * HL_GC_YOUNG_AUTO_TEST=1 ignores what they cost: on at the first full collection, off and on again every fourth one. It
 * also takes HL_GC_YOUNG_TRIGGER, the allocation between two young collections.
 * The log says GC-YOUNG-AUTO,on=0|1,n=N. */
// The barrier took 6% (compiled ahead of time) to 12% (JIT) of the time of a program that does little but store pointers.
#define GC_YOUNG_AUTO_SHARE 0.10
#define GC_YOUNG_AUTO_CYCLE 8
#define GC_YOUNG_AUTO_GROWTH 8
#define GC_YOUNG_AUTO_LEAST_LIVE (1 << 20)

static bool gc_young_auto_want_on, gc_young_auto_test;
static int gc_young_auto_costly, gc_young_auto_needed, gc_young_auto_fulls;
static double gc_young_auto_resumed;
static double gc_young_auto_full_pause; // the last full collection's
// JIT code marks cards when the program turned young collections on after it was compiled
static bool gc_young_auto_jit;
static bool gc_young_jit_decided;

static void gc_young_auto_allow( void ) {
	gc_young_auto = true;
	const char *test = getenv("HL_GC_YOUNG_AUTO_TEST");
	gc_young_auto_test = test && strcmp(test,"1") == 0;
	const char *trigger = getenv("HL_GC_YOUNG_TRIGGER");
	if( gc_young_auto_test && trigger && atoll(trigger) > 0 ) gc_young_trigger = atoll(trigger);
	const char *verify = getenv("HL_GC_YOUNG_VERIFY");
	gc_young_verify = verify ? atoi(verify) : 0;
	gc_young_open_log();
	gc_young_auto_resumed = hl_sys_time();
}

GC_COLD static void gc_young_auto_init( void ) {
	gc_young_auto = gc_young_auto_on = gc_young_auto_want_on = gc_young_auto_want_off = gc_young_auto_kept = false;
	gc_young_auto_costly = gc_young_auto_fulls = 0;
	gc_young_auto_needed = 4;
	gc_young_auto_jit = gc_young_jit_decided = false;
	if( gc_young_enabled || !hl_gc_satb_enabled() || gc_evac_mode ) return;
	const char *young = getenv("HL_GC_YOUNG");
	gc_young_auto_jit = young && strcmp(young,"auto") == 0;
	if( gc_young_auto_jit ) gc_young_auto_allow();
}

// A program compiled to C starts (hl_module_init_aot).
HL_API void hl_gc_young_compiled_code( void ) {
#	if defined(__linux__) && defined(__x86_64__) && !defined(__ANDROID__) && !defined(HL_GC_LINES) && !defined(HL_GC_LIFETIME)
	const char *young = getenv("HL_GC_YOUNG");
	if( gc_young_auto || gc_young_enabled || !hl_gc_satb_enabled() || gc_evac_mode || (young && *young) ) return;
	gc_young_auto_allow();
#	endif
}

/* Whether the JIT's programs may turn them on without HL_GC_YOUNG=auto: where the collector's tests run JIT code with every
 * young collection checked against a full mark, which they do not on Windows. */
static bool gc_young_jit_default( void ) {
#	if GC_YOUNG_BUILD
	const char *young = getenv("HL_GC_YOUNG");
	return !hl_setup.gc_full_only && !(young && *young) && !gc_cm_enabled && !gc_young_auto_barred;
#	else
	return false;
#	endif
}

// The JIT is about to compile (hl_jit_alloc, on one thread before the module's others): the first time decides for all its code.
HL_API void hl_gc_young_jit_starts( void ) {
	if( gc_young_jit_decided ) return;
	gc_young_jit_decided = true;
	if( gc_young_auto_jit || gc_young_enabled || !hl_gc_satb_enabled() || gc_evac_mode || !gc_young_jit_default() ) return;
	gc_young_auto_jit = true;
	if( !gc_young_auto ) gc_young_auto_allow();
}

HL_API bool hl_gc_young_jit_code( void ) {
	return gc_young_auto_jit;
}

static void gc_young_auto_switch( bool on ) {
	if( on && !gc_young_auto_cards ) {
		gc_young_auto_cards = gc_young_map_cards();
		if( !gc_young_auto_cards ) {
			gc_young_auto = false;
			return;
		}
	}
	gc_young_enabled = on;
	gc_young_auto_on = on && !gc_young_static;
	hl_gc_card_table = on ? gc_young_auto_cards : NULL;
	hl_gc_write_barrier_active = on ? 1 : 0;
	gc_young_finalizer_count = 0; // this full collection walks every finalizer block
	gc_young_old_growth = 0;
	gc_young_budget = 0;
	if( !on ) {
		GC_EACH_PAGE(ph) gc_young_free_page(ph);
	}
	if( gc_young_log ) {
		fprintf(gc_young_log,"GC-YOUNG-AUTO,on=%d,n=%d\n",on ? 1 : 0,gc_young_count + gc_young_full_count);
		fflush(gc_young_log);
	}
}

// Whether the young collections since the last full one left too much of its marking to do, or too little is alive to matter.
static bool gc_young_auto_unprofitable( void ) {
	if( !gc_young_auto_collections ) return false;
	if( gc_young_live_after_full < GC_YOUNG_AUTO_LEAST_LIVE ) return true;
	return gc_young_auto_paused * 2 > gc_young_auto_full_pause * gc_young_auto_collections;
}

// In every full collection, with the world stopped and before its mark.
static void gc_young_auto_before_full( void ) {
	if( gc_young_static ) {
		if( gc_young_enabled == gc_young_forbidden ) gc_young_auto_switch(!gc_young_forbidden);
		if( gc_young_verify && !gc_young_enabled ) gc_young_drop_free_bits();
		return;
	}
	if( !gc_young_auto ) return;
	gc_young_auto_fulls++;
	if( gc_young_auto_test ) {
		gc_young_auto_want_on = true;
		if( gc_young_auto_on && (gc_young_auto_fulls & 3) == 0 ) gc_young_auto_want_off = true;
	}
	if( gc_young_auto_on ) {
		bool unprofitable = !gc_young_auto_test && !gc_young_auto_kept && gc_young_auto_unprofitable();
		if( unprofitable && gc_young_auto_needed < 64 ) gc_young_auto_needed *= 2;
		if( unprofitable || gc_young_auto_want_off || gc_young_auto_barred || gc_young_forbidden ) {
			gc_young_auto_switch(false);
			gc_young_auto_costly = 0;
		}
	} else if( gc_young_auto_want_on && !gc_young_auto_want_off && !gc_young_auto_barred && !gc_cm_enabled && !gc_young_forbidden )
		gc_young_auto_switch(true);
	gc_young_auto_want_on = gc_young_auto_want_off = false;
	gc_young_auto_collections = 0;
	gc_young_auto_paused = 0;
	// blocks the stop noted as reserved are only of use to the check of young collections
	if( gc_young_verify && !gc_young_enabled ) gc_young_drop_free_bits();
}

// After every full collection: whether marking what is alive costs enough to turn young collections on at the next.
static void gc_young_auto_note_full( double started, double ended ) {
	if( !gc_young_auto ) return;
	gc_young_auto_full_pause = ended - started;
	if( !gc_young_auto_on && gc_allocation_triggered ) {
		bool costly = ended - started >= (started - gc_young_auto_resumed) * GC_YOUNG_AUTO_SHARE;
		gc_young_auto_costly = costly ? gc_young_auto_costly + 1 : 0;
		gc_young_auto_want_on = gc_young_auto_costly >= gc_young_auto_needed;
	}
	gc_young_auto_resumed = ended;
}

// The allocation to wait for, of the `limit` a full collection would: what was promoted since the last full one counts.
static int64 gc_young_auto_limit( int64 limit ) {
	int64 left = limit - gc_young_old_growth;
	if( left < limit / 4 ) left = limit / 4;
	int64 least = gc_min_trigger();
	return left < least ? least : left;
}

static bool gc_young_auto_full_due( void ) {
	double trigger = gc_sized_by_live() ? gc_live_trigger() : gc_stats.pages_total_memory * gc_mark_threshold;
	if( trigger < gc_min_trigger() ) trigger = (double)gc_min_trigger();
	if( !gc_young_auto_test && gc_young_auto_collections >= 2 && gc_young_auto_unprofitable() ) return true;
	return gc_young_auto_barred || gc_young_auto_want_off || gc_young_auto_collections >= GC_YOUNG_AUTO_CYCLE
		|| gc_young_old_growth > trigger / GC_YOUNG_AUTO_GROWTH;
}

// A new policy: what earlier collections and policies decided no longer holds.
static void gc_young_policy_reset( bool forbidden ) {
	gc_young_forbidden = forbidden;
	gc_young_auto_kept = gc_young_auto_want_on = gc_young_auto_want_off = false;
	gc_young_auto_costly = 0;
}

// The policy FullOnly, under the global lock and with concurrent marking off: a full collection turns them off.
static void gc_young_turn_off( void ) {
	gc_young_policy_reset(true);
	if( gc_young_enabled ) gc_major();
}

/* The policy AutoYoung, under the global lock and with concurrent marking off: the collections' cost decides again, or
 * HL_GC_YOUNG=1 applies again. Whether this build and HL_GC_YOUNG have young collections at all: a process whose code
 * or natives bar them still follows the policy, which leaves them off. */
static bool gc_young_automatic( void ) {
	gc_young_policy_reset(false);
	if( gc_young_static ) {
		if( !gc_young_enabled ) gc_major();
		return true;
	}
	if( gc_young_auto ) return true;
	const char *young = getenv("HL_GC_YOUNG");
	return GC_YOUNG_BUILD && !gc_evac_mode && !(young && *young);
}

/* The policy KeepYoung, under the global lock: a process that knows its collections are worth taking young, whatever the
 * automatic collections cost, such as a compile server, which keeps its session alive and collects between requests.
 * Young collections are turned on at a full collection made now, and stay on. A full one then comes as with
 * HL_GC_YOUNG=1, once what was promoted passes the trigger. Whether they are on: not where the program's code or settings
 * cannot take them (gc_young_auto), and not with concurrent marking on, which the caller turns off first. */
static bool gc_young_keep( void ) {
	gc_young_forbidden = false;
	if( gc_young_auto && !gc_young_auto_barred && !gc_cm_enabled ) {
		gc_young_auto_kept = true;
		gc_young_auto_want_on = true;
		gc_young_auto_want_off = false;
		gc_major();
	} else if( gc_young_static && !gc_young_enabled )
		gc_major();
	return gc_young_enabled;
}

// hl_gc_set_policy(HL_GC_POLICY_KEEP_YOUNG) that leaves concurrent marking as it is, for code built before policies.
HL_PRIM bool hl_gc_keep_young( void ) {
	gc_global_lock(true);
	bool on = gc_young_keep();
	gc_global_lock(false);
	return on;
}

HL_API void hl_gc_undeclared_natives( void ) {
	// With young collections on, the next collection is full and turns them off. The lock waits for one under way: it
	// may have been chosen young already, and would stop this thread after a store of these natives that no card tells of.
	if( gc_young_auto_barred ) return;
	if( !current_thread ) { // before the program's first thread is registered: nothing is collecting for it
		gc_young_auto_barred = 1;
		return;
	}
	gc_global_lock(true);
	gc_young_auto_barred = 1;
	gc_global_lock(false);
}

// The last young collection's stages: stop, prepare, cards, roots and stacks, drain, finalizers and empty pages.
static double gc_young_stages[6];

GC_COLD static void gc_young_log_line( bool full, double pause ) {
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

// Aim for pause / (pause + mutator time) = target. Use the measured allocation rate
// to convert that time into bytes. Leave room for at least as much garbage as survived,
// and shrink by at most half per sample. The normal trigger remains an upper bound.
static void gc_young_collect( bool automatic ) {
	double started = hl_sys_time();
	int64 allocated = gc_stats.total_allocated - gc_stats.last_mark;
	gc_stats.last_mark = gc_stats.total_allocated;
	gc_stats.last_mark_allocs = gc_stats.allocation_count;
	MZERO(gc_class_allocated,sizeof(gc_class_allocated));
	MZERO(gc_class_allocations,sizeof(gc_class_allocations));
	gc_stop_world(true);
	double stopped = hl_sys_time();
	gc_young_count++;
	// Account for and sweep pages with allocations or first survivors. Capture free bits before clearing marks.
	gc_young_collecting = true;
	if( gc_young_verify ) gc_young_take_free_bits();
	if( gc_young_delay ) gc_young_begin_age();
	int64 marked_before = gc_count_marked_bytes(true);
	gc_allocator_before_young_mark();
	gc_young_dirty_cards = gc_young_card_blocks = gc_young_card_bytes = gc_young_card_large_bytes = 0;
	double prepared = hl_sys_time();
	gc_young_push_cards();
	double carded = hl_sys_time();
	gc_mark_from_roots();
	double rooted = hl_sys_time();
	gc_mark_drain();
	double drained = hl_sys_time();
	gc_young_marked = gc_count_marked_bytes(true) - marked_before;
	int64 survivors = gc_young_delay ? gc_young_finish_age() : 0;
	gc_young_old_growth += gc_young_marked - survivors;
	if( gc_young_verify ) gc_young_check();
	double checked = hl_sys_time();
	gc_young_clear_cards();
	gc_allocator_after_mark();
	gc_young_collecting = false;
	gc_allocator_pages_settled();
	double swept = hl_sys_time();
	gc_stop_world(false);
	double ended = hl_sys_time();
	gc_young_stages[0] = stopped - started;
	gc_young_stages[1] = prepared - stopped;
	gc_young_stages[2] = carded - prepared;
	gc_young_stages[3] = rooted - carded;
	gc_young_stages[4] = drained - rooted;
	gc_young_stages[5] = swept - checked;
	double pause = ended - started - (checked - drained);
	gc_young_auto_collections++;
	gc_young_auto_paused += pause;
	gc_stats.mark_count++;
	gc_stats.mark_duration_ms += pause * 1000.0;
	gc_stats.last_mark_ms = pause * 1000.0;
	if( gc_stats.last_mark_ms > gc_stats.max_mark_ms ) gc_stats.max_mark_ms = gc_stats.last_mark_ms;
	if( automatic && gc_young_target_pct && gc_young_resumed > 0 && started > gc_young_resumed && allocated > 0 ) {
		double rate = allocated / (started - gc_young_resumed);
		double target = rate * pause * (100 - gc_young_target_pct) / gc_young_target_pct;
		if( target < 2.0 * gc_young_marked ) target = 2.0 * gc_young_marked;
		if( target < allocated / 2 ) target = allocated / 2;
		if( target < GC_PAGE_SIZE ) target = GC_PAGE_SIZE;
		gc_young_budget = target >= (double)INT64_MAX ? 0 : (int64)target;
		if( gc_young_log )
			fprintf(gc_young_log,"GC-YOUNG-PACING,allocated=%lld,survived=%lld,mutator_ms=%.4f,limit=%.0f\n",
				(long long)allocated,(long long)gc_young_marked,1000 * (started - gc_young_resumed),hl_gc_trigger_bytes());
	}
	gc_young_resumed = ended;
	if( gc_young_delay && gc_young_log )
		fprintf(gc_young_log,"GC-YOUNG-AGE,n=%d,survivors=%lld,promoted=%lld\n",
			gc_young_count + gc_young_full_count,(long long)survivors,(long long)(gc_young_marked - survivors));
	gc_young_log_line(false,pause);
}

/* The native library that turned young collections off for the rest of the process: one that does not declare, with
 * HL_GC_BARRIER_STORES (gc_write.h), that its stores into collector blocks go through the barrier. A store that skipped
 * it would free a live block at the next young collection; full collections need no barrier. */
static char *gc_young_off_by;

HL_API void hl_gc_native_library( const char *name, bool barrier_stores ) {
	if( barrier_stores ) return;
	hl_gc_undeclared_natives();
	if( !gc_young_enabled && !gc_young_static ) return;
	gc_global_lock(true);
	// recorded while a policy has those of HL_GC_YOUNG=1 off too, which another turns on again
	if( (gc_young_static || (gc_young_enabled && !gc_young_auto_on)) && !gc_young_off_by ) {
		gc_young_off_by = strdup(name);
		gc_young_budget = 0;
		gc_young_trigger = 0; // collect at the default collector's points, as it would
		fprintf(stderr,"HL: young collections are off: the native library %s does not declare that its stores go through the write barrier (HL_GC_BARRIER_STORES)\n",name);
	}
	gc_global_lock(false);
}

// Whether the old blocks kept since the last full collection call for one now.
static bool gc_young_full_due( void ) {
	if( gc_young_auto_on && !gc_young_auto_kept ) return gc_young_auto_full_due();
	if( gc_young_off_by || (gc_young_auto_on && gc_young_auto_barred) ) return true;
	double ratio = gc_live_ratio > 0 ? gc_live_ratio : 0.5;
	int64 limit = (int64)(gc_young_live_after_full * ratio);
	if( limit < gc_min_trigger_bytes ) limit = gc_min_trigger_bytes;
	return gc_young_old_growth > limit;
}
