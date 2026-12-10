/*
	Included by allocator.c. Line pages: blocks of any size up to GC_LINES_MAX in the same page, reclaimed a line at a time.

	A line page's blocks are granules of GC_ALIGN bytes, so a block id is a granule and the page's mark bits are per granule,
	as for every page. A block's extent is in two bitmaps at the front of the page instead of a size per granule: its first
	granule has its bit in `starts`, its last one in `ends`. The sweep (gc_lines_flush) walks the blocks that start in the
	page: an unmarked one loses its bits, and a marked one keeps every line of GC_LINE_BYTES it touches. The lines no marked
	block touches are the page's free runs, which allocation takes from as it takes a variable page's. A free granule has no
	start bit, so a stale word that points into a free run marks nothing.

	HL_GC_LINES routes allocations to line pages (allocator.c, GC_LINES_KIND); without it none are made. With
	HL_GC_LINES_VERIFY=1, every sweep of a line page checks its bitmaps: each start has its end before the next start, no
	end lacks its start, a mark lies only on a block's first granule, and no free run holds a block.
*/

#define GC_LINE_BITS		7
#define GC_LINE_BYTES		(1 << GC_LINE_BITS)
#define GC_LINE_GRANULES	(GC_LINE_BYTES >> GC_ALIGN_BITS)
// The largest block a line page holds; larger ones go to the variable and large pages.
#define GC_LINES_MAX		8192
// The bytes each of a fixed 64 KB line page's two bitmaps takes (a bit per granule).
#define GC_LINES_BITMAP_BYTES	((GC_PAGE_SIZE >> GC_ALIGN_BITS) >> 3)
// The kinds HL_GC_LINES routes to line pages: all kinds (DYNAMIC, RAW, NOPTR, FINALIZER).
#define GC_LINES_KIND(kind)	1

static int gc_lines_verify = -1;

static HL_INLINE bool gc_lines_page( gc_pheader *ph ) {
	return ph->alloc.starts != NULL;
}

#if defined(HL_VCC)
static HL_INLINE int gc_ctz64( uint64_t x ) {
	unsigned long index;
	_BitScanForward64(&index,x);
	return (int)index;
}
#else
#	define gc_ctz64(x) __builtin_ctzll(x)
#endif

static HL_INLINE bool gc_bit_get( const unsigned char *bits, int i ) {
	return (bits[i>>3] >> (i&7)) & 1;
}

static HL_INLINE void gc_bit_set( unsigned char *bits, int i ) {
	bits[i>>3] |= (unsigned char)(1 << (i&7));
}

static HL_INLINE void gc_bit_clear( unsigned char *bits, int i ) {
	bits[i>>3] &= (unsigned char)~(1 << (i&7));
}

// The first set bit at or after `from` and before `limit`, or `limit`. The bitmap holds whole 64-bit words.
static int gc_bits_next( const unsigned char *bits, int from, int limit ) {
	while( from < limit ) {
		uint64_t word;
		memcpy(&word,bits + ((from >> 6) << 3),8);
		word >>= from & 63;
		if( word ) {
			int found = from + gc_ctz64(word);
			return found < limit ? found : limit;
		}
		from = (from | 63) + 1;
	}
	return limit;
}

// The last set bit at or before `from` and not before `lowest`, or -1.
static int gc_bits_prev( const unsigned char *bits, int from, int lowest ) {
	while( from >= lowest ) {
		if( gc_bit_get(bits,from) ) return from;
		from--;
	}
	return -1;
}

// The bytes each of a line page's two bitmaps takes: a bit per granule, in whole 64-bit words.
static HL_INLINE int gc_lines_bitmap_bytes( int granules ) {
	return ((granules + 63) >> 6) << 3;
}

// Lays out a new line page: its bitmaps first, then its blocks from the first whole line after them.
static int gc_lines_layout( gc_pheader *ph ) {
	gc_allocator_page_data *p = &ph->alloc;
	int bytes = gc_lines_bitmap_bytes(ph->block_count);
	if( ph->page_size != GC_PAGE_SIZE || bytes != GC_LINES_BITMAP_BYTES )
		hl_fatal("GC line page must be GC_PAGE_SIZE");
	p->starts = ph->base;
	p->ends = ph->base + bytes;
	MZERO(p->starts,bytes * 2);
	int start_pos = bytes * 2;
	return start_pos + ((-start_pos) & (GC_LINE_BYTES - 1));
}

// Marks the start and end bits of a block of `block` bytes at `ptr` in a fixed 64 KB line page.
// Used by thread allocation buffers without the global lock: each TLAB run is line-aligned, so no two threads share a bitmap byte.
static HL_INLINE void gc_lines_mark_extent( unsigned char *ptr, int block ) {
	uintptr_t raw = (uintptr_t)ptr;
	unsigned char *base = (unsigned char*)(raw & ~(uintptr_t)(GC_PAGE_SIZE - 1));
	unsigned int bid = (unsigned int)(raw & (GC_PAGE_SIZE - 1)) >> GC_ALIGN_BITS;
	unsigned int ebid = bid + ((unsigned int)block >> GC_ALIGN_BITS) - 1;
	base[bid >> 3] |= (unsigned char)(1u << (bid & 7));
	base[GC_LINES_BITMAP_BYTES + (ebid >> 3)] |= (unsigned char)(1u << (ebid & 7));
}

// Fast path when `bid` is already known to be a valid block start (e.g. during mark): checks the first 64-bit word inline.
static HL_INLINE int gc_lines_units_fast( gc_pheader *ph, int bid ) {
	const unsigned char *ends = ph->alloc.ends;
	uint64_t word;
	memcpy(&word,ends + ((bid >> 6) << 3),8);
	word >>= bid & 63;
	if( word ) return gc_ctz64(word) + 1;
	int end = gc_bits_next(ends,(bid | 63) + 1,ph->block_count);
	if( end >= ph->block_count ) hl_fatal("GC line page: a block has no end");
	return end - bid + 1;
}

// The granules of the block starting at `bid`, or 0 when none starts there.
static HL_INLINE int gc_lines_units( gc_pheader *ph, int bid ) {
	gc_allocator_page_data *p = &ph->alloc;
	if( !gc_bit_get(p->starts,bid) ) return 0;
	return gc_lines_units_fast(ph,bid);
}

static HL_INLINE void gc_lines_set_units( gc_pheader *ph, int bid, int units ) {
	gc_bit_set(ph->alloc.starts,bid);
	gc_bit_set(ph->alloc.ends,bid + units - 1);
}

static HL_INLINE void gc_lines_clear_units( gc_pheader *ph, int bid, int units ) {
	gc_bit_clear(ph->alloc.starts,bid);
	gc_bit_clear(ph->alloc.ends,bid + units - 1);
}

// The block holding granule `bid`, or -1 when it lies in no block.
static int gc_lines_block_holding( gc_pheader *ph, int bid ) {
	int lowest = bid - (GC_LINES_MAX >> GC_ALIGN_BITS) + 1;
	if( lowest < ph->alloc.first_block ) lowest = ph->alloc.first_block;
	int start = gc_bits_prev(ph->alloc.starts,bid,lowest);
	if( start < 0 || start + gc_lines_units(ph,start) <= bid ) return -1;
	return start;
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
	int lines = count / GC_LINE_GRANULES;
	unsigned char live[(GC_PAGE_SIZE / GC_LINE_GRANULES + 7) / 8];
	if( lines > (int)sizeof(live) * 8 ) hl_fatal("GC line page too large");
	if( gc_lines_verify < 0 ) {
		const char *verify = getenv("HL_GC_LINES_VERIFY");
		gc_lines_verify = verify && strcmp(verify,"1") == 0;
	}
	MZERO(live,(lines + 7) >> 3);
	unsigned char *bmp = ph->bmp;
	if( !gc_lines_verify ) {
		int bytes = GC_LINES_BITMAP_BYTES;
		if( !bmp ) {
			MZERO(p->starts,bytes * 2);
		} else {
			unsigned char new_ends[GC_LINES_BITMAP_BYTES];
			MZERO(new_ends,bytes);
			int words = count >> 6;
			int first_word = first >> 6;
			if( first_word > 0 ) MZERO(p->starts,first_word << 3);
			for(int w=first_word;w<words;w++) {
				uint64_t m, st;
				memcpy(&m,bmp + (w << 3),8);
				memcpy(&st,p->starts + (w << 3),8);
				m &= st;
				int base_bid = w << 6;
				if( base_bid < first ) m &= ~((1ULL << (first - base_bid)) - 1);
				memcpy(p->starts + (w << 3),&m,8);
				while( m ) {
					int bid = base_bid + gc_ctz64(m);
					m &= m - 1;
					int end = bid + gc_lines_units_fast(ph,bid) - 1;
					gc_bit_set(new_ends,end);
					int l0 = bid / GC_LINE_GRANULES, l1 = end / GC_LINE_GRANULES;
					gc_bit_set(live,l0);
					if( l1 != l0 ) {
						for(int line=l0 + 1;line<=l1;line++) gc_bit_set(live,line);
					}
				}
			}
			memcpy(p->ends,new_ends,bytes);
		}
	} else {
		int bid = gc_bits_next(p->starts,first,count);
		while( bid < count ) {
			int end = gc_bits_next(p->ends,bid,count);
			if( end >= count ) hl_fatal("GC line page: a block has no end");
			int next = gc_bits_next(p->starts,bid + 1,count);
			gc_lines_check(next > end,ph,"a block starts inside another");
			if( bmp && gc_bit_get(bmp,bid) ) {
				for(int line=bid / GC_LINE_GRANULES;line<=end / GC_LINE_GRANULES;line++) gc_bit_set(live,line);
			} else {
				gc_bit_clear(p->starts,bid);
				gc_bit_clear(p->ends,end);
			}
			bid = next;
		}
	}
	int first_line = first / GC_LINE_GRANULES;
	int run = -1;
	int line = first_line;
	while( line < lines ) {
		if( (line & 63) == 0 && line + 64 <= lines ) {
			uint64_t w;
			memcpy(&w,live + (line >> 3),8);
			if( w == 0 ) {
				if( run < 0 ) run = line;
				line += 64;
				continue;
			}
			if( w == ~0ULL ) {
				if( run >= 0 ) {
					freelist_append(fl,run * GC_LINE_GRANULES,(line - run) * GC_LINE_GRANULES);
					run = -1;
				}
				line += 64;
				continue;
			}
		}
		bool free = !gc_bit_get(live,line);
		if( free && run < 0 ) run = line;
		else if( !free && run >= 0 ) {
			freelist_append(fl,run * GC_LINE_GRANULES,(line - run) * GC_LINE_GRANULES);
			run = -1;
		}
		line++;
	}
	if( run >= 0 )
		freelist_append(fl,run * GC_LINE_GRANULES,(lines - run) * GC_LINE_GRANULES);
	if( !gc_lines_verify ) return;
	// the ends left are those of the blocks left, a mark lies only on a block's start, and the free runs hold no block
	int starts = 0, ends = 0;
	for(int i=first;i<count;i++) {
		if( gc_bit_get(p->starts,i) ) starts++;
		if( gc_bit_get(p->ends,i) ) ends++;
		if( bmp && gc_bit_get(bmp,i) ) gc_lines_check(gc_bit_get(p->starts,i),ph,"a mark on no block's start");
	}
	gc_lines_check(starts == ends,ph,"an end without its start");
	for(int k=fl->current;k<fl->count;k++) {
		gc_fl *c = GET_FL(fl,k);
		gc_lines_check(gc_bits_next(p->starts,c->pos,c->pos + c->count) == (int)(c->pos + c->count),ph,"a block in a free run");
		gc_lines_check(gc_bits_next(p->ends,c->pos,c->pos + c->count) == (int)(c->pos + c->count),ph,"a block end in a free run");
	}
}
