/*
 * Copyright (C)2005-2020 Haxe Foundation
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
#include "gc_flush_scan.h"

#ifdef HL_WIN
#	include <intrin.h>
static unsigned int __inline TRAILING_ONES( unsigned int x ) {
	DWORD msb = 0;
	if( _BitScanForward( &msb, ~x ) )
		return msb;
	return 32;
}
static unsigned int __inline TRAILING_ZEROES( unsigned int x ) {
	DWORD msb = 0;
	if( _BitScanForward( &msb, x ) )
		return msb;
	return 32;
}
#else
static inline unsigned int TRAILING_ONES( unsigned int x ) {
	return (~x) ? __builtin_ctz(~x) : 32;
}
static inline unsigned int TRAILING_ZEROES( unsigned int x ) {
	return x ? __builtin_ctz(x) : 32;
}
#endif

#define GC_LARGE_BLOCK	(1 << 20)

#ifdef HL_64
// Fixed classes: every block of a page has the class's size, so any free run is usable and a thread can take a buffer of
// blocks from it. Objects of 41 to 256 bytes used to share the variable-size pages, where each allocation scanned the free
// list of a fragmented page for a run long enough (the hottest loop of a cold compile of the app); they have classes of
// their own now, in steps of 8 bytes up to 128 and then 32.
#	define GC_PARTITIONS	29
#	define GC_FIXED_PARTS	24
static const int GC_SBITS[GC_PARTITIONS] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,	3,6,13,	3,0};
static const int GC_SIZES[GC_PARTITIONS] = {8,16,24,32,40,48,56,64,72,80,88,96,104,112,120,128,160,192,224,256,320,384,448,512,	8,64,1<<13,	8,0};
#	define GC_ALIGN_BITS		3
// The class of a size that is a multiple of GC_ALIGN, indexed by size / GC_ALIGN.
static const unsigned char GC_FIXED_PART_OF[65] = {0, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15, 16,16,16,16, 17,17,17,17, 18,18,18,18, 19,19,19,19,
	20,20,20,20,20,20,20,20, 21,21,21,21,21,21,21,21, 22,22,22,22,22,22,22,22, 23,23,23,23,23,23,23,23};
#	define GC_FIXED_PART(sz)	((int)GC_FIXED_PART_OF[(sz) >> GC_ALIGN_BITS])
#else
#	define GC_PARTITIONS	10
#	define GC_FIXED_PARTS	5
static const int GC_SBITS[GC_PARTITIONS] = {0,0,0,0,0,		3,6,13,	2,0};
static const int GC_SIZES[GC_PARTITIONS] = {4,8,12,16,20,	8,64,1<<13,	4,0};
#	define GC_ALIGN_BITS		2
#	define GC_FIXED_PART(sz)	(((sz) >> GC_ALIGN_BITS) - 1)
#endif


// After the fixed classes come the variable partitions, the line pages' partition (allocator_lines.c), and large blocks.
#define GC_LINES_PART	(GC_PARTITIONS-2)
#define GC_LARGE_PART	(GC_PARTITIONS-1)
#define GC_ALL_PAGES	(GC_PARTITIONS << PAGE_KIND_BITS)
#define	GC_ALIGN		(1 << GC_ALIGN_BITS)

// Ownership is a property of the page. The page lists are indexed by (owner class, partition, kind): class 0 holds
// unowned memory and every other class holds only blocks allocated for one owner, so the owner's live blocks are
// exactly the marked blocks of its pages and no per-allocation record is needed. A page id is
// class * GC_ALL_PAGES + (partition << PAGE_KIND_BITS | kind); the partition and kind of an id are taken modulo GC_ALL_PAGES.
#define GC_PAGE_SLOTS	(GC_PAGE_CLASSES * GC_ALL_PAGES)
#define GC_PID(oc,part,kind)	((oc) * GC_ALL_PAGES + (((part) << PAGE_KIND_BITS) | (kind)))
#define GC_PID_PART(pid)		(((pid) % GC_ALL_PAGES) >> PAGE_KIND_BITS)

static gc_pheader *gc_pages[GC_PAGE_SLOTS] = {NULL};
static gc_pheader *gc_free_pages[GC_PAGE_SLOTS] = {NULL};
// Where allocation looks for a page's short runs once no page from gc_free_pages[pid] on has a long one.
static gc_pheader *gc_short_pages[GC_PAGE_SLOTS] = {NULL};
static gc_pheader *gc_line_fresh[GC_PAGE_SLOTS] = {NULL};

/*
	A run of fewer blocks than this is short. A refill of a thread's buffer that took one would be back for more after a
	few allocations, each refill a slow call, so short runs are handed out only when no page has a long one, before a new
	page is made, or to a request they fill.
*/
#define GC_SHORT_RUN 4

#define MAX_FL_CACHED 16

typedef struct {
	int count;
	gc_fl *data[MAX_FL_CACHED];
} cached_slot;

/*
	Free-list arrays kept for reuse, with the bytes of those allocated less those freed. The allocator's own cache is used
	under the global lock; each mark thread has one for the pages it flushes beside the others (gc_flush_all_pages).
*/
typedef struct {
	cached_slot slots[32];
	int64 bytes;
} gc_freelist_cache;
static gc_freelist_cache gc_shared_freelists = {0};
#ifdef HL_THREADS
static gc_freelist_cache gc_worker_freelists[GC_MAX_MARK_THREADS] = {0};
HL_THREAD_STATIC_VAR gc_freelist_cache *gc_thread_freelists = NULL; // a mark thread's own; NULL on every other thread
#	define gc_freelists() (gc_thread_freelists ? gc_thread_freelists : &gc_shared_freelists)
#else
#	define gc_freelists() (&gc_shared_freelists)
#endif

// Gives mark thread `index`, the caller, the cache it uses from now on.
static void gc_worker_freelists_own( int index ) {
#ifdef HL_THREADS
	gc_thread_freelists = &gc_worker_freelists[index];
#else
	(void)index;
#endif
}

static void alloc_freelist( gc_freelist *fl, int size ) {
	gc_freelist_cache *cache = gc_freelists();
	cached_slot *slot = &cache->slots[size];
	if( slot->count ) {
		fl->data = slot->data[--slot->count];
		fl->size_bits = size;
		fl->count = 0;
		fl->current = 0;
		fl->shorts = 0;
		return;
	}
	int bytes = (int)sizeof(gc_fl) * (1<<size);
	cache->bytes += bytes;
	fl->data = (gc_fl*)malloc(bytes);
	fl->count = 0;
	fl->current = 0;
	fl->shorts = 0;
	fl->size_bits = size;
}

static void free_freelist( gc_freelist *fl ) {
	gc_freelist_cache *cache = gc_freelists();
	cached_slot *slot = &cache->slots[fl->size_bits];
	if( slot->count == MAX_FL_CACHED ) {
		free(fl->data);
		cache->bytes -= (int)sizeof(gc_fl) * (1 << fl->size_bits);
		return;
	}
	slot->data[slot->count++] = fl->data;
}


#define GET_FL(fl,pos) ((fl)->data + (pos))

static void freelist_append( gc_freelist *fl, int pos, int count ) {
	if( fl->count == 1<<fl->size_bits ) {
#		ifdef GC_DEBUG
		if( fl->current ) hl_fatal("assert");
#		endif
		gc_freelist fl2;
		alloc_freelist(&fl2, fl->size_bits + 1);
		memcpy(GET_FL(&fl2,0),GET_FL(fl,0),sizeof(gc_fl)*fl->count);
		free_freelist(fl);
		fl->size_bits++;
		fl->data = fl2.data;
	}
	gc_fl *p = GET_FL(fl,fl->count++);
	p->pos = (fl_cursor)pos;
	p->count = (fl_cursor)count;
}

// Takes `taken` blocks from the front of run k. A run used up leaves the list, so every run from current on holds a block.
static void freelist_take( gc_freelist *fl, int k, int taken ) {
	gc_fl *run = GET_FL(fl,k);
	if( taken <= 0 || taken > run->count ) hl_fatal("GC took an empty or oversized run from a free list");
	run->pos += (fl_cursor)taken;
	run->count -= (fl_cursor)taken;
	if( run->count ) return;
	// The long runs are used up before current reaches the short ones, so a short run is never before current.
	if( k >= fl->count - fl->shorts ) fl->shorts--;
	if( k == fl->current ) {
		fl->current++;
		return;
	}
	memmove(run,run + 1,sizeof(gc_fl) * (fl->count - k - 1));
	fl->count--;
}

#include "allocator_lines.c"

// The units of the page's block size in the block starting at `bid`; 0 when no block starts there on a page of mixed sizes.
static HL_INLINE int gc_allocator_units( gc_pheader *ph, int bid ) {
	gc_allocator_page_data *p = &ph->alloc;
	return p->sizes ? p->sizes[bid] : p->starts ? gc_lines_units(ph,bid) : 1;
}

static int64 gc_page_serial = 0;

// The bytes of a page its blocks can take: all of it but the header area before its first block and the tail no block fits.
static HL_INLINE int64 gc_allocator_page_block_bytes( gc_pheader *ph ) {
	return (int64)(ph->block_count - ph->alloc.first_block) * ph->alloc.block_size;
}
// The pages' block bytes, summed (gc_allocator_page_block_bytes), kept as pages come and go: the heap less it is what its
// pages keep for themselves, which a page's free bytes never count, so that a mark's live bytes need no page walk.
static int64 gc_allocator_block_space = 0;

// How a new page keeps its blocks' sizes: one size, a size per block, or extent bitmaps (allocator_lines.c).
#define GC_LAYOUT_FIXED	0
#define GC_LAYOUT_VAR	1
#define GC_LAYOUT_LINES	2

static gc_pheader *gc_allocator_new_page( int pid, int block, int size, int kind, int layout ) {
	// increase size based on previously allocated pages (line pages stay fixed at GC_PAGE_SIZE)
	if( block < 256 && layout != GC_LAYOUT_LINES ) {
		int num_pages = 0;
		int count = 1;
		gc_pheader *ph = gc_pages[pid];
		while( ph ) {
			num_pages++;
			ph = ph->next_page;
		}
		while( num_pages > 8 && (size<<1) / block <= GC_PAGE_SIZE ) {
			size <<= 1;
			count <<= 1;
			num_pages /= 3;
#			ifdef HL_NX
			// do not allocate too much large pages with low memory
			if( count == 4 ) break;
#			endif
		}
	}

	int start_pos = 0;
	int max_blocks = size / block;

	gc_pheader *ph = gc_alloc_page(size, kind, max_blocks);
	ph->owner_class = pid / GC_ALL_PAGES;
	gc_allocator_page_data *p = &ph->alloc;

	p->block_size = block;
	p->block_reciprocal = UINT32_MAX / (unsigned)block + 1u;
	p->size_bits = 0;
	// Interior lookups can shift for power-of-two blocks.
	while( (unsigned)block > (1U << p->size_bits) )
		p->size_bits++;
	if( (unsigned)block != (1U << p->size_bits) )
		p->size_bits = 0;
	p->sizes = NULL;
	p->starts = p->ends = NULL;
	if( ph->block_count > GC_PAGE_SIZE )
		hl_fatal("Too many blocks for this page");
	if( layout == GC_LAYOUT_LINES )
		start_pos = gc_lines_layout(ph);
	if( layout == GC_LAYOUT_VAR ) {
		if( ph->block_count <= SIZES_PADDING )
			p->sizes = (unsigned char*)&p->sizes_ref;
		else {
			p->sizes = ph->base + start_pos;
			start_pos += ph->block_count;
			start_pos += (-start_pos) & 63; // align on cache line
		}
		MZERO(p->sizes,ph->block_count);
	}
	int m = start_pos % block;
	if( m ) start_pos += block - m;
	int fl_bits = 1;
	while( fl_bits < 8 && (1<<fl_bits) < (ph->block_count>>3) ) fl_bits++;
	p->first_block = start_pos / block;
	gc_allocator_block_space += gc_allocator_page_block_bytes(ph);
	alloc_freelist(&p->free,fl_bits);
	freelist_append(&p->free,p->first_block, ph->block_count - p->first_block);
	p->need_flush = false;
	p->part = (unsigned char)GC_PID_PART(pid);

	p->serial = ++gc_page_serial;
	ph->prev_page = NULL;
	ph->next_page = gc_pages[pid];
	if( ph->next_page ) ph->next_page->prev_page = ph;
	gc_pages[pid] = ph;

	// Publish the page to the lock-free page map only after all allocator metadata is initialized.
	gc_page_attach(ph);

	return ph;
}


static void flush_emit_run( void *context, int pos, int count ) {
	freelist_append((gc_freelist*)context,pos,count);
}

// Whether the page's free runs are split into long and short ones: a page of one fixed block size, which buffers refill from.
static HL_INLINE bool gc_page_splits_runs( gc_allocator_page_data *p ) {
	return !p->sizes && !p->starts && p->part != GC_LARGE_PART;
}

// The runs of fl still to hand out, in address order, into `into`, which holds as many as fl.
static void freelist_sorted( gc_freelist *fl, gc_freelist *into ) {
	int a = fl->current, a_end = fl->count - fl->shorts, b = a_end, n = 0;
	while( a < a_end || b < fl->count ) {
		if( b >= fl->count || (a < a_end && GET_FL(fl,a)->pos < GET_FL(fl,b)->pos) )
			into->data[n++] = fl->data[a++];
		else
			into->data[n++] = fl->data[b++];
	}
	into->count = n;
}

// Moves the short runs of a list in address order after its long ones, each part keeping its order.
static void freelist_shorts_last( gc_freelist *fl ) {
	int shorts = 0;
	for(int k=fl->current;k<fl->count;k++)
		if( GET_FL(fl,k)->count < GC_SHORT_RUN ) shorts++;
	if( shorts && shorts < fl->count - fl->current ) {
		gc_freelist moved;
		alloc_freelist(&moved,fl->size_bits);
		int longs = fl->current;
		for(int k=fl->current;k<fl->count;k++) {
			gc_fl run = *GET_FL(fl,k);
			if( run.count < GC_SHORT_RUN ) moved.data[moved.count++] = run;
			else fl->data[longs++] = run;
		}
		memcpy(GET_FL(fl,longs),moved.data,sizeof(gc_fl) * shorts);
		free_freelist(&moved);
	}
	fl->shorts = shorts;
}

// Clears the bits [from, from + count) of a bitmap, whole bytes at once.
static void gc_bits_clear( unsigned char *bits, int from, int count ) {
	int to = from + count;
	while( from < to && (from & 7) ) {
		bits[from>>3] &= ~(1<<(from&7));
		from++;
	}
	if( to - from >= 8 ) {
		memset(bits + (from>>3),0,(size_t)((to - from) >> 3));
		from += (to - from) & ~7;
	}
	while( from < to ) {
		bits[from>>3] &= ~(1<<(from&7));
		from++;
	}
}

// Sets the bits [from, from + count) of a bitmap, whole bytes at once.
static void gc_bits_set( unsigned char *bits, int from, int count ) {
	int to = from + count;
	while( from < to && (from & 7) ) {
		bits[from>>3] |= 1<<(from&7);
		from++;
	}
	if( to - from >= 8 ) {
		memset(bits + (from>>3),0xFF,(size_t)((to - from) >> 3));
		from += (to - from) & ~7;
	}
	while( from < to ) {
		bits[from>>3] |= 1<<(from&7);
		from++;
	}
}

static void flush_free_list( gc_pheader *ph ) {
	gc_allocator_page_data *p = &ph->alloc;
	double measure_started = gc_measure_now();
	ph->released = 0; // a flushed page is about to be allocated from

	int bid = p->first_block;
	int last = ph->block_count;
	gc_freelist new_fl;
	alloc_freelist(&new_fl,p->free.size_bits);
	gc_freelist old_fl = p->free;
	// The old runs in address order, as the scans below read them.
	gc_fl *old_runs = old_fl.current < old_fl.count ? GET_FL(&old_fl,old_fl.current) : NULL;
	int old_count = old_fl.count - old_fl.current;
	gc_freelist old_sorted;
	old_sorted.data = NULL;
	if( old_fl.shorts && old_fl.shorts < old_count ) {
		alloc_freelist(&old_sorted,old_fl.size_bits);
		freelist_sorted(&old_fl,&old_sorted);
		old_runs = old_sorted.data;
	}
	gc_fl *cur_pos = NULL;
	int reuse_index = old_fl.current;
	gc_fl *reuse = reuse_index < old_fl.count ? GET_FL(&old_fl,reuse_index++) : NULL;
	int next_bid = reuse ? reuse->pos : -1;
	unsigned char *bmp = ph->bmp;
	// The old free runs stay free whatever their marks say: a conservative word can mark a free block, and with young
	// collections the mark stays until the block is handed out, which clears it (gc_young_taken).

	if( p->starts ) {
		// A line page: its free runs are the lines no marked block touches.
		gc_lines_flush(ph,&new_fl);
		bid = last;
		reuse = NULL;
	} else if( !p->sizes ) {
		// A fixed-class page: its free runs are the unmarked blocks and the old free runs, found a word at a time.
		gc_fixed_free_runs(bmp,p->first_block,ph->block_count,old_runs,old_count,flush_emit_run,&new_fl);
		bid = last;
		reuse = NULL; // gc_fixed_free_runs walked the old runs itself
	} else if( old_fl.shorts )
		hl_fatal("Short free runs on a page that does not split them");
	while( bid < last ) {
		if( bid == next_bid ) {
			if( cur_pos && cur_pos->pos + cur_pos->count == bid ) {
				cur_pos->count += reuse->count;
			} else {
				freelist_append(&new_fl,reuse->pos,reuse->count);
				cur_pos = GET_FL(&new_fl,new_fl.count - 1);
			}
			reuse = reuse_index < old_fl.count ? GET_FL(&old_fl,reuse_index++) : NULL;
			bid = cur_pos->count + cur_pos->pos;
			next_bid = reuse ? reuse->pos : -1;
			continue;
		}
		fl_cursor count;
		if( p->sizes ) {
			count = p->sizes[bid];
			if( !count ) count = 1;
		} else
			count = 1;
		if( (bmp[bid>>3] & (1<<(bid&7))) == 0 ) {
			if( p->sizes ) p->sizes[bid] = 0;
			if( cur_pos && cur_pos->pos + cur_pos->count == bid )
				cur_pos->count += count;
			else {
				freelist_append(&new_fl,bid,count);
				cur_pos = GET_FL(&new_fl,new_fl.count - 1);
			}
		}
		bid += count;
	}
#	ifdef GC_DEBUG
	if( !p->sizes && !p->starts ) {
		// The fast scan must agree, run for run, with the one-block-at-a-time scan it replaced (tests/native/gc_flush_scan.c checks
		// the same on random pages; this checks it on the pages of a real run).
		gc_freelist ref;
		alloc_freelist(&ref,new_fl.size_bits);
		gc_fl *cur_ref = NULL;
		int ref_index = 0, ref_bid = p->first_block;
		gc_fl *ref_reuse = ref_index < old_count ? old_runs + ref_index++ : NULL;
		int ref_next = ref_reuse ? ref_reuse->pos : -1;
		while( ref_bid < last ) {
			if( ref_bid == ref_next ) {
				if( cur_ref && cur_ref->pos + cur_ref->count == ref_bid ) cur_ref->count += ref_reuse->count;
				else { freelist_append(&ref,ref_reuse->pos,ref_reuse->count); cur_ref = GET_FL(&ref,ref.count - 1); }
				ref_reuse = ref_index < old_count ? old_runs + ref_index++ : NULL;
				ref_bid = cur_ref->count + cur_ref->pos;
				ref_next = ref_reuse ? ref_reuse->pos : -1;
				continue;
			}
			if( (bmp[ref_bid>>3] & (1<<(ref_bid&7))) == 0 ) {
				if( cur_ref && cur_ref->pos + cur_ref->count == ref_bid ) cur_ref->count++;
				else { freelist_append(&ref,ref_bid,1); cur_ref = GET_FL(&ref,ref.count - 1); }
			}
			ref_bid++;
		}
		bool same = ref.count == new_fl.count;
		for(int k=0;same && k<ref.count;k++)
			same = GET_FL(&ref,k)->pos == GET_FL(&new_fl,k)->pos && GET_FL(&ref,k)->count == GET_FL(&new_fl,k)->count;
		free_freelist(&ref);
		if( !same ) hl_fatal("Fast free-run scan differs from the one-block-at-a-time scan");
	}
#	endif
	if( old_sorted.data ) free_freelist(&old_sorted);
	if( gc_page_splits_runs(p) ) freelist_shorts_last(&new_fl);
	p->free = new_fl;
	p->need_flush = false;
	if( gc_measure_level ) {
		gc_measure_lazy_flush += gc_measure_now() - measure_started;
		gc_measure_lazy_flushes++;
	}
#ifdef __GC_DEBUG
	if( ph->page_id == -1 ) {
		int k;
		for(k=0;k<p->free.count;k++) {
			gc_fl *fl = GET_FL(&p->free,k);
			printf("(%d-%d)",fl->pos,fl->pos+fl->count-1);
		}
		printf("\n");
	}
	if( reuse && reuse->count ) hl_fatal("assert");
	for(bid=p->first_block;bid<ph->block_count;bid++) {
		int k;
		bool is_free = false;
		for(k=0;k<p->free.count;k++) {
			gc_fl *fl = GET_FL(&p->free,k);
			if( fl->pos < p->first_block || fl->pos + fl->count > ph->block_count ) hl_fatal("assert");
			if( bid >= fl->pos && bid < fl->pos + fl->count ) {
				if( is_free ) hl_fatal("assert");
				is_free = true;
			}
		}
		bool is_marked = ((ph->bmp[bid>>3] & (1<<(bid&7))) != 0);
		if( is_marked && is_free ) {
			// check if it was already free before
			for(k=0;k<old_fl.count;k++) {
				gc_fl *fl = GET_FL(&old_fl,k);
				if( bid >= fl->pos && bid < fl->pos+fl->count ) {
					is_marked = false; // false positive
					ph->bmp[bid>>3] &= ~(1<<(bid&7));
					break;
				}
			}
		}
		if( is_free == is_marked )
			hl_fatal("assert");
		if( p->sizes && !is_free )
			bid += p->sizes[bid]-1;
	}
#endif
	free_freelist(&old_fl);
}

// Takes up to `want` consecutive free blocks of one size class, and says how many it took in `got`. Without `new_page`, it
// only takes free blocks of the pages it already has, and returns NULL when they have none.
// Every block position and run length of a page, including the end of a run that reaches the page's last block.
typedef char gc_fl_cursor_holds_page_blocks[GC_PAGE_SIZE <= (fl_cursor)~0 ? 1 : -1];

// The run of a page's list to take `want` blocks from, or -1: a short run when one fills the request, else a long run, else
// with `shorts_too` a short one.
static int gc_run_to_take( gc_freelist *fl, int want, bool shorts_too ) {
	if( fl->shorts && want < GC_SHORT_RUN ) return fl->count - 1;
	if( fl->current < fl->count - fl->shorts ) return fl->current;
	if( shorts_too && fl->current < fl->count ) return fl->current;
	return -1;
}

/*
	Set while the evacuating mark allocates a copy's destination, under its lock: the page is a fresh one, whose mark bits
	are clear but for the copies', which the mark threads set atomically, while a plain read-modify-write of a byte of
	them here could drop one. The allocation leaves the marks alone then.
*/
static bool gc_alloc_for_evacuation = false;

// A run of blocks handed out: the young collections' and the card checker's bookkeeping.
static HL_INLINE void gc_allocator_taken( gc_pheader *ph, int bid, int count ) {
	if( gc_alloc_for_evacuation ) return;
	gc_young_taken(ph,bid,count);
	gc_cards_taken(ph,bid,count);
	if( gc_cm_enabled ) gc_cm_taken(ph,bid,count);
}

static void *gc_allocator_alloc_run( int oc, int part, int kind, int want, int *got, bool new_page ) {
	int pid = GC_PID(oc,part,kind);
	gc_pheader *ph;
	gc_allocator_page_data *p = NULL;
	int k = -1;
	for(ph=gc_free_pages[pid];ph;ph=ph->next_page) {
		p = &ph->alloc;
		if( p->need_flush )
			flush_free_list(ph);
		k = gc_run_to_take(&p->free,want,want < GC_SHORT_RUN);
		if( k >= 0 ) break;
	}
	if( ph ) {
		gc_free_pages[pid] = ph;
	} else {
		// No page from the cursor on has a long run: none will until the next collection or a freed block moves it back.
		gc_free_pages[pid] = NULL;
		for(ph=gc_short_pages[pid];ph;ph=ph->next_page) {
			p = &ph->alloc;
			if( p->need_flush )
				flush_free_list(ph);
			k = gc_run_to_take(&p->free,want,true);
			if( k >= 0 ) break;
		}
		gc_short_pages[pid] = ph;
		if( ph && k < p->free.count - p->free.shorts ) gc_free_pages[pid] = ph;
	}
	if( ph == NULL ) {
		if( !new_page )
			return NULL;
		ph = gc_allocator_new_page(pid, GC_SIZES[part], GC_PAGE_SIZE, kind, GC_LAYOUT_FIXED);
		p = &ph->alloc;
		k = p->free.current;
		gc_free_pages[pid] = ph;
	}
	gc_fl *c = GET_FL(&p->free,k);
	int bid = c->pos, taken = c->count < want ? c->count : want;
	freelist_take(&p->free,k,taken);
	*got = taken;
	unsigned char *ptr = ph->base + bid * p->block_size;
#	ifdef GC_DEBUG
	{
		int i;
		if( bid < p->first_block || bid >= ph->block_count )
			hl_fatal("assert");
		for(i=0;i<p->block_size;i++)
			if( ptr[i] != 0xDD )
				hl_fatal("assert");
			else
				ptr[i] = 0xCD;
	}
#	endif
	ph->alloc.allocated = 1;
	gc_allocator_taken(ph,bid,taken);
	return ptr;
}

static void *gc_alloc_fixed( int oc, int part, int kind ) {
	int got;
	return gc_allocator_alloc_run(oc,part,kind,1,&got,true);
}

// Batch-takes up to `max_runs` line-aligned runs (first >= `min_units`, rest >= GC_LINE_GRANULES, total <= `want_units`)
// in a single pass over gc_free_pages[pid], opening a new 64 KB line page if no existing page has a usable run.
static int gc_allocator_alloc_line_runs( int oc, int kind, int min_units, int want_units, int max_runs, unsigned char **starts, unsigned char **ends, int *total_units_out ) {
	int pid = GC_PID(oc,GC_LINES_PART,kind);
	int nruns = 0, total = 0;
	// Fast O(1) path: continue taking from the current fresh line page before touching recycled pages.
	gc_pheader *fresh = gc_line_fresh[pid];
	if( fresh ) {
		gc_allocator_page_data *fp = &fresh->alloc;
		if( fp->need_flush ) flush_free_list(fresh);
		gc_freelist *ffl = &fp->free;
		if( ffl->current < ffl->count ) {
			gc_fl *fc = GET_FL(ffl, ffl->current);
			int fs = (-(int)fc->pos) & (GC_LINE_GRANULES - 1);
			int fa = ((int)fc->count - fs) & ~(GC_LINE_GRANULES - 1);
			if( fa >= min_units ) {
				int bid = (int)fc->pos + fs;
				int taken = fa < want_units ? fa : want_units;
				freelist_take(ffl, ffl->current, fs + taken);
				fp->allocated = 1;
				gc_allocator_taken(fresh, bid, taken);
				unsigned char *base = fresh->base + (size_t)bid * GC_ALIGN;
				starts[0] = base;
				ends[0] = base + ((size_t)taken << GC_ALIGN_BITS);
				if( ffl->current >= ffl->count ) gc_line_fresh[pid] = NULL;
				*total_units_out = taken;
				return 1;
			}
		}
		gc_line_fresh[pid] = NULL;
	}
	gc_pheader *ph = gc_free_pages[pid];
	while( ph && nruns < max_runs && total < want_units ) {
		gc_allocator_page_data *p = &ph->alloc;
		if( p->need_flush )
			flush_free_list(ph);
		gc_freelist *fl = &p->free;
		int need = nruns == 0 ? min_units : GC_LINE_GRANULES;
		bool exhausted = true;
		for(int i=fl->current;i<fl->count && nruns < max_runs && total < want_units;) {
			gc_fl *c = GET_FL(fl,i);
			int s = (-(int)c->pos) & (GC_LINE_GRANULES - 1);
			int a = ((int)c->count - s) & ~(GC_LINE_GRANULES - 1);
			if( a < need ) {
				if( a >= GC_LINE_GRANULES ) exhausted = false;
				i++;
				continue;
			}
			int bid = (int)c->pos + s;
			int rem = want_units - total;
			int taken = a < rem ? a : rem;
			freelist_take(fl,i,s + taken);
			p->allocated = 1;
			gc_allocator_taken(ph,bid,taken);
			unsigned char *base = ph->base + (size_t)bid * GC_ALIGN;
			starts[nruns] = base;
			ends[nruns] = base + ((size_t)taken << GC_ALIGN_BITS);
			nruns++;
			total += taken;
			need = GC_LINE_GRANULES;
			if( i < fl->current ) i = fl->current;
		}
		if( nruns >= max_runs || total >= want_units ) {
			gc_free_pages[pid] = (fl->current < fl->count) ? ph : ph->next_page;
			break;
		}
		if( !exhausted ) {
			// keep cursor on ph if it still has smaller runs, otherwise advance
			gc_free_pages[pid] = ph;
		}
		ph = ph->next_page;
		if( exhausted ) gc_free_pages[pid] = ph;
	}
	if( nruns == 0 ) {
		ph = gc_allocator_new_page(pid, GC_SIZES[GC_LINES_PART], GC_PAGE_SIZE, kind, GC_LAYOUT_LINES);
		gc_allocator_page_data *p = &ph->alloc;
		int k = p->free.current;
		gc_fl *c = GET_FL(&p->free,k);
		int avail = (int)c->count & ~(GC_LINE_GRANULES - 1);
		int bid = (int)c->pos;
		int taken = avail < want_units ? avail : want_units;
		freelist_take(&p->free,k,taken);
		p->allocated = 1;
		gc_allocator_taken(ph,bid,taken);
		unsigned char *base = ph->base + (size_t)bid * GC_ALIGN;
		starts[0] = base;
		ends[0] = base + ((size_t)taken << GC_ALIGN_BITS);
		nruns = 1;
		total = taken;
		gc_line_fresh[pid] = (p->free.current < p->free.count) ? ph : NULL;
	}
	*total_units_out = total;
	return nruns;
}

static void *gc_alloc_var( int oc, int part, int size, int kind ) {
	int pid = GC_PID(oc,part,kind);
	// Line pages use gc_short_pages[pid] as a single O(1) Immix overflow page so medium blocks never linearly scan the full page list.
	gc_pheader **cursor = part == GC_LINES_PART ? &gc_short_pages[pid] : &gc_free_pages[pid];
	gc_pheader *ph = *cursor;
	gc_allocator_page_data *p = NULL;
	unsigned char *ptr;
	fl_cursor nblocks = (fl_cursor)(size >> GC_SBITS[part]);
	int bid = -1;
	if( part == GC_LINES_PART ) {
		if( ph ) {
			p = &ph->alloc;
			if( p->need_flush )
				flush_free_list(ph);
			gc_freelist *fl = &p->free;
			for(int k=fl->current;k<fl->count;k++) {
				gc_fl *c = GET_FL(fl,k);
				if( c->count >= nblocks ) {
					bid = c->pos;
					freelist_take(fl,k,nblocks);
					goto alloc_var;
				}
			}
		}
		// Probe up to 16 pages from the recycle cursor for a reusable hole before opening a fresh 64 KB overflow page.
		// Keep gc_short_pages[pid] pointing to the current overflow page so its remaining space is not abandoned.
		gc_pheader *probe = gc_free_pages[pid];
		for(int tries=0;probe && tries<16;tries++,probe=probe->next_page) {
			p = &probe->alloc;
			if( p->need_flush )
				flush_free_list(probe);
			gc_freelist *fl = &p->free;
			for(int k=fl->current;k<fl->count;k++) {
				gc_fl *c = GET_FL(fl,k);
				if( c->count >= nblocks ) {
					ph = probe;
					bid = c->pos;
					freelist_take(fl,k,nblocks);
					goto alloc_var_keep_cursor;
				}
			}
		}
		ph = NULL;
	} else while( ph ) {
		p = &ph->alloc;
		if( p->need_flush )
			flush_free_list(ph);
		gc_freelist *fl = &p->free;
		int k;
		for(k=fl->current;k<fl->count;k++) {
			gc_fl *c = GET_FL(fl,k);
			if( c->count >= nblocks ) {
				bid = c->pos;
				freelist_take(fl,k,nblocks);
				goto alloc_var;
			}
		}
		ph = ph->next_page;
	}
	if( ph == NULL ) {
		int psize = GC_PAGE_SIZE;
		while( psize < size + 1024 )
			psize <<= 1;
		ph = gc_allocator_new_page(pid, GC_SIZES[part], psize, kind, part == GC_LINES_PART ? GC_LAYOUT_LINES : GC_LAYOUT_VAR);
		p = &ph->alloc;
		bid = p->first_block;
		freelist_take(&p->free,p->free.current,nblocks);
	}
alloc_var:
	*cursor = ph;
alloc_var_keep_cursor:
	ptr = ph->base + bid * p->block_size;
#	ifdef GC_DEBUG
	{
		int i;
		if( bid < p->first_block || bid + nblocks > ph->block_count )
			hl_fatal("assert");
		for(i=0;i<size;i++)
			if( ptr[i] != 0xDD )
				hl_fatal("assert");
			else
				ptr[i] = 0xCD;
	}
#	endif
	// A variable block is born marked, except with young collections, where unmarked is what young means, for the
	// evacuating mark, which marks its copies itself, and during a concurrent mark, which marks it in its own bits as it
	// is handed out (gc_allocator_taken).
	if( ph->bmp && !gc_young_enabled && !gc_alloc_for_evacuation && !gc_cm_marking ) {
#		ifdef GC_DEBUG
		int i;
		for(i=0;i<nblocks;i++) {
			int b = bid + i;
			if( (ph->bmp[b>>3]&(1<<(b&7))) != 0 ) hl_fatal("Alloc on marked block");
		}
#		endif
		ph->bmp[bid>>3] |= 1<<(bid&7);
	}
	ph->alloc.allocated = 1;
	gc_allocator_taken(ph,bid,nblocks);
	if( p->starts )
		gc_lines_set_units(ph,bid,nblocks);
	else {
		if( nblocks > 1 ) MZERO(p->sizes + bid, nblocks);
		p->sizes[bid] = (unsigned char)nblocks;
	}
	if( gc_young_enabled && kind == MEM_KIND_FINALIZER ) gc_young_add_finalizer(ptr);
	return ptr;
}

static void *gc_allocator_alloc( int *size, int page_kind, int oc ) {
	int sz = *size;
	sz += (-sz) & (GC_ALIGN - 1);
	if( sz >= GC_LARGE_BLOCK ) {
		sz += (-sz) & (GC_PAGE_SIZE - 1);
		*size = sz;
		gc_pheader *ph = gc_allocator_new_page(GC_PID(oc,GC_LARGE_PART,page_kind),sz,sz,page_kind,GC_LAYOUT_FIXED);
		// The page is its one block, taken as any other: left on the free list, it would count as free memory, and a
		// flush with young collections would clear its mark as a free block's.
		gc_freelist *fl = &ph->alloc.free;
		freelist_take(fl,fl->current,GET_FL(fl,fl->current)->count);
		ph->alloc.allocated = 1;
		if( gc_cm_enabled ) gc_cm_taken(ph,0,1);
		return ph->base;
	}
#	ifdef HL_GC_LINES
	if( sz <= GC_LINES_MAX && GC_LINES_KIND(page_kind) ) {
		*size = sz;
		return gc_alloc_var(oc, GC_LINES_PART, sz, page_kind);
	}
#	endif
	if( sz <= GC_SIZES[GC_FIXED_PARTS-1] && page_kind != MEM_KIND_FINALIZER ) {
		int part = GC_FIXED_PART(sz);
		*size = GC_SIZES[part];
		return gc_alloc_fixed(oc, part, page_kind);
	}
	int p;
	for(p=GC_FIXED_PARTS;p<GC_LINES_PART;p++) {
		int block = GC_SIZES[p];
		int query = sz + ((-sz) & (block - 1));
		if( query < block * 255 ) {
			*size = query;
			return gc_alloc_var(oc, p, query, page_kind);
		}
	}
	*size = -1;
	return NULL;
}

static bool is_zero( void *ptr, int size ) {
	static char ZEROMEM[256] = {0};
	unsigned char *p = (unsigned char*)ptr;
	while( size>>8 ) {
		if( memcmp(p,ZEROMEM,256) ) return false;
		p += 256;
		size -= 256;
	}
	return memcmp(p,ZEROMEM,size) == 0;
}

// Cached pages stay in the ordinary free lists. The collector holds the global
// lock here and has invalidated TLABs, so the budget needs no atomic bookkeeping.
static bool gc_page_is_empty( gc_pheader *ph ) {
	gc_allocator_page_data *p = &ph->alloc;
	return ph->released || (ph->bmp && is_zero(ph->bmp+(p->first_block>>3),((ph->block_count+7)>>3) - (p->first_block>>3)));
}

// A cursor points to a live list link, not a remembered head: allocations can
// prepend new pages between slices. Major collection cancels the cursor first.
static int gc_empty_pid;
static gc_pheader **gc_empty_link;
static int64 gc_empty_budget, gc_empty_retained;
// Captured before the sweep can be handed to the background thread.
static bool gc_empty_lazy;
// How many pages the last sweep kept with their memory (GC_PAGE_LAZY_FREE), and whether the walk under way is the one that
// gives it back once the program has gone without a collection for a while (gc_allocator_idle_begin).
static int gc_empty_lazy_pages;
static bool gc_empty_idle;
static bool gc_empty_trim;
static bool gc_cm_trim_pending;
#define GC_SWEEPER_TRIM_THRESHOLD (16LL << 20)
/*
	Whether the deferred sweep under way also flushes the pages it passes that hold live blocks, on the sweeper's thread: with
	concurrent marking, whose remark leaves every page to flush as a stop-the-world mark does. Left to the allocator, each
	page is flushed by the first allocation that takes from it, on the program's thread, in the next task or request where
	the stop-the-world collector's count of free bytes flushed them all after its pause. Cleared when the sweep is done.
*/
static bool gc_empty_sweep_flushes = false;
static void gc_empty_sweep_cancel(void) { gc_empty_link = NULL; gc_empty_pid = GC_PAGE_SLOTS; gc_empty_idle = false; gc_empty_trim = false; }

// Takes ph out of the list pid, keeping the allocation cursor and the empty-page sweep's place valid.
static void gc_allocator_unlink_page( int pid, gc_pheader *ph ) {
	gc_pheader *prev = ph->prev_page, *next = ph->next_page;
	gc_pheader **link = prev ? &prev->next_page : &gc_pages[pid];
	*link = next;
	if( next ) next->prev_page = prev;
	if( gc_free_pages[pid] == ph ) gc_free_pages[pid] = next;
	if( gc_short_pages[pid] == ph ) gc_short_pages[pid] = next;
	if( gc_line_fresh[pid] == ph ) gc_line_fresh[pid] = NULL;
	if( gc_empty_link == &ph->next_page ) gc_empty_link = link;
}
static void gc_empty_sweep_begin(void) {
	static int keep = -1;
	static int64 cap;
	if( keep < 0 ) {
		const char *option = getenv("HL_GC_KEEP_EMPTY");
#if GC_KEEP_EMPTY_DEFAULT
		keep = option == NULL || strcmp(option,"0") != 0;
#else
		keep = option != NULL && strcmp(option,"0") != 0;
#endif
		cap = 64LL << 20;
		const char *budget = getenv("HL_GC_EMPTY_BUDGET");
		if( budget ) {
			char *end;
			long long value = strtoll(budget,&end,10);
			if( budget[0] && *end == 0 && value >= 0 && value <= (1LL << 30) ) cap = value;
		}
	}
	static int64 recent[4];
	static int64 last_total;
	static unsigned int collection;
	int64 budget = 0;
	if( keep ) {
		// The next cycle is expected to allocate about as much as recent ones, so keep that many
		// bytes of empty pages. Measuring allocation rather than empty pages avoids anchoring the
		// budget to the cache itself: a quiet program allocates nothing, so four collections later
		// the budget is zero and the cache drains.
		int64 demand = gc_total_allocated_bytes() - last_total;
		last_total = gc_total_allocated_bytes();
		recent[collection++ & 3] = demand;
		for(int index = 0; index < 4; index++) if( recent[index] > budget ) budget = recent[index];
		if( budget > cap ) budget = cap;
	}
	gc_empty_lazy = gc_allocation_triggered;
	gc_empty_budget = budget;
	gc_empty_retained = 0;
	gc_empty_lazy_pages = 0;
	gc_empty_idle = false;
	gc_empty_trim = false;
	gc_empty_pid = 0;
	gc_empty_link = NULL;
	gc_empty_sweep_flushes = gc_cm_enabled;
}
// Starts the walk that gives back the memory of the pages the last sweep kept and nothing was allocated from since. False
// when there are none, or when a sweep is still to end: its own wake-up of the sweeper follows.
static bool gc_allocator_idle_begin( void ) {
	if( !gc_empty_lazy_pages || gc_empty_link || gc_empty_pid < GC_PAGE_SLOTS ) return false;
	gc_empty_lazy_pages = 0;
	gc_empty_idle = true;
	gc_empty_trim = false;
	gc_empty_pid = 0;
	return true;
}
// After a concurrent mark's empty-page sweep finishes, trims retained empty pages above GC_SWEEPER_TRIM_THRESHOLD (16 MiB)
// off the mutator thread so continuous allocation bursts keep RSS bounded without blocking mutators or discarding a small
// warm page cache. False when a sweep is still running, a concurrent mark is active, or retained pages are within budget.
static bool gc_allocator_trim_begin( void ) {
	if( !gc_cm_trim_pending ) return false;
	if( gc_cm_marking || gc_load_acquire(&gc_cm_clear_state) ) return false;
	if( gc_empty_link || gc_empty_pid < GC_PAGE_SLOTS ) return false;
	gc_cm_trim_pending = false;
	if( gc_empty_retained <= GC_SWEEPER_TRIM_THRESHOLD ) return false;
	gc_empty_idle = false;
	gc_empty_trim = true;
	gc_empty_pid = 0;
	return true;
}
static void gc_allocator_reclaim_page( int pid, gc_pheader *ph ) {
	gc_allocator_unlink_page(pid,ph);
	free_freelist(&ph->alloc.free);
	gc_free_page(ph);
}
static bool gc_allocator_sweep_slice(double deadline, bool deferred) {
	// A concurrent mark reads pages without the lock: none goes away before its remark, nor while its old marks are
	// cleared, after which the clearing worker wakes the sweeper again.
	if( gc_cm_marking || gc_load_acquire(&gc_cm_clear_state) ) return true;
	while( gc_empty_link || gc_empty_pid < GC_PAGE_SLOTS ) {
		if( deferred && hl_sys_time() >= deadline ) return false;
		if( !gc_empty_link ) gc_empty_link = &gc_pages[gc_empty_pid++];
		gc_pheader *ph = *gc_empty_link;
		if( !ph ) { gc_empty_link = NULL; continue; }
		gc_allocator_page_data *p = &ph->alloc;
		if( gc_empty_idle ) {
			if( ph->released == GC_PAGE_LAZY_FREE ) gc_release_page_memory(ph,false);
			gc_empty_link = &ph->next_page;
			continue;
		}
		if( gc_empty_trim ) {
			if( p->need_flush && (!gc_young_collecting || p->allocated || ph->released) && gc_page_is_empty(ph) ) {
				if( gc_empty_retained > GC_SWEEPER_TRIM_THRESHOLD ) {
					double release_started = gc_measure_now();
					if( ph->released == GC_PAGE_LAZY_FREE && gc_empty_lazy_pages > 0 ) gc_empty_lazy_pages--;
					gc_empty_retained = gc_empty_retained > ph->page_size ? gc_empty_retained - ph->page_size : 0;
					gc_allocator_reclaim_page(gc_empty_pid-1,ph);
					gc_measure_release += gc_measure_now() - release_started;
					continue;
				}
				if( ph->released == GC_PAGE_LAZY_FREE ) {
					double release_started = gc_measure_now();
					gc_release_page_memory(ph,false);
					if( gc_empty_lazy_pages > 0 ) gc_empty_lazy_pages--;
					gc_measure_release += gc_measure_now() - release_started;
				}
			}
			gc_empty_link = &ph->next_page;
			continue;
		}
		// Allocation flushes the old marks and makes need_flush false before
		// reusing slots. Such a page can contain fresh, unmarked live objects.
		// Only allocated pages can become empty in a young collection. Revisit released pages too:
		// count them against the retention budget and discard lazy pages that were not reused.
		if( (!deferred || p->need_flush) && (!gc_young_collecting || p->allocated || ph->released) && gc_page_is_empty(ph) ) {
			if( GC_PID_PART(gc_empty_pid-1) != GC_LARGE_PART && ph->page_size <= gc_empty_budget-gc_empty_retained ) {
				gc_empty_retained += ph->page_size;
				if( ph->released != GC_PAGE_DISCARDED ) {
					double release_started = gc_measure_now();
					bool lazy = gc_empty_lazy && !ph->released && p->part < GC_FIXED_PARTS;
					gc_release_page_memory(ph,lazy);
					if( ph->released == GC_PAGE_LAZY_FREE ) gc_empty_lazy_pages++;
					gc_measure_release += gc_measure_now() - release_started;
				}
			} else {
				double release_started = gc_measure_now();
				gc_allocator_reclaim_page(gc_empty_pid-1,ph);
				gc_measure_release += gc_measure_now() - release_started;
				continue;
			}
		} else if( deferred && gc_empty_sweep_flushes && p->need_flush )
			flush_free_list(ph);
		gc_empty_link = &ph->next_page;
	}
	gc_empty_sweep_flushes = false;
	gc_empty_idle = false;
	gc_empty_trim = false;
	return true;
}
/*
	Reclaims every currently empty page that has not been flushed to mutators, ignoring the retained-page budget. Returns
	whether pages are left for the sweeper to flush (gc_empty_sweep_flushes), whose walk it starts over.
*/
static bool gc_allocator_trim_empty_pages( void ) {
	gc_empty_sweep_cancel();
	double release_started = gc_measure_now();
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++) {
		gc_pheader **link = &gc_pages[pid];
		while( *link ) {
			gc_pheader *ph = *link;
			gc_allocator_page_data *p = &ph->alloc;
			if( p->need_flush && (!gc_young_collecting || p->allocated) && gc_page_is_empty(ph) )
				gc_allocator_reclaim_page(pid,ph);
			else
				link = &ph->next_page;
		}
	}
	gc_measure_release += gc_measure_now() - release_started;
	if( !gc_empty_sweep_flushes ) return false;
	gc_empty_pid = 0;
	gc_empty_link = NULL;
	return true;
}
static void gc_flush_empty_pages(void) {
	gc_empty_sweep_begin();
	if( gc_sweeper_enabled && !gc_sweep_in_pause ) {
		gc_wake_sweeper();
		return;
	}
	gc_allocator_sweep_slice(0,false);
}

static int gc_popcount8( unsigned int x ) {
	x = x - ((x >> 1) & 0x55);
	x = (x & 0x33) + ((x >> 2) & 0x33);
	return (int)((x + (x >> 4)) & 0x0F);
}

// The blocks of an owner class that the last mark found live. Only meaningful right after a major collection, which
// leaves each page's mark bits as its live set (a variable-size block has the bit on its first block only).
static int gc_allocator_class_live_blocks( int oc ) {
	int count = 0;
	for(int pid=oc*GC_ALL_PAGES;pid<(oc+1)*GC_ALL_PAGES;pid++) {
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page) {
			gc_allocator_page_data *p = &ph->alloc;
			if( ph->bmp == NULL ) continue;
			int first = p->first_block, last = (ph->block_count + 7) >> 3;
			for(int byte=first>>3;byte<last;byte++) {
				unsigned int bits = ph->bmp[byte];
				// the first byte may start inside the page's header area, the last one may run past its blocks
				if( byte == first >> 3 ) bits &= 0xFFu << (first & 7);
				if( byte == last - 1 && (ph->block_count & 7) ) bits &= (1u << (ph->block_count & 7)) - 1;
				count += gc_popcount8(bits);
			}
		}
	}
	return count;
}

// Returns every page of an owner class to the system, whatever the empty-page budget says. The caller must have
// collected with the world stopped and found the class without live blocks, and must hold the global lock.
static void gc_allocator_release_class( int oc ) {
	gc_empty_sweep_cancel();
	for(int pid=oc*GC_ALL_PAGES;pid<(oc+1)*GC_ALL_PAGES;pid++) {
		gc_pheader *ph = gc_pages[pid];
		while( ph ) {
			gc_pheader *next = ph->next_page;
			free_freelist(&ph->alloc.free);
			gc_free_page(ph);
			ph = next;
		}
		gc_pages[pid] = NULL;
		gc_free_pages[pid] = NULL;
		gc_short_pages[pid] = NULL;
	}
}

// Returns the pages of an owner class that hold no live block, whatever the empty-page budget says, and keeps the
// others. The same preconditions as gc_allocator_release_class.
static void gc_allocator_release_empty_pages( int oc ) {
	gc_empty_sweep_cancel();
	for(int pid=oc*GC_ALL_PAGES;pid<(oc+1)*GC_ALL_PAGES;pid++) {
		gc_pheader **link = &gc_pages[pid];
		while( *link ) {
			gc_pheader *ph = *link;
			if( gc_page_is_empty(ph) )
				gc_allocator_reclaim_page(pid,ph);
			else
				link = &ph->next_page;
		}
	}
}

// Empties a page that keeps its layout: every block free, nothing to flush.
static void gc_allocator_reset_page( gc_pheader *ph ) {
	gc_allocator_page_data *p = &ph->alloc;
	if( p->sizes ) MZERO(p->sizes + p->first_block,ph->block_count - p->first_block);
	if( p->starts ) {
		MZERO(p->starts,GC_LINES_META_BYTES);
		p->live_lines = GC_LIVE_LINES_UNKNOWN;
		p->was_empty = 0;
	}
	ph->has_unrewritable = 0;
	int bits = p->free.size_bits;
	free_freelist(&p->free);
	alloc_freelist(&p->free,bits);
	freelist_append(&p->free,p->first_block,ph->block_count - p->first_block);
	p->need_flush = false;
}

static int64 gc_allocator_private_memory() {
	int64 bytes = gc_shared_freelists.bytes;
#ifdef HL_THREADS
	for(int i=0;i<GC_MAX_MARK_THREADS;i++) bytes += gc_worker_freelists[i].bytes;
#endif
	return bytes;
}

static int gc_allocator_free_bytes( gc_pheader *ph ) {
	gc_allocator_page_data *p = &ph->alloc;
	if( ph->released || (p->need_flush && gc_page_is_empty(ph)) )
		return (ph->block_count - p->first_block) * p->block_size;
	if( p->need_flush )
		flush_free_list(ph);
	gc_freelist *fl = &p->free;
	int k;
	int free = 0;
	for(k=fl->current;k<fl->count;k++) {
		gc_fl *c = GET_FL(fl,k);
		free += c->count * p->block_size;
	}
	return free;
}

#ifdef GC_DEBUG
static void gc_clear_unmarked_mem() {
	int i;
	for(i=0;i<GC_PAGE_SLOTS;i++) {
		gc_pheader *ph = gc_pages[i];
		while( ph ) {
			int bid;
			gc_allocator_page_data *p = &ph->alloc;
			for(bid=p->first_block;bid<ph->block_count;bid++) {
				int units = gc_allocator_units(ph,bid);
				if( !units ) continue;
				int size = units * p->block_size;
				unsigned char *ptr = ph->base + bid * p->block_size;
				if( bid * p->block_size + size > ph->page_size ) hl_fatal("invalid block size");
#				ifdef GC_MEMCHK
				int_val eob = *(int_val*)(ptr + size - HL_WSIZE);
#				ifdef HL_64
				if( eob != 0xEEEEEEEEEEEEEEEE && eob != 0xDDDDDDDDDDDDDDDD )
#				else
				if( eob != 0xEEEEEEEE && eob != 0xDDDDDDDD )
#				endif
					hl_fatal("Block written out of bounds");
#				endif
				if( (ph->bmp[bid>>3] & (1<<(bid&7))) == 0 ) {
					memset(ptr,0xDD,size);
					if( p->sizes ) p->sizes[bid] = 0;
					if( p->starts ) gc_lines_clear_units(ph,bid,units);
				}
			}
			ph = ph->next_page;
		}
	}
}
#endif

static void gc_call_finalizers(){
	int i;
	for(i=MEM_KIND_FINALIZER;i<GC_PAGE_SLOTS;i+=1<<PAGE_KIND_BITS) {
		gc_pheader *ph = gc_pages[i];
		while( ph ) {
			gc_allocator_page_data *p = &ph->alloc;
			if( p->starts ) {
				int count = ph->block_count;
				int bid = gc_lines_next_start(ph,p->first_block,count);
				while( bid < count ) {
					int units = gc_lines_units_fast(ph,bid);
					int next = gc_lines_next_start(ph,bid + units,count);
					if( (ph->bmp[bid>>3] & (1<<(bid&7))) == 0 ) {
						unsigned char *ptr = ph->base + (size_t)bid * p->block_size;
						void *finalizer = *(void**)ptr;
						gc_lines_clear_units(ph,bid,units);
						if( finalizer )
							((void(*)(void *))finalizer)(ptr);
#						ifdef GC_DEBUG
						memset(ptr,0xDD,units * p->block_size);
#						endif
					}
					bid = next;
				}
			} else {
				int bid;
				for(bid=p->first_block;bid<ph->block_count;bid++) {
					int size = p->sizes[bid];
					if( !size ) continue;
					if( (ph->bmp[bid>>3] & (1<<(bid&7))) == 0 ) {
						unsigned char *ptr = ph->base + bid * p->block_size;
						void *finalizer = *(void**)ptr;
						p->sizes[bid] = 0;
						if( finalizer )
							((void(*)(void *))finalizer)(ptr);
#						ifdef GC_DEBUG
						memset(ptr,0xDD,size*p->block_size);
#						endif
					}
				}
			}
			ph = ph->next_page;
		}
	}
}

static void gc_allocator_before_mark( void ) {
	int pid;
	for(pid=0;pid<GC_PAGE_SLOTS;pid++) {
		gc_pheader *p = gc_pages[pid];
		gc_free_pages[pid] = p;
		gc_short_pages[pid] = GC_PID_PART(pid) == GC_LINES_PART ? NULL : p;
		while( p ) {
			p->bmp = p->mark_bmp;
#ifdef HL_GC_LINES
			if( p->alloc.starts ) {
				if( p->released ) {
					p->alloc.live_lines = GC_LIVE_LINES_UNKNOWN;
					p->alloc.was_empty = 0;
				} else if( p->alloc.need_flush ) {
					unsigned short ll = gc_lines_count_live_from_bmp(p);
					p->alloc.live_lines = ll;
					p->alloc.was_empty = (ll == 0);
				} else {
					p->alloc.was_empty = 0;
				}
			}
#endif
			if( !p->released )
				MZERO(p->bmp,(p->block_count + 7) >> 3);
			p->alloc.need_flush = true;
			p = p->next_page;
		}
	}
}

/*
	The remark of a concurrent mark (gc_concurrent.c): its bits become the pages' marks, and allocation starts over from
	them as after gc_allocator_before_mark and a mark. The old marks become the next concurrent mark's bits, which the
	caller clears.
*/
static void gc_allocator_cm_swap_marks( void ) {
	int pid;
	for(pid=0;pid<GC_PAGE_SLOTS;pid++) {
		gc_pheader *p = gc_pages[pid];
		gc_free_pages[pid] = p;
		gc_short_pages[pid] = GC_PID_PART(pid) == GC_LINES_PART ? NULL : p;
		while( p ) {
			unsigned char *marks = p->cm_bmp;
			p->cm_bmp = p->mark_bmp;
			p->mark_bmp = marks;
			p->bmp = marks;
			p->alloc.need_flush = true;
			p = p->next_page;
		}
	}
}

// Marks in `bits` a run of blocks handed out: each block of a fixed-size run, the first unit of a variable-size block.
static void gc_allocator_mark_run( gc_pheader *ph, unsigned char *bits, int bid, int count ) {
	if( ph->alloc.sizes || ph->alloc.starts ) bits[bid>>3] |= 1<<(bid&7);
	else gc_bits_set(bits,bid,count);
}

// Whether the page's blocks all have one size, so that a run of them is that many blocks.
static HL_INLINE bool gc_allocator_fixed_blocks( gc_pheader *ph ) {
	return !ph->alloc.sizes && !ph->alloc.starts;
}

// The bytes of the block starting at `block`, which is a valid block of `page`.
static HL_INLINE int gc_allocator_fast_block_size( gc_pheader *page, void *block ) {
	gc_allocator_page_data *p = &page->alloc;
	if( p->sizes ) return p->sizes[(int)(((unsigned char*)block) - page->base) / p->block_size] * p->block_size;
	if( p->starts ) return gc_lines_units_fast(page,(int)(((unsigned char*)block) - page->base) >> GC_ALIGN_BITS) << GC_ALIGN_BITS;
	return p->block_size;
}

static void gc_allocator_init() {
	if( TRAILING_ONES(0x080003FF) != 10 || TRAILING_ONES(0) != 0 || TRAILING_ONES(0xFFFFFFFF) != 32 )
		hl_fatal("Invalid builtin tl1");
	if( TRAILING_ZEROES((unsigned)~0x080003FF) != 10 || TRAILING_ZEROES(0) != 32 || TRAILING_ZEROES(0xFFFFFFFF) != 0 )
		hl_fatal("Invalid builtin tl0");
}

static HL_INLINE int gc_allocator_get_block_id( gc_pheader *page, void *block ) {
	// For an exact start, rounding the reciprocal up changes the quotient
	// by less than one (the offset fits in 32 bits), so the high half is exact.
	// An interior offset can round up. Reject it by multiplying back after
	// checking the page bound, which also excludes the incomplete last slot.
	uint32_t offset = (uint32_t)((unsigned char*)block - page->base);
	int bid = (int)(((uint64_t)offset * page->alloc.block_reciprocal) >> 32);
	if( bid >= page->block_count || (uint32_t)bid * page->alloc.block_size != offset )
		return -1;
	if( page->alloc.sizes ) {
		if( bid < page->alloc.first_block )
			return -1;
		if( page->alloc.sizes[bid] == 0 )
			return -1;
	} else if( page->alloc.starts ) {
		if( bid < page->alloc.first_block || !gc_lines_has_start(page,bid) )
			return -1;
	}
	return bid;
}

/*
	Mark-loop fast path: on a line page, checks `bmp` before `starts` so already-marked pointers (~80%) never touch the
	`starts` bitmap. Returns the block id to claim (>= 0), or -1 if invalid or already marked.
	A typed slot needs the start check as much as a conservative word: the mark also scans dead blocks, which a
	conservative word revives on a page not swept since they died, and their slots point at blocks freed since, whose
	lines may be free or hold other blocks by now.
*/
static HL_INLINE int gc_allocator_mark_bid( gc_pheader *page, void *block ) {
#ifdef HL_GC_LINES
	if( page->alloc.starts ) {
		int offset = (int)((unsigned char*)block - page->base);
		if( offset & (GC_ALIGN - 1) ) return page->page_kind == MEM_KIND_NOPTR ? -2 : -1;
		int bid = offset >> GC_ALIGN_BITS;
		if( bid < page->alloc.first_block || bid >= page->block_count ) return -1;
		if( (*(volatile unsigned char*)&page->bmp[bid >> 3] & (1u << (bid & 7))) != 0 ) return -1;
		if( !gc_lines_has_start(page,bid) )
			return page->page_kind == MEM_KIND_NOPTR ? -2 : -1;
		return bid;
	}
#endif
	return gc_allocator_get_block_id(page,block);
}

#ifdef GC_INTERIOR_POINTERS
static int gc_allocator_get_block_interior( gc_pheader *page, void **block ) {
	int offset = (int)((unsigned char*)*block - page->base);
	int bid = offset / page->alloc.block_size;
	if( bid >= page->block_count )
		return -1;
	if( page->alloc.starts ) {
		bid = gc_lines_block_holding(page,bid);
		if( bid < 0 ) return -1;
	} else if( page->alloc.sizes ) {
		if( bid < page->alloc.first_block ) return -1;
		int start = bid;
		while( page->alloc.sizes[bid] == 0 ) {
			if( bid == page->alloc.first_block ) return -1;
			bid--;
		}
		int size = page->alloc.sizes[bid];
		if( (start - bid) >= size )
			return -1;
	}
	*block = page->base + bid * page->alloc.block_size;
	return bid;
}
#endif

static void gc_allocator_after_mark() {
	double finalizer_started = gc_latency_trace ? hl_sys_time() : 0;
	// a young collection finalizes only the finalizer blocks allocated since the last one: the others are marked
	if( gc_young_collecting )
		gc_young_call_finalizers();
	else
		gc_call_finalizers();
	if( gc_latency_trace ) gc_latency_finalizers = hl_sys_time() - finalizer_started;
	gc_measure_stamps[5] = gc_measure_now();
#	ifdef GC_DEBUG
	gc_clear_unmarked_mem();
#	endif
	gc_flush_empty_pages();
	gc_measure_stamps[6] = gc_measure_now();
}

static void gc_get_stats( int *page_count, int *private_data ) {
	int count = 0;
	int i;
	for(i=0;i<GC_PAGE_SLOTS;i++) {
		gc_pheader *p = gc_pages[i];
		while( p ) {
			count++;
			p = p->next_page;
		}
	}
	*page_count = count;
	*private_data = 0; // no malloc
}

static void gc_iter_pages( gc_page_iterator iter ) {
	int i;
	for(i=0;i<GC_PAGE_SLOTS;i++) {
		gc_pheader *p = gc_pages[i];
		while( p ) {
			int size = 0;
			if( p->alloc.sizes && p->block_count > 8 ) size = p->block_count;
			iter(p,size);
			p = p->next_page;
		}
	}
}

static void gc_iter_live_blocks( gc_pheader *ph, gc_block_iterator iter ) {
	int i;
	gc_allocator_page_data *p = &ph->alloc;
	for(i=0;i<ph->block_count;i++) {
		if( ph->bmp[(i>>3)] & (1<<(i&7)) )
			iter(ph->base + i*p->block_size,gc_allocator_units(ph,i) * p->block_size);
	}
}

/*
	The rest of the collector reaches the allocator only through its gc_allocator_* functions, gc_iter_pages,
	gc_iter_live_blocks and what follows; gc.c makes its state unreachable past the include. A page's base, size, kind,
	block count, owner class and mark bits are the page layer's (gc_pheader); the free lists, block layout and page lists
	are the allocator's.
*/

static HL_INLINE gc_pheader *gc_allocator_page_list( int pid ) {
	return gc_pages[pid];
}

// Every page of the heap, in the allocator's order, which is the same from one walk to the next while nothing allocates.
#define GC_EACH_PAGE(ph) \
	for(int gc_each_pid_=0;gc_each_pid_<GC_PAGE_SLOTS;gc_each_pid_++) \
		for(gc_pheader *ph=gc_allocator_page_list(gc_each_pid_);ph;ph=ph->next_page)

// GC_EACH_PAGE, counting each page in `i` as it moves on (a `continue` counts too).
#define GC_EACH_PAGE_INDEXED(ph,i) \
	for(int gc_each_pid_=0;gc_each_pid_<GC_PAGE_SLOTS;gc_each_pid_++) \
		for(gc_pheader *ph=gc_allocator_page_list(gc_each_pid_);ph;ph=ph->next_page,(i)++)

// The pages of owner class `oc`.
#define GC_EACH_CLASS_PAGE(oc,ph) \
	for(int gc_each_pid_=(oc)*GC_ALL_PAGES;gc_each_pid_<((oc)+1)*GC_ALL_PAGES;gc_each_pid_++) \
		for(gc_pheader *ph=gc_allocator_page_list(gc_each_pid_);ph;ph=ph->next_page)

// The size partition the page belongs to (GC_LARGE_PART for a large block's own page).
static HL_INLINE int gc_allocator_page_part( gc_pheader *ph ) {
	return ph->alloc.part;
}

// The first block that can be handed out: a variable page keeps its sizes before it.
static HL_INLINE int gc_allocator_first_block( gc_pheader *ph ) {
	return ph->alloc.first_block;
}

static HL_INLINE unsigned char *gc_allocator_block( gc_pheader *ph, int bid ) {
	return ph->base + (size_t)bid * ph->alloc.block_size;
}

// The bytes of the block starting at `bid`; 0 on a variable page where no block starts there.
static HL_INLINE int gc_allocator_block_bytes( gc_pheader *ph, int bid ) {
	return gc_allocator_units(ph,bid) * ph->alloc.block_size;
}

// The bytes of a run of `count` blocks as gc_allocator_taken reports it: blocks of a fixed size, or the units of one block.
static HL_INLINE int64 gc_allocator_run_bytes( gc_pheader *ph, int count ) {
	return (int64)count * ph->alloc.block_size;
}

// Whether blocks were handed out from the page since gc_allocator_pages_settled.
static HL_INLINE bool gc_allocator_page_allocated( gc_pheader *ph ) {
	return ph->alloc.allocated != 0;
}

// Survivor pages can lose blocks even when no new allocations landed on them.
static void gc_allocator_revisit_page( gc_pheader *ph ) {
	ph->alloc.allocated = 1;
}

// Once a collection is done with the pages: none has been allocated from since.
static void gc_allocator_pages_settled( void ) {
	GC_EACH_PAGE(ph) ph->alloc.allocated = 0;
}

// As gc_allocator_before_mark, for a young collection: the marks stay, and only pages allocated from are flushed again.
static void gc_allocator_before_young_mark( void ) {
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++) {
		gc_free_pages[pid] = gc_pages[pid];
		gc_short_pages[pid] = GC_PID_PART(pid) == GC_LINES_PART ? NULL : gc_pages[pid];
		gc_line_fresh[pid] = NULL;
		for(gc_pheader *ph=gc_pages[pid];ph;ph=ph->next_page)
			if( ph->alloc.allocated ) ph->alloc.need_flush = true;
	}
}

/*
	Sets in `bits` (one per block, zeroed by the caller) the page's free blocks: those on its free list and, on a page not
	allocated from since the last sweep (its free list not rebuilt yet), also every unmarked block.
*/
static void gc_allocator_free_bits( gc_pheader *ph, unsigned char *bits ) {
	gc_freelist *fl = &ph->alloc.free;
	for(int k=fl->current;k<fl->count;k++) {
		gc_fl *run = GET_FL(fl,k);
		for(int b=run->pos;b<run->pos+run->count;b++) bits[b>>3] |= 1<<(b&7);
	}
	if( ph->alloc.need_flush ) {
		int bytes = (ph->block_count + 7) >> 3;
		for(int b=0;b<bytes;b++) bits[b] |= ~ph->bmp[b];
		// no bit past the last block, which nothing would clear
		if( ph->block_count & 7 ) bits[bytes - 1] &= (1 << (ph->block_count & 7)) - 1;
	}
}

// The offset in the page of block `bid`.
static HL_INLINE size_t gc_allocator_block_offset( gc_pheader *ph, int bid ) {
	return (size_t)bid * ph->alloc.block_size;
}

// The index of the block slot at `offset`, whether or not a block starts there.
static HL_INLINE int gc_allocator_block_index( gc_pheader *ph, size_t offset ) {
	return (int)(offset / (size_t)ph->alloc.block_size);
}

// The block after `bid` when one starts at `bid`, else `bid + 1`.
static HL_INLINE int gc_allocator_next_block( gc_pheader *ph, int bid ) {
	int units = gc_allocator_units(ph,bid);
	return bid + (units ? units : 1);
}

// The block holding the byte at `offset`, or -1 when no block does (the page's header or a free run).
static int gc_allocator_block_holding( gc_pheader *ph, size_t offset ) {
	gc_allocator_page_data *p = &ph->alloc;
	int bid = p->size_bits ? (int)(offset >> p->size_bits) : (int)(offset / (size_t)p->block_size);
	if( bid < p->first_block || bid >= ph->block_count ) return -1;
	if( p->starts ) return gc_lines_block_holding(ph,bid);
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

// Runs the finalizer of the block at `ptr`, on a finalizer page, if the block is allocated and unmarked, and frees it.
static void gc_allocator_finalize_block( gc_pheader *ph, unsigned char *ptr ) {
	gc_allocator_page_data *p = &ph->alloc;
	int bid = (int)((ptr - ph->base) / p->block_size);
	if( p->starts ) {
		int units = gc_lines_units(ph,bid);
		if( !units || (ph->bmp[bid>>3] & (1<<(bid&7))) ) return;
		void *finalizer = *(void**)ptr;
		gc_lines_clear_units(ph,bid,units);
		if( finalizer )
			((void(*)(void *))finalizer)(ptr);
		return;
	}
	if( !p->sizes || !p->sizes[bid] || (ph->bmp[bid>>3] & (1<<(bid&7))) ) return;
	void *finalizer = *(void**)ptr;
	p->sizes[bid] = 0;
	if( finalizer )
		((void(*)(void *))finalizer)(ptr);
}

// The bytes of the blocks selected by the supplied page bitmap.
static int64 gc_allocator_marked_bytes( gc_pheader *ph, const unsigned char *bmp ) {
	gc_allocator_page_data *p = &ph->alloc;
	int bytes = (ph->block_count + 7) >> 3;
	int64 units = 0;
	// Fixed-size pages need only a population count. Keep the loop free of
	// variable-size loads and layout checks so it can be vectorized.
	if( !p->sizes && !p->starts ) {
		int i = 0;
		for(;i+4<=bytes;i+=4) {
			unsigned int bits;
			memcpy(&bits,bmp+i,4);
			bits = bits - ((bits >> 1) & 0x55555555);
			bits = (bits & 0x33333333) + ((bits >> 2) & 0x33333333);
			units += (((bits + (bits >> 4)) & 0x0F0F0F0F) * 0x01010101) >> 24;
		}
		for(;i<bytes;i++) {
			unsigned int bits = bmp[i];
			while( bits ) {
				units++;
				bits &= bits - 1;
			}
		}
		return units * p->block_size;
	}
	// A variable-size block has a mark only on its first unit.
	for(int i=0;i<bytes;i+=4) {
		unsigned int bits = 0;
		memcpy(&bits,bmp + i,bytes - i < 4 ? bytes - i : 4);
		while( bits ) {
			units += gc_allocator_units(ph,(i << 3) + TRAILING_ZEROES(bits));
			bits &= bits - 1;
		}
	}
	return units * p->block_size;
}

// The first of the runs [from, to) of fl, which are in ascending order, that does not start before `pos`.
static int freelist_search( gc_freelist *fl, int from, int to, int pos ) {
	while( from < to ) {
		int mid = (from + to) >> 1;
		if( (int)GET_FL(fl,mid)->pos < pos ) from = mid + 1; else to = mid;
	}
	return from;
}

// Whether [pos, pos + count) overlaps one of the runs [from, to) of fl, which are in ascending order.
static bool freelist_overlaps( gc_freelist *fl, int from, int to, int pos, int count ) {
	int lo = freelist_search(fl,from,to,pos);
	return (lo > from && (int)(GET_FL(fl,lo - 1)->pos + GET_FL(fl,lo - 1)->count) > pos) || (lo < to && pos + count > (int)GET_FL(fl,lo)->pos);
}

/*
	Inserts the run [pos, pos + count) among the runs [from, fl->count) of fl, which are in ascending order, merging it with
	its neighbours. False when it overlaps one of them: those blocks are free already.
*/
static bool freelist_insert( gc_freelist *fl, int from, int pos, int count ) {
	int lo = freelist_search(fl,from,fl->count,pos);
	gc_fl *prev = lo > from ? GET_FL(fl,lo - 1) : NULL, *next = lo < fl->count ? GET_FL(fl,lo) : NULL;
	if( (prev && (int)(prev->pos + prev->count) > pos) || (next && pos + count > (int)next->pos) ) return false;
	bool join_prev = prev && (int)(prev->pos + prev->count) == pos, join_next = next && pos + count == (int)next->pos;
	if( join_prev && join_next ) {
		prev->count += (fl_cursor)count + next->count;
		memmove(next,next + 1,sizeof(gc_fl) * (fl->count - lo - 1));
		fl->count--;
	} else if( join_prev )
		prev->count += (fl_cursor)count;
	else if( join_next ) {
		next->pos = (fl_cursor)pos;
		next->count += (fl_cursor)count;
	} else {
		if( fl->count == 1<<fl->size_bits ) {
			gc_freelist grown;
			alloc_freelist(&grown,fl->size_bits + 1);
			memcpy(GET_FL(&grown,0),GET_FL(fl,0),sizeof(gc_fl) * fl->count);
			free_freelist(fl);
			fl->size_bits++;
			fl->data = grown.data;
		}
		memmove(GET_FL(fl,lo + 1),GET_FL(fl,lo),sizeof(gc_fl) * (fl->count - lo));
		gc_fl *run = GET_FL(fl,lo);
		run->pos = (fl_cursor)pos;
		run->count = (fl_cursor)count;
		fl->count++;
	}
	return true;
}

/*
	Puts a run of fixed-size blocks that was reserved for a thread and never handed out back on its page's free list. False
	when the page keeps no such list to put it on: the next collection finds the blocks unmarked instead. The caller holds
	the global lock.
*/
static bool gc_allocator_return_run( gc_pheader *ph, int bid, int count ) {
	gc_allocator_page_data *p = &ph->alloc;
	if( p->need_flush || !gc_page_splits_runs(p) ) return false;
	gc_freelist *fl = &p->free;
	int long_end = fl->count - fl->shorts, pid = GC_PID(ph->owner_class,p->part,ph->page_kind);
	if( freelist_overlaps(fl,fl->current,long_end,bid,count) || freelist_overlaps(fl,long_end,fl->count,bid,count) )
		hl_fatal("GC allocation buffer held blocks that are free");
	// a block freed into the buffer can still have its mark (gc_tlab_take_back)
	if( ph->bmp ) gc_bits_clear(ph->bmp,bid,count);
	gc_pheader **cursor = &gc_free_pages[pid];
	if( count < GC_SHORT_RUN ) {
		int before = fl->count;
		if( !freelist_insert(fl,long_end,bid,count) ) return false;
		fl->shorts += fl->count - before;
		cursor = &gc_short_pages[pid];
	} else {
		int at = freelist_search(fl,fl->current,long_end,bid);
		gc_fl *next = at < long_end ? GET_FL(fl,at) : NULL;
		if( next && bid + count == (int)next->pos ) {
			// a buffer's run is taken from the front of a longer one, which it most often goes back to
			next->pos = (fl_cursor)bid;
			next->count += (fl_cursor)count;
		} else {
			if( fl->count == 1<<fl->size_bits ) {
				gc_freelist grown;
				alloc_freelist(&grown,fl->size_bits + 1);
				memcpy(GET_FL(&grown,0),GET_FL(fl,0),sizeof(gc_fl) * fl->count);
				free_freelist(fl);
				fl->size_bits++;
				fl->data = grown.data;
			}
			memmove(GET_FL(fl,at + 1),GET_FL(fl,at),sizeof(gc_fl) * (fl->count - at));
			GET_FL(fl,at)->pos = (fl_cursor)bid;
			GET_FL(fl,at)->count = (fl_cursor)count;
			fl->count++;
		}
	}
	// allocation looks from its cursor on, and a newer page lies before it (gc_allocator_free_block)
	if( !*cursor || p->serial > (*cursor)->alloc.serial ) *cursor = ph;
	return true;
}

/*
	Frees the block `bid` of `ph` at once, for the caller that holds its only reference (hl_gc_free_block): it can be handed
	out again before any collection. Returns the bytes freed, or -1 when the block is free already. A large block's page goes
	back whole. The caller holds the global lock.
*/
static int gc_allocator_free_block( gc_pheader *ph, int bid ) {
	gc_allocator_page_data *p = &ph->alloc;
	int count = gc_allocator_units(ph,bid), bytes = count * p->block_size;
	if( bytes == 0 ) return -1;
	int pid = GC_PID(ph->owner_class,p->part,ph->page_kind);
	if( p->part == GC_LARGE_PART ) {
		gc_allocator_unlink_page(pid,ph);
		free_freelist(&p->free);
		gc_free_page(ph);
		return bytes;
	}
	if( ph->bmp ) gc_bits_clear(ph->bmp,bid,1);
#ifdef GC_DEBUG
	memset(ph->base + bid * p->block_size,0xDD,bytes);
#endif
	if( p->need_flush ) {
		// Not flushed since the last mark, whose bits it will read: unmarked, the block is free at the flush.
		if( p->sizes ) p->sizes[bid] = 0;
		if( p->starts ) gc_lines_clear_units(ph,bid,count);
		return bytes;
	}
	// On an active line page, small blocks may share a bitmap word with a live thread TLAB cursor: leave their
	// extent bits untouched until the next sweep so TLAB bit-sets stay lock-free and race-free.
	if( p->starts && bytes <= GC_SIZES[GC_FIXED_PARTS-1] )
		return bytes;
	gc_freelist *fl = &p->free;
	gc_pheader **cursor = &gc_free_pages[pid];
	if( gc_page_splits_runs(p) ) {
		// A single block is a short run: it goes among the short ones, which come last.
		int long_end = fl->count - fl->shorts, before = fl->count;
		if( freelist_overlaps(fl,fl->current,long_end,bid,count) || !freelist_insert(fl,long_end,bid,count) ) return -1;
		fl->shorts += fl->count - before;
		cursor = &gc_short_pages[pid];
	} else if( !freelist_insert(fl,fl->current,bid,count) )
		return -1;
	if( p->sizes ) p->sizes[bid] = 0;
	if( p->starts ) gc_lines_clear_units(ph,bid,count);
	// Allocation looks for room from its cursor on, and pages are prepended: a page newer than the cursor's lies before it,
	// where allocation would not look until the next collection. On line pages, update only the O(1) overflow page
	// so gc_free_pages[pid] does not re-scan exhausted pages.
	if( p->part == GC_LINES_PART ) {
		if( !gc_short_pages[pid] ) gc_short_pages[pid] = ph;
	} else if( !*cursor || p->serial > (*cursor)->alloc.serial ) {
		*cursor = ph;
	}
	return bytes;
}


// Temporary page-list isolation for stop-the-world evacuation (gc_move.c): allocations during
// evacuation land only on fresh destination pages and never touch or flush source pages.
static gc_pheader *gc_evac_saved_pages[GC_PAGE_SLOTS];
typedef struct {
	gc_pheader *page;
	int bid;
	int limit;
} gc_evac_cursor;
static gc_evac_cursor gc_evac_cursors[GC_MAX_MARK_THREADS][GC_PAGE_CLASSES][4];
// By mark thread and page list, the run of fixed-size blocks the thread copies into without the lock, for one evacuation.
static gc_evac_cursor *gc_evac_runs = NULL;
#define GC_EVAC_RUN_BYTES 8192
static gc_pheader *gc_evac_free_pool = NULL;

// Moves already-empty resident line pages into gc_evac_free_pool so Pass 2 can reuse them
// as destination pages with zero mmap/munmap and zero minor page faults.
static int gc_allocator_evac_harvest_empty( void ) {
#ifndef HL_GC_LINES
	return 0;
#else
	int harvested = 0;
	for(int pid = 0; pid < GC_PAGE_SLOTS; pid++) {
		if( GC_PID_PART(pid) != GC_LINES_PART ) continue;
		gc_pheader *ph = gc_pages[pid];
		while( ph ) {
			gc_pheader *next = ph->next_page;
			if( (ph->page_kind == MEM_KIND_DYNAMIC || ph->page_kind == MEM_KIND_NOPTR) &&
			    !ph->evac_cand && !ph->released && ph->alloc.was_empty ) {
				gc_allocator_unlink_page(pid, ph);
				ph->next_page = gc_evac_free_pool;
				ph->prev_page = NULL;
				gc_evac_free_pool = ph;
				harvested++;
			}
			ph = next;
		}
	}
	return harvested;
#endif
}

static void gc_allocator_evac_drain_pool( void ) {
	while( gc_evac_free_pool ) {
		gc_pheader *ph = gc_evac_free_pool;
		gc_evac_free_pool = ph->next_page;
		ph->next_page = NULL;
		ph->prev_page = NULL;
		free_freelist(&ph->alloc.free);
		gc_free_page(ph);
	}
}

static void gc_allocator_evac_begin( void ) {
	memset(gc_evac_cursors, 0, sizeof(gc_evac_cursors));
	gc_evac_runs = (gc_evac_cursor*)calloc((size_t)GC_MAX_MARK_THREADS * GC_PAGE_SLOTS, sizeof(gc_evac_cursor));
	if( !gc_evac_runs ) out_of_memory("gc evac runs");
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++) {
		gc_evac_saved_pages[pid] = gc_pages[pid];
		gc_pages[pid] = NULL;
		gc_free_pages[pid] = NULL;
		gc_short_pages[pid] = NULL;
		gc_line_fresh[pid] = NULL;
	}
}

static gc_pheader *gc_allocator_evac_open_line_page_locked( int oc, int page_kind ) {
#ifdef HL_GC_LINES
	int pid = GC_PID(oc, GC_LINES_PART, page_kind);
	if( gc_evac_free_pool ) {
		gc_pheader *ph = gc_evac_free_pool;
		gc_evac_free_pool = ph->next_page;
		ph->page_kind = page_kind;
		ph->owner_class = oc;
		ph->evac_cand = 0;
		ph->has_unrewritable = 0;
		gc_young_free_page(ph); // its blocks are copies now, none was free before the mark
		ph->alloc.need_flush = true;
		ph->alloc.allocated = 0;
		ph->alloc.live_lines = GC_LIVE_LINES_UNKNOWN;
		ph->alloc.was_empty = 0;
		MZERO(ph->base, GC_LINES_META_BYTES);
		memset(ph->bmp, 0, (size_t)((ph->block_count + 7) >> 3));
		ph->prev_page = NULL;
		ph->next_page = gc_pages[pid];
		if( gc_pages[pid] ) gc_pages[pid]->prev_page = ph;
		gc_pages[pid] = ph;
		return ph;
	}
	return gc_allocator_new_page(pid, GC_SIZES[GC_LINES_PART], GC_PAGE_SIZE, page_kind, GC_LAYOUT_LINES);
#else
	(void)oc; (void)page_kind;
	return NULL;
#endif
}

static HL_INLINE void *gc_allocator_alloc_evac_tid( int tid, int *size, int page_kind, int oc,
	gc_pheader **out_page, int *out_bid, void (*lock_fn)(void), void (*unlock_fn)(void) ) {
#ifdef HL_GC_LINES
	int sz = *size;
	sz += (-sz) & (GC_ALIGN - 1);
	if( sz <= GC_LINES_MAX && GC_LINES_KIND(page_kind) ) {
		int units = sz >> GC_SBITS[GC_LINES_PART];
		gc_evac_cursor *c = &gc_evac_cursors[tid][oc][page_kind];
		if( !c->page || c->bid + units > c->limit ) {
			lock_fn();
			c->page = gc_allocator_evac_open_line_page_locked(oc, page_kind);
			unlock_fn();
			c->bid = c->page->alloc.first_block;
			c->limit = c->page->block_count;
		}
		int bid = c->bid;
		c->bid = bid + units;
		gc_lines_set_units(c->page, bid, units);
		*out_page = c->page;
		*out_bid = bid;
		*size = sz;
		return c->page->base + (size_t)bid * GC_SIZES[GC_LINES_PART];
	}
#endif
	int bytes = *size + ((-*size) & (GC_ALIGN - 1));
	if( bytes <= GC_SIZES[GC_FIXED_PARTS-1] && page_kind != MEM_KIND_FINALIZER ) {
		int part = GC_FIXED_PART(bytes), block = GC_SIZES[part];
		gc_evac_cursor *run = gc_evac_runs + (size_t)tid * GC_PAGE_SLOTS + GC_PID(oc, part, page_kind);
		if( run->bid == run->limit ) {
			int got = 0;
			lock_fn();
			gc_alloc_for_evacuation = true;
			void *first = gc_allocator_alloc_run(oc, part, page_kind, GC_EVAC_RUN_BYTES / block, &got, true);
			gc_alloc_for_evacuation = false;
			run->page = GC_GET_PAGE(first);
			run->bid = gc_allocator_get_block_id(run->page, first);
			run->limit = run->bid + got;
			unlock_fn();
		}
		*out_page = run->page;
		*out_bid = run->bid;
		*size = block;
		return gc_allocator_block(run->page, run->bid++);
	}
	lock_fn();
	gc_alloc_for_evacuation = true;
	void *ptr = gc_allocator_alloc(size, page_kind, oc);
	gc_alloc_for_evacuation = false;
	if( ptr ) {
		gc_pheader *dp = GC_GET_PAGE(ptr);
		*out_page = dp;
		*out_bid = gc_allocator_get_block_id(dp, ptr);
	}
	unlock_fn();
	return ptr;
}

static void gc_allocator_evac_end( void ) {
	memset(gc_evac_cursors, 0, sizeof(gc_evac_cursors));
	// the blocks left of the runs were never marked, so the pages' next flush frees them
	free(gc_evac_runs);
	gc_evac_runs = NULL;
	for(int pid=0;pid<GC_PAGE_SLOTS;pid++) {
		gc_pheader *evac = gc_pages[pid];
		gc_pheader *old = gc_evac_saved_pages[pid];
		gc_evac_saved_pages[pid] = NULL;
		if( evac ) {
			gc_pheader *tail = evac;
			while( true ) {
				tail->alloc.need_flush = true;
				tail->alloc.allocated = 0;
				tail->alloc.live_lines = GC_LIVE_LINES_UNKNOWN;
				tail->alloc.was_empty = 0;
				if( !tail->next_page ) break;
				tail = tail->next_page;
			}
			tail->next_page = old;
			if( old ) old->prev_page = tail;
			gc_pages[pid] = evac;
		} else {
			gc_pages[pid] = old;
		}
		gc_free_pages[pid] = gc_pages[pid];
		gc_short_pages[pid] = GC_PID_PART(pid) == GC_LINES_PART ? NULL : gc_pages[pid];
		gc_line_fresh[pid] = NULL;
	}
}

static HL_INLINE int gc_allocator_evac_slots( void ) {
	return GC_PAGE_SLOTS;
}

static HL_INLINE gc_pheader *gc_allocator_evac_saved_head( int pid ) {
	return gc_evac_saved_pages[pid];
}

static HL_INLINE bool gc_allocator_is_block_start( gc_pheader *ph, void *ptr ) {
#ifdef HL_GC_LINES
	if( ph->alloc.starts ) {
		size_t off = (size_t)((unsigned char*)ptr - ph->base);
		if( off & (GC_ALIGN - 1) ) return false;
		int bid = (int)(off >> GC_ALIGN_BITS);
		return bid >= ph->alloc.first_block && bid < ph->block_count && gc_lines_has_start(ph, bid);
	}
#endif
	return gc_allocator_get_block_id(ph, ptr) >= 0;
}

// Collects emptied candidate line pages whose physical RAM should be dropped immediately via
// parallel madvise(MADV_DONTNEED) before mutators resume; the async sweeper unmaps excess VA.

static HL_INLINE bool gc_allocator_is_line_page( gc_pheader *ph ) {
#ifdef HL_GC_LINES
	return ph->alloc.starts != NULL;
#else
	(void)ph;
	return false;
#endif
}

static HL_INLINE bool gc_allocator_line_stats( gc_pheader *ph, int *out_live_lines, int *out_usable_lines ) {
#ifdef HL_GC_LINES
	if( !ph->alloc.starts ) return false;
	unsigned short ll = ph->alloc.live_lines;
	if( ll == GC_LIVE_LINES_UNKNOWN || ll == 0 ) return false;
	int usable = (ph->block_count - ph->alloc.first_block) >> GC_LINE_GRANULE_BITS;
	if( usable <= 0 ) return false;
	int live = (int)ll;
	if( live > usable ) live = usable;
	*out_live_lines = live;
	*out_usable_lines = usable;
	return true;
#else
	(void)ph; (void)out_live_lines; (void)out_usable_lines;
	return false;
#endif
}

static HL_INLINE int gc_allocator_evac_resolve( gc_pheader *page, void *p, void **out_old_ptr, ptrdiff_t *out_off ) {
#ifdef HL_GC_LINES
	if( page->alloc.starts ) {
		int offset = (int)((unsigned char*)p - page->base);
		if( (offset & (GC_ALIGN - 1)) == 0 ) {
			int bid = offset >> GC_ALIGN_BITS;
			if( bid < page->alloc.first_block || bid >= page->block_count ) return -1;
			if( gc_lines_has_start(page, bid) ) {
				*out_old_ptr = p;
				*out_off = 0;
				return bid;
			}
			if( page->page_kind != MEM_KIND_NOPTR ) return -1;
			bid = gc_lines_block_holding(page, bid);
			if( bid < 0 ) return -1;
			void *base = page->base + ((size_t)bid << GC_ALIGN_BITS);
			*out_old_ptr = base;
			*out_off = (char*)p - (char*)base;
			return bid;
		}
		if( page->page_kind != MEM_KIND_NOPTR ) return -1;
		int bid = gc_lines_block_holding(page, offset >> GC_ALIGN_BITS);
		if( bid < 0 ) return -1;
		void *base = page->base + ((size_t)bid << GC_ALIGN_BITS);
		*out_old_ptr = base;
		*out_off = (char*)p - (char*)base;
		return bid;
	}
#endif
	int bid = gc_allocator_get_block_id(page, p);
	if( bid >= 0 ) {
		*out_old_ptr = p;
		*out_off = 0;
		return bid;
	}
	if( page->page_kind != MEM_KIND_NOPTR ) return -1;
	bid = gc_allocator_block_holding(page, (size_t)((unsigned char*)p - page->base));
	if( bid < 0 ) return -1;
	void *base = gc_allocator_block(page, bid);
	*out_old_ptr = base;
	*out_off = (char*)p - (char*)base;
	return bid;
}

// Fast Pass 3 check: true iff `p` is a valid block start on candidate page `tp` whose mark bit was cleared (moved).
static HL_INLINE bool gc_allocator_evac_is_moved( gc_pheader *tp, void *p, bool precise ) {
#ifdef HL_GC_LINES
	if( tp->alloc.starts ) {
		int offset = (int)((unsigned char*)p - tp->base);
		if( offset & (GC_ALIGN - 1) ) return false;
		int tbid = offset >> GC_ALIGN_BITS;
		if( tbid < tp->alloc.first_block || tbid >= tp->block_count ) return false;
		if( (tp->bmp[tbid >> 3] & (1 << (tbid & 7))) != 0 ) return false;
		if( (!precise || tp->page_kind != MEM_KIND_DYNAMIC) && !gc_lines_has_start(tp, tbid) ) return false;
		return true;
	}
#endif
	(void)precise;
	int tbid = gc_allocator_get_block_id(tp, p);
	return tbid >= 0 && (tp->bmp[tbid >> 3] & (1 << (tbid & 7))) == 0;
}
