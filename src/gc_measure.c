/* Included by gc.c. Measurements of what a major collection finds, for deciding collector changes; nothing here
 * changes what is collected.
 *
 * HL_GC_MEASURE=1 writes one `GC-MEASURE,key=value,...` line per major collection, to the file HL_GC_MEASURE_FILE
 * names (a %p in it is the process id) or to stderr:
 *   - the pause by stage (stop, prepare, roots, mark, finalizers, empty pages, of which memory release, resume)
 *     and the lazy free-list rebuilds since the last line;
 *   - the blocks that were allocated since the last collection and survive this one (young), against the rest (old);
 *   - the live bytes by how a mark scans them: by a layout, word by word (raw, array, closure, other), or not at all;
 *   - the live blocks a pointer without a layout reaches (a moving collector would have to pin them), by source, and
 *     for each source the blocks only it reaches;
 *   - a histogram of pages by the tenth of their space that is live.
 * HL_GC_MEASURE=2 also turns the write barrier on for the whole run and counts stores: single slots and ranges, those
 * into a block that was live at the last collection, the pages they dirty, and the bytes of old blocks a collection
 * of the young blocks alone would scan again, by page and by 512-byte card. It slows the program and excludes the
 * incremental collector.
 *
 * The walk that gathers this runs inside the pause, after the mark, and its time is reported apart (measure_ms), not
 * in the stages. A line describes the incremental collector's cycles in no way: they do not come through gc_major.
 */

#ifndef HL_WIN
#	include <unistd.h>
#endif

/* The atomics the measurements and cards use: GCC's builtins, or the MSVC intrinsics gc.c's own use. */
#if defined(__GNUC__)
#	define gc_measure_add(p,v)		__atomic_add_fetch(p,v,__ATOMIC_RELAXED)
#	define gc_measure_take(p)		__atomic_exchange_n(p,0,__ATOMIC_RELAXED)
#	define gc_measure_set(p,v)		__atomic_store_n(p,v,__ATOMIC_RELAXED)
#	define gc_measure_or(p,v)		__atomic_fetch_or(p,v,__ATOMIC_RELAXED)
#	define gc_measure_load(p)		__atomic_load_n(p,__ATOMIC_ACQUIRE)
#else
#	define gc_measure_add(p,v)		InterlockedExchangeAdd64((volatile LONG64*)(p),(LONG64)(v))
#	define gc_measure_take(p)		InterlockedExchange64((volatile LONG64*)(p),0)
#	define gc_measure_set(p,v)		InterlockedExchange((volatile LONG*)(p),(LONG)(v))
#	define gc_measure_or(p,v)		InterlockedOr8((volatile char*)(p),(char)(v))
#	define gc_measure_load(p)		(*(void * volatile *)(p))
#endif

#define GC_MEASURE_STACK		1
#define GC_MEASURE_PINNED		2
#define GC_MEASURE_ROOT			4
#define GC_MEASURE_RAW			8
#define GC_MEASURE_ARRAY		16
#define GC_MEASURE_FUN			32
#define GC_MEASURE_DYN			64
#define GC_MEASURE_SOURCES		7
#define GC_MEASURE_CARD_BITS	9

typedef struct {
	// the marks of the last collection: bmp itself changes between two collections
	unsigned char *prev;
	int prev_blocks;
	// which sources reach each block, for this collection
	unsigned char *src;
	int src_blocks;
	// cards with a store into an old block, and cards with any store
	unsigned char *cards;
	unsigned char *cards_any;
	int cards_bytes;
	unsigned int dirty_any;
	unsigned int dirty_old;
} gc_measure_page;

static FILE *gc_measure_out;

static struct {
	int64 single, range, range_bytes, outside, old_target, young_target;
} gc_measure_stores;

static const char *gc_measure_source_names[GC_MEASURE_SOURCES] = { "stack", "pinned", "root", "raw", "array", "fun", "dyn" };

static double gc_measure_now( void ) {
	return gc_measure_level ? hl_sys_time() : 0;
}

static void gc_measure_init( void ) {
	const char *level = getenv("HL_GC_MEASURE");
	gc_measure_level = level ? atoi(level) : 0;
	if( gc_measure_level <= 0 ) {
		gc_measure_level = 0;
		return;
	}
	// A %p in the name becomes the process id, so each process of a run that starts several writes its own file.
	const char *path = getenv("HL_GC_MEASURE_FILE");
	const char *pid = path ? strstr(path,"%p") : NULL;
	if( pid && strlen(path) < 900 ) {
		char name[1024];
#		ifdef HL_WIN
		int id = (int)GetCurrentProcessId();
#		else
		int id = (int)getpid();
#		endif
		snprintf(name,sizeof(name),"%.*s%d%s",(int)(pid - path),path,id,pid + 2);
		gc_measure_out = fopen(name,"w");
	} else
		gc_measure_out = path && *path ? fopen(path,"w") : NULL;
	if( !gc_measure_out ) gc_measure_out = stderr;
	if( gc_measure_level >= 2 ) {
		if( gc_incremental_enabled ) hl_fatal("HL_GC_MEASURE=2 counts stores through the write barrier, which HL_GC_INCREMENTAL owns");
#		ifdef GC_INCREMENTAL_SOFTWARE
		gc_measure_set(&hl_gc_write_barrier_active,1);
#		else
		gc_measure_level = 1;
#		endif
	}
}

static void gc_measure_free_page( gc_pheader *ph ) {
	gc_measure_page *m = (gc_measure_page*)ph->measure;
	if( !m ) return;
	free(m->prev);
	free(m->src);
	free(m->cards);
	free(m->cards_any);
	free(m);
	ph->measure = NULL;
}

static int gc_measure_block_size( gc_pheader *ph, int bid ) {
	gc_allocator_page_data *p = &ph->alloc;
	return p->sizes ? p->sizes[bid] * p->block_size : p->block_size;
}

#ifdef GC_INCREMENTAL_SOFTWARE
/* Called by the write barrier, on any thread and with no lock. The page's measure data is only made or freed with the
 * world stopped; the counters are approximate where threads race on a variable block's size. */
static void gc_measure_store( void *address, size_t bytes ) {
	if( bytes <= sizeof(void*) )
		gc_measure_add(&gc_measure_stores.single,1);
	else {
		gc_measure_add(&gc_measure_stores.range,1);
		gc_measure_add(&gc_measure_stores.range_bytes,(int64)bytes);
	}
	gc_pheader **level = gc_measure_load(&GC_GET_LEVEL1(address));
	gc_pheader *ph = gc_measure_load(&level[(gc_hash(address)>>GC_MASK_BITS)&GC_LEVEL1_MASK]);
	if( !ph || !INPAGE(address,ph) || !MEM_HAS_PTR(ph->page_kind) ) {
		gc_measure_add(&gc_measure_stores.outside,1);
		return;
	}
	gc_measure_page *m = (gc_measure_page*)ph->measure;
	bool old = false;
	if( m ) {
		gc_allocator_page_data *p = &ph->alloc;
		int offset = (int)((unsigned char*)address - ph->base);
		int bid = offset / p->block_size;
		if( p->sizes )
			while( bid > p->first_block && p->sizes[bid] == 0 ) bid--;
		old = m->prev && bid < m->prev_blocks && (m->prev[bid>>3] & (1<<(bid&7))) != 0;
		if( !m->dirty_any ) gc_measure_set(&m->dirty_any,1);
		if( old && !m->dirty_old ) gc_measure_set(&m->dirty_old,1);
		int64 last = (int64)offset + (int64)bytes - 1;
		if( last >= ph->page_size ) last = ph->page_size - 1;
		for(int card = offset >> GC_MEASURE_CARD_BITS; card <= (int)(last >> GC_MEASURE_CARD_BITS); card++) {
			if( (card >> 3) >= m->cards_bytes ) break;
			unsigned char bit = (unsigned char)(1<<(card&7));
			if( (m->cards_any[card>>3] & bit) == 0 ) gc_measure_or(&m->cards_any[card>>3],bit);
			if( old && (m->cards[card>>3] & bit) == 0 ) gc_measure_or(&m->cards[card>>3],bit);
		}
	}
	gc_measure_add(old ? &gc_measure_stores.old_target : &gc_measure_stores.young_target,1);
}
#endif

typedef struct {
	int64 live_blocks, live_bytes;
	int64 young_blocks, young_bytes;
	int64 old_before_blocks, old_before_bytes;
	// live bytes by how the mark scans them
	int64 layout_bytes, noptr_bytes, scan_bytes[GC_MEASURE_SOURCES];
	int64 dyn_kind_blocks[32], dyn_kind_bytes[32];
	int64 pinned_blocks, pinned_bytes;
	// reached from a stack or a pinned list: no layout removes these
	int64 pinned_fixed_blocks, pinned_fixed_bytes;
	int64 has_blocks[GC_MEASURE_SOURCES], has_bytes[GC_MEASURE_SOURCES];
	int64 only_blocks[GC_MEASURE_SOURCES], only_bytes[GC_MEASURE_SOURCES];
	int64 hist_pages[11], hist_bytes[11];
	int64 pages, page_bytes;
	int64 dirty_any_pages, dirty_old_pages, dirty_cards;
	int64 rescan_any_bytes, rescan_old_bytes, rescan_card_bytes, rescan_card_any_bytes, dirty_cards_any;
	int64 stack_bytes;
} gc_measure_totals;

static void gc_measure_reach( void *p, int source, bool interior ) {
	gc_pheader *page = GC_GET_PAGE(p);
	if( !page || !INPAGE(p,page) ) return;
	int bid;
#	ifdef GC_INTERIOR_POINTERS
	if( interior )
		bid = gc_allocator_get_block_interior(page,&p);
	else
#	endif
		bid = gc_allocator_get_block_id(page,p);
	if( bid < 0 || (page->bmp[bid>>3] & (1<<(bid&7))) == 0 ) return;
	gc_measure_page *m = (gc_measure_page*)page->measure;
	if( bid < m->src_blocks ) m->src[bid] |= (unsigned char)source;
}

ASAN_DISABLE
static void gc_measure_reach_range( void *start, void *end, int source, gc_measure_totals *t ) {
	void **cur = (void**)start;
	while( (char*)cur + sizeof(void*) <= (char*)end )
		gc_measure_reach(*cur++,source,true);
	if( (char*)end > (char*)start ) t->stack_bytes += (char*)end - (char*)start;
}

static void gc_measure_prepare_page( gc_pheader *ph ) {
	gc_measure_page *m = (gc_measure_page*)ph->measure;
	int blocks = ph->alloc.max_blocks;
	if( !m ) {
		m = (gc_measure_page*)calloc(1,sizeof(gc_measure_page));
		if( !m ) out_of_memory("measure");
		ph->measure = m;
	}
	if( m->src_blocks != blocks ) {
		free(m->src);
		m->src = (unsigned char*)malloc(blocks);
		if( !m->src ) out_of_memory("measure");
		m->src_blocks = blocks;
	}
	memset(m->src,0,blocks);
}

// How the mark scans a live block: -1 by a layout, -2 not at all, or the index of the source its words count as.
static int gc_measure_scan_kind( gc_pheader *ph, void *block, int *dyn_kind ) {
	*dyn_kind = -1;
	if( !MEM_HAS_PTR(ph->page_kind) ) return -2;
	if( ph->page_kind != MEM_KIND_DYNAMIC ) return 3;
	hl_type *t = *(hl_type**)block;
	if( !t ) return -2;
	if( t->mark_bits && t->kind != HFUN ) return -1;
	if( t->kind == HFUN ) return 5;
	if( t->kind == HARRAY ) return 4;
	*dyn_kind = ((unsigned)t->kind) < 32 ? (int)t->kind : 31;
	return 6;
}

static void gc_measure_page_reach( gc_pheader *ph, gc_measure_totals *t ) {
	gc_allocator_page_data *p = &ph->alloc;
	for(int bid=p->first_block;bid<p->max_blocks;bid++) {
		if( (ph->bmp[bid>>3] & (1<<(bid&7))) == 0 ) continue;
		if( p->sizes && !p->sizes[bid] ) continue;
		int size = gc_measure_block_size(ph,bid);
		void **block = (void**)(ph->base + bid * p->block_size);
		int dyn_kind;
		int kind = gc_measure_scan_kind(ph,block,&dyn_kind);
		if( kind == -2 ) {
			t->noptr_bytes += size;
			continue;
		}
		if( kind == -1 ) {
			t->layout_bytes += size;
			continue;
		}
		t->scan_bytes[kind] += size;
		if( dyn_kind >= 0 ) {
			t->dyn_kind_blocks[dyn_kind]++;
			t->dyn_kind_bytes[dyn_kind] += size;
		}
		int words = size / HL_WSIZE;
		for(int i=0;i<words;i++) {
			void *v = block[i];
			if( v ) gc_measure_reach(v,1<<kind,false);
		}
	}
}

static void gc_measure_page_tally( gc_pheader *ph, gc_measure_totals *t ) {
	gc_allocator_page_data *p = &ph->alloc;
	gc_measure_page *m = (gc_measure_page*)ph->measure;
	int64 live = 0, old_bytes = 0;
	for(int bid=p->first_block;bid<p->max_blocks;bid++) {
		bool was = m->prev && bid < m->prev_blocks && (m->prev[bid>>3] & (1<<(bid&7))) != 0;
		bool is = (ph->bmp[bid>>3] & (1<<(bid&7))) != 0;
		if( !was && !is ) continue;
		if( p->sizes && !p->sizes[bid] ) continue;
		int size = gc_measure_block_size(ph,bid);
		if( was ) {
			t->old_before_blocks++;
			old_bytes += size;
			if( m->cards ) {
				int64 start = (int64)bid * p->block_size, end = start + size;
				for(int64 card = start >> GC_MEASURE_CARD_BITS; card <= (end - 1) >> GC_MEASURE_CARD_BITS; card++) {
					if( (card >> 3) >= m->cards_bytes || (m->cards_any[card>>3] & (1<<(card&7))) == 0 ) continue;
					int64 from = card << GC_MEASURE_CARD_BITS, to = from + (1 << GC_MEASURE_CARD_BITS);
					int64 overlap = (to < end ? to : end) - (from > start ? from : start);
					t->rescan_card_any_bytes += overlap;
					if( m->cards[card>>3] & (1<<(card&7)) ) t->rescan_card_bytes += overlap;
				}
			}
		}
		if( !is ) continue;
		live += size;
		t->live_blocks++;
		if( !was ) {
			t->young_blocks++;
			t->young_bytes += size;
		}
		int src = m->src[bid];
		if( !src ) continue;
		t->pinned_blocks++;
		t->pinned_bytes += size;
		if( src & (GC_MEASURE_STACK|GC_MEASURE_PINNED) ) {
			t->pinned_fixed_blocks++;
			t->pinned_fixed_bytes += size;
		}
		for(int i=0;i<GC_MEASURE_SOURCES;i++) {
			if( (src & (1<<i)) == 0 ) continue;
			t->has_blocks[i]++;
			t->has_bytes[i] += size;
			if( src == (1<<i) ) {
				t->only_blocks[i]++;
				t->only_bytes[i] += size;
			}
		}
	}
	t->live_bytes += live;
	t->old_before_bytes += old_bytes;
	if( m->dirty_any ) {
		t->dirty_any_pages++;
		t->rescan_any_bytes += old_bytes;
	}
	if( m->dirty_old ) {
		t->dirty_old_pages++;
		t->rescan_old_bytes += old_bytes;
	}
	for(int i=0;i<m->cards_bytes;i++) {
		t->dirty_cards += gc_popcount8(m->cards[i]);
		t->dirty_cards_any += gc_popcount8(m->cards_any[i]);
	}
	int64 usable = (int64)(p->max_blocks - p->first_block) * p->block_size;
	int bucket = usable > 0 ? (int)((live * 10 + usable - 1) / usable) : 0;
	if( bucket > 10 ) bucket = 10;
	t->hist_pages[bucket]++;
	t->hist_bytes[bucket] += ph->page_size;
	t->pages++;
	t->page_bytes += ph->page_size;
}

// Keeps this collection's marks as the old blocks of the next, and clears what the barrier recorded.
static void gc_measure_page_keep( gc_pheader *ph ) {
	gc_measure_page *m = (gc_measure_page*)ph->measure;
	int blocks = ph->alloc.max_blocks, bytes = (blocks + 7) >> 3;
	if( m->prev_blocks != blocks ) {
		free(m->prev);
		m->prev = (unsigned char*)malloc(bytes);
		if( !m->prev ) out_of_memory("measure");
		m->prev_blocks = blocks;
	}
	memcpy(m->prev,ph->bmp,bytes);
	m->dirty_any = m->dirty_old = 0;
	if( gc_measure_level >= 2 ) {
		int cards = (((ph->page_size + (1 << GC_MEASURE_CARD_BITS) - 1) >> GC_MEASURE_CARD_BITS) + 7) >> 3;
		if( m->cards_bytes != cards ) {
			free(m->cards);
			free(m->cards_any);
			m->cards = (unsigned char*)malloc(cards);
			m->cards_any = (unsigned char*)malloc(cards);
			if( !m->cards || !m->cards_any ) out_of_memory("measure");
			m->cards_bytes = cards;
		}
		memset(m->cards,0,cards);
		memset(m->cards_any,0,cards);
	}
}

static gc_measure_totals gc_measure_last;
static double gc_measure_walk;

static void gc_measure_list( FILE *f, const char *key, int64 *values, int count ) {
	fprintf(f,",%s=",key);
	for(int i=0;i<count;i++)
		fprintf(f,i ? ":%lld" : "%lld",(long long)values[i]);
}

/* With the world stopped, after the mark and before anything is finalized or freed. */
static void gc_measure_after_mark( void ) {
	if( !gc_measure_level ) return;
	double started = hl_sys_time();
	gc_measure_totals *t = &gc_measure_last;
	memset(t,0,sizeof(*t));
	int pid, i;
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page)
			gc_measure_prepare_page(ph);
	for(i=0;i<gc_roots_count;i++) {
		void *p = *gc_roots[i];
		if( p ) gc_measure_reach(p,GC_MEASURE_ROOT,false);
	}
	for(gc_pinned_list *l=gc_pinned_lists;l;l=l->next)
		gc_measure_reach_range(l->values,l->values + l->count,GC_MEASURE_PINNED,t);
	t->stack_bytes = 0;
	for(i=0;i<gc_threads.count;i++) {
		hl_thread_info *th = gc_threads.threads[i];
		gc_measure_reach_range(th->stack_cur,th->stack_top,GC_MEASURE_STACK,t);
		gc_measure_reach_range(&th->gc_regs,(void**)&th->gc_regs + (sizeof(jmp_buf) / sizeof(void*) - 1),GC_MEASURE_STACK,t);
		gc_measure_reach_range(&th->extra_stack_data,(void**)&th->extra_stack_data + th->extra_stack_size,GC_MEASURE_STACK,t);
	}
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page)
			gc_measure_page_reach(ph,t);
	for(pid=0;pid<GC_PAGE_SLOTS;pid++)
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) {
			gc_measure_page_tally(ph,t);
			gc_measure_page_keep(ph);
		}
	gc_measure_walk = hl_sys_time() - started;
}

/* After the world restarts, still under the collector's lock. */
static void gc_measure_report( void ) {
	if( !gc_measure_level ) return;
	FILE *f = gc_measure_out;
	gc_measure_totals *t = &gc_measure_last;
	double *s = gc_measure_stamps;
	// stamps: 0 start, 1 stopped, 2 prepared, 3 roots pushed, 4 marked, 5 finalized, 6 empty pages done, 7 resumed
	double walk = gc_measure_walk;
	double finalizers = s[5] - s[4] - walk;
	fprintf(f,"GC-MEASURE,n=%d,threads=%d,mark_threads=%d",gc_stats.mark_count,gc_threads.count,gc_mark_threads);
	fprintf(f,",pause_ms=%.4f,stop_ms=%.4f,prepare_ms=%.4f,roots_ms=%.4f,mark_ms=%.4f,finalizers_ms=%.4f,empty_ms=%.4f,release_ms=%.4f,resume_ms=%.4f",
		(s[7] - s[0] - walk) * 1000, (s[1] - s[0]) * 1000, (s[2] - s[1]) * 1000, (s[3] - s[2]) * 1000, (s[4] - s[3]) * 1000,
		finalizers * 1000, (s[6] - s[5]) * 1000, gc_measure_release * 1000, (s[7] - s[6]) * 1000);
	fprintf(f,",lazy_flush_ms=%.4f,lazy_flushes=%d,measure_ms=%.4f",
		gc_measure_lazy_flush * 1000, gc_measure_lazy_flushes, walk * 1000);
	fprintf(f,",marked_bytes=%lld",(long long)gc_marked_bytes);
	fprintf(f,",allocated=%lld,pages=%lld,page_bytes=%lld,stack_bytes=%lld",
		(long long)(gc_stats.total_allocated - gc_measure_allocated_before),(long long)t->pages,(long long)t->page_bytes,(long long)t->stack_bytes);
	fprintf(f,",live_blocks=%lld,live_bytes=%lld,young_blocks=%lld,young_bytes=%lld,old_before_blocks=%lld,old_before_bytes=%lld",
		(long long)t->live_blocks,(long long)t->live_bytes,(long long)t->young_blocks,(long long)t->young_bytes,
		(long long)t->old_before_blocks,(long long)t->old_before_bytes);
	fprintf(f,",layout_bytes=%lld,noptr_bytes=%lld",(long long)t->layout_bytes,(long long)t->noptr_bytes);
	fprintf(f,",sources=");
	for(int i=0;i<GC_MEASURE_SOURCES;i++)
		fprintf(f,i ? ":%s" : "%s",gc_measure_source_names[i]);
	gc_measure_list(f,"scan_bytes",t->scan_bytes,GC_MEASURE_SOURCES);
	fprintf(f,",pinned_blocks=%lld,pinned_bytes=%lld,pinned_fixed_blocks=%lld,pinned_fixed_bytes=%lld",
		(long long)t->pinned_blocks,(long long)t->pinned_bytes,(long long)t->pinned_fixed_blocks,(long long)t->pinned_fixed_bytes);
	gc_measure_list(f,"has_blocks",t->has_blocks,GC_MEASURE_SOURCES);
	gc_measure_list(f,"has_bytes",t->has_bytes,GC_MEASURE_SOURCES);
	gc_measure_list(f,"only_blocks",t->only_blocks,GC_MEASURE_SOURCES);
	gc_measure_list(f,"only_bytes",t->only_bytes,GC_MEASURE_SOURCES);
	gc_measure_list(f,"dyn_kind_blocks",t->dyn_kind_blocks,32);
	gc_measure_list(f,"dyn_kind_bytes",t->dyn_kind_bytes,32);
	gc_measure_list(f,"hist_pages",t->hist_pages,11);
	gc_measure_list(f,"hist_bytes",t->hist_bytes,11);
	if( gc_measure_level >= 2 ) {
		fprintf(f,",stores_single=%lld,stores_range=%lld,stores_range_bytes=%lld,stores_outside=%lld,stores_old=%lld,stores_young=%lld",
			(long long)gc_measure_take(&gc_measure_stores.single),
			(long long)gc_measure_take(&gc_measure_stores.range),
			(long long)gc_measure_take(&gc_measure_stores.range_bytes),
			(long long)gc_measure_take(&gc_measure_stores.outside),
			(long long)gc_measure_take(&gc_measure_stores.old_target),
			(long long)gc_measure_take(&gc_measure_stores.young_target));
		fprintf(f,",dirty_any_pages=%lld,dirty_old_pages=%lld,dirty_cards=%lld,rescan_any_bytes=%lld,rescan_old_bytes=%lld,rescan_card_bytes=%lld,dirty_cards_any=%lld,rescan_card_any_bytes=%lld",
			(long long)t->dirty_any_pages,(long long)t->dirty_old_pages,(long long)t->dirty_cards,
			(long long)t->rescan_any_bytes,(long long)t->rescan_old_bytes,(long long)t->rescan_card_bytes,
			(long long)t->dirty_cards_any,(long long)t->rescan_card_any_bytes);
	}
	fprintf(f,"\n");
	fflush(f);
	gc_measure_release = gc_measure_lazy_flush = 0;
	gc_measure_lazy_flushes = 0;
}
