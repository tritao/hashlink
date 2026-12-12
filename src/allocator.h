#ifndef HL_ALLOCATOR_H
#define HL_ALLOCATOR_H

#include <stdint.h>

// Positions and lengths of free-block runs in a page. A page holds up to GC_PAGE_SIZE blocks, and a run that ends
// at the last block has its end position equal to that count, so 16 bits are not enough.
typedef unsigned int fl_cursor;

typedef struct {
	fl_cursor pos;
	fl_cursor count;
} gc_fl;

typedef struct _gc_freelist {
	int current;
	int count;
	int size_bits;
	// The last `shorts` runs, those of fewer than GC_SHORT_RUN blocks: a flush puts them after the others, in address order
	// within each part, so a page's long runs are handed out first (allocator.c, flush_free_list).
	int shorts;
	gc_fl *data;
} gc_freelist;

#define SIZES_PADDING 8

typedef struct {
	int block_size;
	unsigned char size_bits;
	unsigned char need_flush;
	short first_block;
	// Blocks were handed out from it since the last collection: with young collections, only such a page can change.
	unsigned char allocated;
	// The size partition of the page's list (GC_PID_PART), which the census reports by.
	unsigned char part;
	// Rounded-up 32-bit reciprocal for exact block-start lookup.
	uint32_t block_reciprocal;
	// Creation order. Lists are prepended, so a newer page lies nearer the head.
	int64_t serial;
	// mutable
	gc_freelist free;
	unsigned char *sizes;
	char sizes_ref[SIZES_PADDING];
	// A line page's block extents (allocator_lines.c); NULL on other pages.
	unsigned char *starts;
	unsigned char *ends;
	// Live line count from the previous collection (0xFFFF = newly allocated / unknown).
	unsigned short live_lines;
	// Set in gc_allocator_before_mark when a resident line page was already completely empty before mark.
	unsigned char was_empty;
} gc_allocator_page_data;
#endif
