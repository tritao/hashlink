/*
	Included by allocator.c. Line pages: blocks of any size up to GC_LINES_MAX in the same page, reclaimed a line at a time.

	A line page's blocks are granules of GC_ALIGN bytes, so a block id is a granule and the page's mark bits are per granule,
	as for every page. A block's extent is in an interleaved per-line header table at the front of the page (`gc_line_meta`
	at `ph->base`, one entry per 128-byte line holding both `starts` and `ends` bits in a single 32-bit word on 64-bit).
	Keeping `starts` and `ends` in the same word lets small allocations mark both in one cache line (one 32-bit OR when the
	block fits inside a line) and lets the mark loop read `ends` from the same cache line as `starts`.

	The sweep (gc_lines_flush) walks the marked blocks of the page: an unmarked one loses its bits, and a marked one keeps
	every line of GC_LINE_BYTES it touches. The lines no marked block touches are the page's free runs, which allocation
	takes from. A free granule has no start bit, so a stale word that points into a free run marks nothing.

	HL_GC_LINES routes allocations to line pages (allocator.c, GC_LINES_KIND); without it none are made. With
	HL_GC_LINES_VERIFY=1, every sweep of a line page checks its bitmaps: each start has its end before the next start, no
	end lacks its start, a mark lies only on a block's first granule, and no free run holds a block.
*/

#define GC_LINE_BITS		7
#define GC_LINE_BYTES		(1 << GC_LINE_BITS)
#define GC_LINE_GRANULE_BITS	(GC_LINE_BITS - GC_ALIGN_BITS)
#define GC_LINE_GRANULES	(1 << GC_LINE_GRANULE_BITS)
#define GC_LINES_PER_PAGE	(GC_PAGE_SIZE >> GC_LINE_BITS)
// The largest block a line page holds; larger ones go to the variable and large pages.
#define GC_LINES_MAX		8192
// The kinds HL_GC_LINES routes to line pages: all kinds (DYNAMIC, RAW, NOPTR, FINALIZER).
#define GC_LINES_KIND(kind)	1

#ifdef HL_64
typedef uint16_t gc_line_bits;
#else
typedef uint32_t gc_line_bits;
#endif

typedef struct {
	gc_line_bits starts;
	gc_line_bits ends;
} gc_line_meta;

#define GC_LINES_META_BYTES	(GC_LINES_PER_PAGE * (int)sizeof(gc_line_meta))
// Non-zero marker passed in hl_jit_alloc_data.line_bitmap_bytes to signal interleaved line-meta layout.
#define GC_LINES_BITMAP_BYTES	GC_LINES_META_BYTES
#define GC_LIVE_LINES_UNKNOWN	0xFFFFu

static int gc_lines_verify = -1;

static HL_INLINE bool gc_lines_page( gc_pheader *ph ) {
	return ph->alloc.starts != NULL;
}

#if defined(HL_VCC)
static HL_INLINE int gc_ctz32( uint32_t x ) {
	unsigned long index;
	_BitScanForward(&index,x);
	return (int)index;
}
#else
#	define gc_ctz32(x) __builtin_ctz(x)
#endif

static HL_INLINE bool gc_bit_get( const unsigned char *bits, int i ) {
	return (bits[i>>3] >> (i&7)) & 1;
}

static HL_INLINE void gc_bit_set( unsigned char *bits, int i ) {
	bits[i>>3] |= (unsigned char)(1 << (i&7));
}

static HL_INLINE bool gc_lines_has_start( const gc_pheader *ph, int bid ) {
	const gc_line_meta *meta = (const gc_line_meta*)ph->base;
	return (meta[bid >> GC_LINE_GRANULE_BITS].starts & ((gc_line_bits)1u << (bid & (GC_LINE_GRANULES - 1)))) != 0;
}

static HL_INLINE bool gc_lines_has_end( const gc_pheader *ph, int bid ) {
	const gc_line_meta *meta = (const gc_line_meta*)ph->base;
	return (meta[bid >> GC_LINE_GRANULE_BITS].ends & ((gc_line_bits)1u << (bid & (GC_LINE_GRANULES - 1)))) != 0;
}

// The first set start bit at or after `from` and before `limit`, or `limit`.
static int gc_lines_next_start( const gc_pheader *ph, int from, int limit ) {
	const gc_line_meta *meta = (const gc_line_meta*)ph->base;
	int line = from >> GC_LINE_GRANULE_BITS;
	int g = from & (GC_LINE_GRANULES - 1);
	int max_line = (limit + GC_LINE_GRANULES - 1) >> GC_LINE_GRANULE_BITS;
	if( line < max_line ) {
		uint32_t w = (uint32_t)meta[line].starts >> g;
		if( w ) {
			int found = from + gc_ctz32(w);
			return found < limit ? found : limit;
		}
		line++;
	}
	while( line < max_line ) {
		uint32_t w = (uint32_t)meta[line].starts;
		if( w ) {
			int found = (line << GC_LINE_GRANULE_BITS) + gc_ctz32(w);
			return found < limit ? found : limit;
		}
		line++;
	}
	return limit;
}

// The first set end bit at or after `from` and before `limit`, or `limit`.
static int gc_lines_next_end( const gc_pheader *ph, int from, int limit ) {
	const gc_line_meta *meta = (const gc_line_meta*)ph->base;
	int line = from >> GC_LINE_GRANULE_BITS;
	int g = from & (GC_LINE_GRANULES - 1);
	int max_line = (limit + GC_LINE_GRANULES - 1) >> GC_LINE_GRANULE_BITS;
	if( line < max_line ) {
		uint32_t w = (uint32_t)meta[line].ends >> g;
		if( w ) {
			int found = from + gc_ctz32(w);
			return found < limit ? found : limit;
		}
		line++;
	}
	while( line < max_line ) {
		uint32_t w = (uint32_t)meta[line].ends;
		if( w ) {
			int found = (line << GC_LINE_GRANULE_BITS) + gc_ctz32(w);
			return found < limit ? found : limit;
		}
		line++;
	}
	return limit;
}

// The last set start bit at or before `from` and not before `lowest`, or -1.
static int gc_lines_prev_start( const gc_pheader *ph, int from, int lowest ) {
	while( from >= lowest ) {
		if( gc_lines_has_start(ph,from) ) return from;
		from--;
	}
	return -1;
}

// Lays out a new line page: its interleaved line-meta table first, then its blocks from the first whole line after it.
static int gc_lines_layout( gc_pheader *ph ) {
	gc_allocator_page_data *p = &ph->alloc;
	if( ph->page_size != GC_PAGE_SIZE )
		hl_fatal("GC line page must be GC_PAGE_SIZE");
	p->starts = ph->base;
	p->ends = NULL;
	p->live_lines = GC_LIVE_LINES_UNKNOWN;
	p->was_empty = 0;
	MZERO(p->starts,GC_LINES_META_BYTES);
	int start_pos = GC_LINES_META_BYTES;
	return start_pos + ((-start_pos) & (GC_LINE_BYTES - 1));
}

// Marks the start and end bits of a block of `block` bytes at `ptr` in a fixed 64 KB line page.
// Used by thread allocation buffers without the global lock: each TLAB run is line-aligned, so each thread owns
// disjoint `gc_line_meta` entries.
static HL_INLINE void gc_lines_mark_extent( unsigned char *ptr, int block ) {
	uintptr_t raw = (uintptr_t)ptr;
	gc_line_meta *meta = (gc_line_meta*)(raw & ~(uintptr_t)(GC_PAGE_SIZE - 1));
	unsigned int bid = (unsigned int)(raw & (GC_PAGE_SIZE - 1)) >> GC_ALIGN_BITS;
	unsigned int line = bid >> GC_LINE_GRANULE_BITS;
	unsigned int g = bid & (GC_LINE_GRANULES - 1);
	unsigned int units = (unsigned int)block >> GC_ALIGN_BITS;
#ifdef HL_64
	unsigned int e = g + units - 1;
	if( e < GC_LINE_GRANULES ) {
		((uint32_t*)meta)[line] |= (1u << g) | (1u << (16 + e));
		return;
	}
#endif
	meta[line].starts |= (gc_line_bits)((gc_line_bits)1u << g);
	unsigned int ebid = bid + units - 1;
	meta[ebid >> GC_LINE_GRANULE_BITS].ends |= (gc_line_bits)((gc_line_bits)1u << (ebid & (GC_LINE_GRANULES - 1)));
}

// Fast path when `bid` is already known to be a valid block start (e.g. during mark): checks the block's own line inline.
static HL_INLINE int gc_lines_units_fast( gc_pheader *ph, int bid ) {
	const gc_line_meta *meta = (const gc_line_meta*)ph->base;
	int line = bid >> GC_LINE_GRANULE_BITS;
	int g = bid & (GC_LINE_GRANULES - 1);
	uint32_t ew = (uint32_t)meta[line].ends >> g;
	if( ew ) return gc_ctz32(ew) + 1;
	int end = gc_lines_next_end(ph,(line + 1) << GC_LINE_GRANULE_BITS,ph->block_count);
	if( end >= ph->block_count ) hl_fatal("GC line page: a block has no end");
	return end - bid + 1;
}

// The granules of the block starting at `bid`, or 0 when none starts there.
static HL_INLINE int gc_lines_units( gc_pheader *ph, int bid ) {
	if( !gc_lines_has_start(ph,bid) ) return 0;
	return gc_lines_units_fast(ph,bid);
}

static HL_INLINE void gc_lines_set_units( gc_pheader *ph, int bid, int units ) {
	gc_line_meta *meta = (gc_line_meta*)ph->base;
	meta[bid >> GC_LINE_GRANULE_BITS].starts |= (gc_line_bits)((gc_line_bits)1u << (bid & (GC_LINE_GRANULES - 1)));
	int ebid = bid + units - 1;
	meta[ebid >> GC_LINE_GRANULE_BITS].ends |= (gc_line_bits)((gc_line_bits)1u << (ebid & (GC_LINE_GRANULES - 1)));
}

static HL_INLINE void gc_lines_clear_units( gc_pheader *ph, int bid, int units ) {
	gc_line_meta *meta = (gc_line_meta*)ph->base;
	meta[bid >> GC_LINE_GRANULE_BITS].starts &= (gc_line_bits)~((gc_line_bits)1u << (bid & (GC_LINE_GRANULES - 1)));
	int ebid = bid + units - 1;
	meta[ebid >> GC_LINE_GRANULE_BITS].ends &= (gc_line_bits)~((gc_line_bits)1u << (ebid & (GC_LINE_GRANULES - 1)));
}

// The block holding granule `bid`, or -1 when it lies in no block.
static int gc_lines_block_holding( gc_pheader *ph, int bid ) {
	int lowest = bid - (GC_LINES_MAX >> GC_ALIGN_BITS) + 1;
	if( lowest < ph->alloc.first_block ) lowest = ph->alloc.first_block;
	int start = gc_lines_prev_start(ph,bid,lowest);
	if( start < 0 || start + gc_lines_units(ph,start) <= bid ) return -1;
	return start;
}

// Fast count of lines holding at least one marked block start in `ph->bmp` (used before bmp is zeroed).
static unsigned short gc_lines_count_live_from_bmp( gc_pheader *ph ) {
	const unsigned char *bmp = ph->bmp;
	if( !bmp ) return GC_LIVE_LINES_UNKNOWN;
	int first_line = ph->alloc.first_block >> GC_LINE_GRANULE_BITS;
	int lines = ph->block_count >> GC_LINE_GRANULE_BITS;
	int live = 0;
	int l = first_line;
	while( l < lines ) {
#ifdef HL_64
		if( (l & 3) == 0 && l + 4 <= lines ) {
			uint64_t bm4;
			memcpy(&bm4, bmp + l * 2, 8);
			if( bm4 == 0 ) {
				l += 4;
				continue;
			}
		}
#endif
		gc_line_bits m;
		memcpy(&m, bmp + l * (int)sizeof(gc_line_bits), sizeof(gc_line_bits));
		if( m ) live++;
		l++;
	}
	return (unsigned short)live;
}

static void gc_lines_check( bool ok, gc_pheader *ph, const char *what ) {
	if( !ok ) hl_fatal2("GC line page %p: %s",(void*)ph->base,what);
}

/*
	Sweeps a line page that the last mark has set the bits of: an unmarked block loses its extent, and the runs of lines no
	marked block touches are appended to `fl`.
*/
static void gc_lines_flush( gc_pheader *ph, gc_freelist *fl ) {
	gc_allocator_page_data *p = &ph->alloc;
	int count = ph->block_count, first = p->first_block;
	int lines = count >> GC_LINE_GRANULE_BITS;
	int first_line = first >> GC_LINE_GRANULE_BITS;
	unsigned char live[(GC_LINES_PER_PAGE + 7) / 8];
	if( lines > GC_LINES_PER_PAGE ) hl_fatal("GC line page too large");
	if( gc_lines_verify < 0 ) {
		const char *verify = getenv("HL_GC_LINES_VERIFY");
		gc_lines_verify = verify && strcmp(verify,"1") == 0;
	}
	MZERO(live,(lines + 7) >> 3);
	unsigned char *bmp = ph->bmp;
	gc_line_meta *meta = (gc_line_meta*)ph->base;
	if( !gc_lines_verify ) {
		if( !bmp ) {
			MZERO(meta,GC_LINES_META_BYTES);
		} else {
			gc_line_bits new_ends[GC_LINES_PER_PAGE];
			MZERO(new_ends,sizeof(new_ends));
			int l = first_line;
			while( l < lines ) {
#ifdef HL_64
				if( (l & 3) == 0 && l + 4 <= lines ) {
					uint64_t bm4;
					memcpy(&bm4,bmp + l * 2,8);
					if( bm4 == 0 ) {
						meta[l].starts = 0;
						meta[l + 1].starts = 0;
						meta[l + 2].starts = 0;
						meta[l + 3].starts = 0;
						l += 4;
						continue;
					}
				}
#endif
				gc_line_bits m;
				memcpy(&m,bmp + l * (int)sizeof(gc_line_bits),sizeof(gc_line_bits));
				m &= meta[l].starts;
				if( !m ) {
					meta[l].starts = 0;
					l++;
					continue;
				}
				meta[l].starts = m;
				gc_bit_set(live,l);
				gc_line_bits orig_ends = meta[l].ends;
				gc_line_bits line_ends = 0;
				uint32_t bits = (uint32_t)m;
				while( bits ) {
					int g = gc_ctz32(bits);
					bits &= bits - 1;
					uint32_t ew = (uint32_t)orig_ends >> g;
					if( ew ) {
						line_ends |= (gc_line_bits)((gc_line_bits)1u << (g + gc_ctz32(ew)));
					} else {
						int end = gc_lines_next_end(ph,(l + 1) << GC_LINE_GRANULE_BITS,count);
						if( end >= count ) hl_fatal("GC line page: a block has no end");
						int el = end >> GC_LINE_GRANULE_BITS;
						new_ends[el] |= (gc_line_bits)((gc_line_bits)1u << (end & (GC_LINE_GRANULES - 1)));
						for(int k=l + 1;k<=el;k++) gc_bit_set(live,k);
					}
				}
				if( line_ends ) new_ends[l] |= line_ends;
				l++;
			}
			for(int k=first_line;k<lines;k++) meta[k].ends = new_ends[k];
		}
	} else {
		int bid = gc_lines_next_start(ph,first,count);
		while( bid < count ) {
			int end = gc_lines_next_end(ph,bid,count);
			if( end >= count ) hl_fatal("GC line page: a block has no end");
			int next = gc_lines_next_start(ph,bid + 1,count);
			gc_lines_check(next > end,ph,"a block starts inside another");
			if( bmp && gc_bit_get(bmp,bid) ) {
				for(int line=bid >> GC_LINE_GRANULE_BITS;line<=end >> GC_LINE_GRANULE_BITS;line++) gc_bit_set(live,line);
			} else {
				gc_lines_clear_units(ph,bid,end - bid + 1);
			}
			bid = next;
		}
	}
	int run = -1;
	int line = first_line;
	int free_lines = 0;
	while( line < lines ) {
		if( (line & 63) == 0 && line + 64 <= lines ) {
			uint64_t w;
			memcpy(&w,live + (line >> 3),8);
			if( w == 0 ) {
				if( run < 0 ) run = line;
				free_lines += 64;
				line += 64;
				continue;
			}
			if( w == ~0ULL ) {
				if( run >= 0 ) {
					freelist_append(fl,run << GC_LINE_GRANULE_BITS,(line - run) << GC_LINE_GRANULE_BITS);
					run = -1;
				}
				line += 64;
				continue;
			}
		}
		bool free = !gc_bit_get(live,line);
		if( free ) {
			free_lines++;
			if( run < 0 ) run = line;
		} else if( run >= 0 ) {
			freelist_append(fl,run << GC_LINE_GRANULE_BITS,(line - run) << GC_LINE_GRANULE_BITS);
			run = -1;
		}
		line++;
	}
	if( run >= 0 )
		freelist_append(fl,run << GC_LINE_GRANULE_BITS,(lines - run) << GC_LINE_GRANULE_BITS);
	// Skip recycling nearly-full pages (>98.4% live, <1 KB free) so TLABs don't scatter across dense pages.
	p->live_lines = (unsigned short)((lines - first_line) - free_lines);
	if( free_lines < 8 )
		fl->count = fl->current;
	if( !gc_lines_verify ) return;
	// the ends left are those of the blocks left, a mark lies only on a block's start, and the free runs hold no block
	int starts = 0, ends = 0;
	for(int i=first;i<count;i++) {
		if( gc_lines_has_start(ph,i) ) starts++;
		if( gc_lines_has_end(ph,i) ) ends++;
		if( bmp && gc_bit_get(bmp,i) ) gc_lines_check(gc_lines_has_start(ph,i),ph,"a mark on no block's start");
	}
	gc_lines_check(starts == ends,ph,"an end without its start");
	for(int k=fl->current;k<fl->count;k++) {
		gc_fl *c = GET_FL(fl,k);
		gc_lines_check(gc_lines_next_start(ph,c->pos,c->pos + c->count) == (int)(c->pos + c->count),ph,"a block in a free run");
		gc_lines_check(gc_lines_next_end(ph,c->pos,c->pos + c->count) == (int)(c->pos + c->count),ph,"a block end in a free run");
	}
}

#ifdef HL_GC_LINES
#if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
#include <unistd.h>
#endif

static HL_INLINE int gc_clz32( uint32_t x ) {
#ifdef HL_VCC
	unsigned long idx;
	_BitScanReverse(&idx, x);
	return 31 - (int)idx;
#else
	return __builtin_clz(x);
#endif
}

// Return OS-page-aligned dead runs inside a partially-live line page to the OS (MADV_DONTNEED / MEM_RESET).
// Safe to call under gc_global_lock when p->need_flush is true (no mutator is allocating into ph).
static void gc_lines_decommit_free_pages( gc_pheader *ph ) {
	if( !ph->bmp || ph->released ) return;
	static int os_lines = 0;
	if( !os_lines ) {
#if defined(HL_WIN)
		size_t psz = 4096;
#elif defined(HL_CONSOLE) || defined(HL_EMSCRIPTEN)
		size_t psz = 0;
#else
		long psz_l = sysconf(_SC_PAGESIZE);
		size_t psz = psz_l > 0 ? (size_t)psz_l : 4096;
#endif
		os_lines = (psz >= (1u << GC_LINE_BITS) && (psz & (psz - 1)) == 0) ? (int)(psz >> GC_LINE_BITS) : -1;
	}
	if( os_lines <= 0 ) return;
	int count = ph->block_count;
	int lines = count >> GC_LINE_GRANULE_BITS;
	int first_line = ph->alloc.first_block >> GC_LINE_GRANULE_BITS;
	int os_start = (first_line + os_lines - 1) & ~(os_lines - 1);
	if( os_start + os_lines > lines ) return;

	unsigned char *bmp = ph->bmp;
	gc_line_meta *meta = (gc_line_meta*)ph->base;
	int live_until = -1;

	// Check if any marked block in the initial partial OS page (which also holds meta) spans into os_start.
	for(int l = first_line; l < os_start; l++) {
		gc_line_bits m;
		memcpy(&m, bmp + l * (int)sizeof(gc_line_bits), sizeof(gc_line_bits));
		m &= meta[l].starts;
		if( !m ) continue;
		gc_line_bits orig_ends = meta[l].ends;
		if( !orig_ends || (uint32_t)m >= (2u << (31 - gc_clz32((uint32_t)orig_ends))) ) {
			int end = gc_lines_next_end(ph, (l + 1) << GC_LINE_GRANULE_BITS, count);
			if( end < count ) {
				int el = end >> GC_LINE_GRANULE_BITS;
				if( el > live_until ) live_until = el;
			}
		}
	}

	int run_start = -1;
	for(int L = os_start; L + os_lines <= lines; L += os_lines) {
		uint64_t any = 0;
		const unsigned char *bp = bmp + L * (int)sizeof(gc_line_bits);
		int nwords = (os_lines * (int)sizeof(gc_line_bits)) / 8;
		for(int w = 0; w < nwords; w++) {
			uint64_t v;
			memcpy(&v, bp + w * 8, 8);
			any |= v;
		}
		if( any == 0 && live_until < L ) {
			if( run_start < 0 ) run_start = L;
			continue;
		}
		if( run_start >= 0 ) {
			gc_release_range(ph->base + ((size_t)run_start << GC_LINE_BITS), (size_t)(L - run_start) << GC_LINE_BITS);
			run_start = -1;
		}
		if( any != 0 ) {
			for(int l = L; l < L + os_lines; l++) {
				gc_line_bits m;
				memcpy(&m, bmp + l * (int)sizeof(gc_line_bits), sizeof(gc_line_bits));
				m &= meta[l].starts;
				if( !m ) continue;
				gc_line_bits orig_ends = meta[l].ends;
				if( !orig_ends || (uint32_t)m >= (2u << (31 - gc_clz32((uint32_t)orig_ends))) ) {
					int end = gc_lines_next_end(ph, (l + 1) << GC_LINE_GRANULE_BITS, count);
					if( end < count ) {
						int el = end >> GC_LINE_GRANULE_BITS;
						if( el > live_until ) live_until = el;
					}
				}
			}
		}
	}
	if( run_start >= 0 ) {
		int end_l = (lines & ~(os_lines - 1));
		if( end_l > run_start )
			gc_release_range(ph->base + ((size_t)run_start << GC_LINE_BITS), (size_t)(end_l - run_start) << GC_LINE_BITS);
	}
}
#endif
