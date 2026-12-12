/*
 * Copyright (C)2005-2016 Haxe Foundation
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
#define HL_GC_WRITE_FAMILY "std/maps"
#include <hl.h>
#ifdef HL_VCC
#	pragma warning(disable:4034) // sizeof(void) == 0
#endif

#define H_SIZE_INIT 3

static inline unsigned int hl_mix32( unsigned int x ) {
	x ^= x >> 16;
	x *= 0x45d9f3bu;
	x ^= x >> 16;
	return x;
}

static inline bool hl_bytes_eq( const unsigned char *pa, const unsigned char *pb, size_t n ) {
	if( pa == pb || n == 0 ) return true;
	if( n <= 8 ) {
		if( n >= 4 ) {
			uint32_t a0, b0, a1, b1;
			memcpy(&a0, pa, 4); memcpy(&b0, pb, 4);
			memcpy(&a1, pa + n - 4, 4); memcpy(&b1, pb + n - 4, 4);
			return ((a0 ^ b0) | (a1 ^ b1)) == 0;
		}
		if( n >= 2 ) {
			uint16_t a0, b0, a1, b1;
			memcpy(&a0, pa, 2); memcpy(&b0, pb, 2);
			memcpy(&a1, pa + n - 2, 2); memcpy(&b1, pb + n - 2, 2);
			return ((a0 ^ b0) | (a1 ^ b1)) == 0;
		}
		return pa[0] == pb[0];
	}
	if( n <= 16 ) {
		uint64_t a0, b0, a1, b1;
		memcpy(&a0, pa, 8); memcpy(&b0, pb, 8);
		memcpy(&a1, pa + n - 8, 8); memcpy(&b1, pb + n - 8, 8);
		return ((a0 ^ b0) | (a1 ^ b1)) == 0;
	}
	if( n <= 32 ) {
		uint64_t a0, b0, a1, b1;
		memcpy(&a0, pa, 8); memcpy(&b0, pb, 8);
		memcpy(&a1, pa + 8, 8); memcpy(&b1, pb + 8, 8);
		if( ((a0 ^ b0) | (a1 ^ b1)) != 0 ) return false;
		memcpy(&a0, pa + n - 16, 8); memcpy(&b0, pb + n - 16, 8);
		memcpy(&a1, pa + n - 8, 8); memcpy(&b1, pb + n - 8, 8);
		return ((a0 ^ b0) | (a1 ^ b1)) == 0;
	}
	uint64_t a0, b0, a1, b1;
	memcpy(&a0, pa, 8); memcpy(&b0, pb, 8);
	memcpy(&a1, pa + n - 8, 8); memcpy(&b1, pb + n - 8, 8);
	if( ((a0 ^ b0) | (a1 ^ b1)) != 0 ) return false;
	return memcmp(pa + 8, pb + 8, n - 16) == 0;
}

static inline bool hl_ustr_eq( const uchar *a, const uchar *b, int len ) {
	return hl_bytes_eq((const unsigned char*)a, (const unsigned char*)b, (size_t)len * sizeof(uchar));
}

#define _MVAL_TYPE vdynamic*

/*
	A map of scalar values (_MSCALAR) keeps each in 64 bits: an Int or a Bool widened, a Float by its bits. Its values are
	read back as the type they were stored from.
*/
static void hl_map_scalar_read( void *slot, int64 value, hl_type *t ) {
	switch( t->kind ) {
	case HI32: *(int*)slot = (int)value; break;
	case HBOOL: *(bool*)slot = value != 0; break;
	case HF64: memcpy(slot,&value,sizeof(double)); break;
	case HI64: *(int64*)slot = value; break;
	default: hl_error("Invalid scalar map value type %s",hl_type_str(t));
	}
}

/*
	A loop over a map walks its entries where they are (ADR 0029). From the first loop over it, a map keeps a walk record.
	When the map moves its entries, by a rebuild that drops tombstones or by a clear, it records the move in its current
	record: the positions dropped, in increasing order, or every position for a clear; and a new record, the successor,
	which becomes the map's. A loop holding an older record translates its position and end through each record it
	passes. The Haxeon runtime gives these functions to compiled code and to the standard library's own maps.
*/
typedef struct hl_map_walk hl_map_walk;
struct hl_map_walk {
	hl_type *t;
	hl_map_walk *next;	// the successor, once the map moved its entries
	int *drops;			// the positions dropped, or NULL for every position
	int ndrops;
};

static unsigned int hl_map_walk_mark_bits[1] = {
	(1u << (offsetof(hl_map_walk,next) / sizeof(void*))) |
	(1u << (offsetof(hl_map_walk,drops) / sizeof(void*)))
};
static hl_type hlt_map_walk = { .kind = HABSTRACT, .abs_name = USTR("hl_map_walk"), .mark_bits = hl_map_walk_mark_bits };

// Common header layout shared by every t_map instantiation in maps.h (`nexts` and `entries` are interior pointers into `cells`).
typedef struct {
	hl_type *t;
	void *cells;
	void *nexts;
	void *entries;
	void *values;
	int ncells;
	int nentries;
	int nused;
	int maxentries;
	hl_map_walk *walk;
} hl_map_header;

static unsigned int hl_map_header_mark_bits[1] = {
	(1u << (offsetof(hl_map_header,cells) / sizeof(void*))) |
	(1u << (offsetof(hl_map_header,values) / sizeof(void*))) |
	(1u << (offsetof(hl_map_header,walk) / sizeof(void*)))
};
hl_type hlt_map = { .kind = HABSTRACT, .abs_name = USTR("hl_map"), .mark_bits = hl_map_header_mark_bits };

HL_PRIM hl_map_walk *hl_map_walk_alloc() {
	hl_map_walk *w = (hl_map_walk*)hl_gc_alloc_gen(&hlt_map_walk,sizeof(hl_map_walk),MEM_KIND_DYNAMIC | MEM_ZERO);
	w->t = &hlt_map_walk;
	return w;
}

// Records in `w` that the map dropped `ndrops` positions, which `hl_map_walk_drop` fills in, and gives the successor.
HL_PRIM hl_map_walk *hl_map_walk_moved( hl_map_walk *w, int ndrops ) {
	int *drops = (int*)hl_gc_alloc_noptr(ndrops * sizeof(int));
	hl_map_walk *next = hl_map_walk_alloc();
	hl_gc_store_ref(&w->drops,drops,&hlt_bytes);
	w->ndrops = ndrops;
	hl_gc_store_ref(&w->next,next,&hlt_bytes);
	return next;
}

HL_PRIM void hl_map_walk_drop( hl_map_walk *w, int index, int position ) {
	w->drops[index] = position;
}

// Records in `w` that the map dropped every position, and gives the successor.
HL_PRIM hl_map_walk *hl_map_walk_cleared( hl_map_walk *w ) {
	hl_map_walk *next = hl_map_walk_alloc();
	hl_gc_store_ref(&w->next,next,&hlt_bytes);
	return next;
}

// Where a position before the move recorded in `w` is after it.
HL_PRIM int hl_map_walk_translate( hl_map_walk *w, int position ) {
	int i = 0;
	if( !w->drops ) return 0;
	while( i < w->ndrops && w->drops[i] < position ) i++;
	return position - i;
}

HL_PRIM hl_map_walk *hl_map_walk_successor( hl_map_walk *w ) {
	return w->next;
}

// ----- INT MAP ---------------------------------

typedef struct {
	int key;
} hl_hi_entry;

typedef struct {
	vdynamic *value;
} hl_hi_value;

#define hlt_key		hlt_i32
#define hl_hifilter(key) key
#define hl_hihash(h)	hl_mix32((unsigned)(h))
#define _MKEY_TYPE	int
#define _MNAME(n)	hl_hi##n
#define _MMATCH(c)	m->entries[c].key == key
#define _MKEY(m,c)	m->entries[c].key
#define	_MSET(c)	m->entries[c].key = key
#define _MERASE(c)

#include "maps.h"


// ----- INT64 MAP ---------------------------------

typedef struct {
	int64 key;
} hl_hi64_entry;

typedef struct {
	vdynamic *value;
} hl_hi64_value;

#define hlt_key		hlt_i64
#define hl_hi64filter(key) key
#define hl_hi64hash(h)	hl_mix32(((unsigned int)(h)) ^ ((unsigned int)((h)>>32)))
#define _MKEY_TYPE	int64
#define _MNAME(n)	hl_hi64##n
#define _MMATCH(c)	m->entries[c].key == key
#define _MKEY(m,c)	m->entries[c].key
#define	_MSET(c)	m->entries[c].key = key
#define _MERASE(c)

#include "maps.h"

// ----- BYTES MAP ---------------------------------

// A null key has length -1, so it never matches a string, not even the empty one.
typedef struct {
	unsigned int hash;
	int len;
} hl_hb_entry;

typedef struct {
	uchar *key;
	vdynamic *value;
} hl_hb_value;

#define hlt_key		hlt_bytes
#define hl_hbfilter(key) key
// String keys are hashed with rapidhash over their UTF-16 code units. Maps iterate in insertion order, so the hash
// never shows in a program's behaviour and may change between versions or platforms.
#include "../../include/rapidhash/rapidhash.h"

#if defined(_MSC_VER)
#	include <intrin.h>
static inline int hb_ctz64( uint64_t v ) { unsigned long i; _BitScanForward64(&i,v); return (int)i; }
#else
#	define hb_ctz64(v) __builtin_ctzll(v)
#endif

#if defined(__clang__) || defined(__GNUC__)
#	define HB_NO_ASAN __attribute__((no_sanitize_address))
#else
#	define HB_NO_ASAN
#endif

// The number of code units before the terminating 0, four at a time. Each load is an aligned 8 bytes, which never
// crosses a page boundary, so reading past the terminator inside that word is safe.
static inline HB_NO_ASAN size_t hb_ulen( const uchar *s ) {
#if defined(RAPIDHASH_LITTLE_ENDIAN) && (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64))
	const uint64_t ones = 0x0001000100010001ull, highs = 0x8000800080008000ull;
	uintptr_t at = (uintptr_t)s;
	const uint64_t *w = (const uint64_t*)(at & ~(uintptr_t)7);
	// mark the code units before `s` in the first word as non-zero
	uint64_t v;
	memcpy(&v,w,8);
	v |= (1ull << ((at & 7) * 8)) - 1;
	uint64_t zero = (v - ones) & ~v & highs;
	while( !zero ) {
		memcpy(&v,++w,8);
		zero = (v - ones) & ~v & highs;
	}
	return (size_t)(((const char*)w + (hb_ctz64(zero) >> 3) - 1 - (const char*)s) / sizeof(uchar));
#else
	const uchar *p = s;
	while( *p ) p++;
	return (size_t)(p - s);
#endif
}

static unsigned hl_hbhash_bytes( const void *key, int len ) {
	if( len < 0 ) return 0u;
	uint64_t h = rapidhash(key,(size_t)len);
	return (unsigned)(h ^ (h >> 32));
}

static unsigned hl_hbhash_n( const uchar *key, int len ) {
	if( len < 0 ) return 0u;
	uint64_t h = rapidhash(key,(size_t)len * sizeof(uchar));
	return (unsigned)(h ^ (h >> 32));
}

#define _MKLEN(key)	((key) == NULL ? -1 : (int)hb_ulen(key))
#define _MHASHN(key,klen)	hl_hbhash_n(key,klen)
#define _MKEY_TYPE	uchar*
#define _MNAME(n)	hl_hb##n
#define _MMATCH(c)	(m->entries[c].hash == hash && m->entries[c].len == klen && (_MVAL_ARR(m)[c].key == key || hl_ustr_eq(_MVAL_ARR(m)[c].key,key,klen)))
#define _MKEY(m,c)	_MVAL_ARR(m)[c].key
#define	_MSET(c)	m->entries[c].hash = hash; m->entries[c].len = klen; hl_gc_store_ref(&_MVAL_ARR(m)[c].key,key,&hlt_key)
#define _MREHASH(m,c)	((m)->entries[c].hash)
#define _MERASE(c)  hl_gc_store_ref(&_MVAL_ARR(m)[c].key,NULL,&hlt_key)

#include "maps.h"

// ----- STRING MAPS ---------------------------------

/*
	Maps keyed by String objects. The map keeps the String it was given, so listing the keys returns those Strings, and a
	key that is the stored String itself matches without reading its code units. Its hash is computed once and kept in
	the String when its type has room (hl_string_hashes). Strings are immutable, so a stored key never changes.
*/
static inline unsigned hl_hshash( vstring *s ) {
	if( s == NULL ) return 0u;
	if( s->t == hl_string_type && hl_string_type->obj->nfields >= 3 ) {
		unsigned h = (unsigned)s->hash;
		if( h == 0u ) {
			h = hl_string_type->obj->nfields == 4
				? hl_hbhash_bytes(s->bytes,s->byte_length)
				: hl_hbhash_n(s->bytes,s->length);
			if( h == 0u ) h = 1u;
			s->hash = (int)h;
		}
		return h;
	}
	if( s->t != NULL && s->t->kind == HOBJ && s->t->obj->nfields == 4 )
		return hl_hbhash_bytes(s->bytes,s->byte_length);
	return hl_hbhash_n(s->bytes,s->length);
}

// Another String with the same text; a null key only matches itself.
static inline bool hl_hs_same_text( vstring *a, vstring *b ) {
	if( a == NULL || b == NULL ) return false;
	if( hl_string_is_utf8() )
		return a->byte_length == b->byte_length && hl_bytes_eq((const unsigned char*)a->bytes,(const unsigned char*)b->bytes,(size_t)a->byte_length);
	return a->length == b->length && hl_ustr_eq(a->bytes,b->bytes,a->length);
}

typedef struct {
	unsigned int hash;
} hl_hs_entry;

typedef struct {
	vstring *key;
	vdynamic *value;
} hl_hs_value;

// The keys listing is an array of String.
#define hlt_key		(*hl_string_type)
#define hl_hsfilter(key) key
#define _MHASHN(key,klen)	hl_hshash(key)
#define _MKEY_TYPE	vstring*
#define _MNAME(n)	hl_hs##n
#define _MMATCH(c)	(m->entries[c].hash == hash && (_MVAL_ARR(m)[c].key == key || hl_hs_same_text(_MVAL_ARR(m)[c].key,key)))
#define _MKEY(m,c)	_MVAL_ARR(m)[c].key
#define	_MSET(c)	m->entries[c].hash = hash; hl_gc_store_ref(&_MVAL_ARR(m)[c].key,key,&hlt_key)
#define _MREHASH(m,c)	((m)->entries[c].hash)
#define _MERASE(c)  hl_gc_store_ref(&_MVAL_ARR(m)[c].key,NULL,&hlt_key)

#include "maps.h"

// ----- STRING MAP OF SCALARS ---------------------------------

// The value is with the key's hash, where no pointer scan reads it; the values block holds only keys.
typedef struct {
	unsigned int hash;
	int64 value;
} hl_hss__entry;

typedef struct {
	vstring *key;
} hl_hss__value;

#undef _MVAL_TYPE
#define _MVAL_TYPE int64
#define hlt_key		(*hl_string_type)
#define hl_hss_filter(key) key
#define _MHASHN(key,klen)	hl_hshash(key)
#define _MKEY_TYPE	vstring*
#define _MNAME(n)	hl_hss_##n
#define _MMATCH(c)	(m->entries[c].hash == hash && (_MVAL_ARR(m)[c].key == key || hl_hs_same_text(_MVAL_ARR(m)[c].key,key)))
#define _MKEY(m,c)	_MVAL_ARR(m)[c].key
#define	_MSET(c)	m->entries[c].hash = hash; hl_gc_store_ref(&_MVAL_ARR(m)[c].key,key,&hlt_key)
#define _MREHASH(m,c)	((m)->entries[c].hash)
#define _MERASE(c)  hl_gc_store_ref(&_MVAL_ARR(m)[c].key,NULL,&hlt_key)
#define _MSCALAR
#define _MVALUE(m,c) (m)->entries[c].value
#define _MVALUE_LAYOUT hlt_i64

#include "maps.h"

// ----- INT MAP OF SCALARS ---------------------------------

typedef struct {
	int key;
} hl_his__entry;

// The values block holds no pointers.
typedef struct {
	int64 value;
} hl_his__value;

#define hlt_key		hlt_i32
#define hl_his_filter(key) key
#define hl_his_hash(h)	hl_mix32((unsigned)(h))
#define _MKEY_TYPE	int
#define _MNAME(n)	hl_his_##n
#define _MMATCH(c)	m->entries[c].key == key
#define _MKEY(m,c)	m->entries[c].key
#define	_MSET(c)	m->entries[c].key = key
#define _MERASE(c)
#define _MSCALAR
#define _MVALUE_LAYOUT hlt_i64
#define _MVALUES_NOPTR

#include "maps.h"

#undef _MVAL_TYPE
#define _MVAL_TYPE vdynamic*

// ----- OBJECT MAP ---------------------------------

typedef void hl_ho_entry;

typedef struct {
	vdynamic *key;
	vdynamic *value;
} hl_ho_value;

static vdynamic *hl_hofilter( vdynamic *key ) {
	if( key )
		switch( key->t->kind ) {
		// erase virtual (prevent mismatch once virtualized)
		case HVIRTUAL:
			key = hl_virtual_make_value((vvirtual*)key);
			break;
		// store real pointer instead of dynamic wrapper
		case HBYTES:
		case HTYPE:
		case HABSTRACT:
		case HREF:
			key = (vdynamic*)key->v.ptr;
			break;
		default:
			break;
		}
	return key;
}

#define hlt_key		hlt_dyn
#define hl_hohash(key)	hl_gc_obj_hash(key)
#define _MKEY_TYPE	vdynamic*
#define _MNAME(n)	hl_ho##n
#define _MMATCH(c)	_MVAL_ARR(m)[c].key == key
#define _MKEY(m,c)	_MVAL_ARR(m)[c].key
#define _MSET(c)	hl_gc_store_ref(&_MVAL_ARR(m)[c].key,key,&hlt_key)
#define _MERASE(c)  hl_gc_store_ref(&_MVAL_ARR(m)[c].key,NULL,&hlt_key)
#define _MNO_ENTRIES

#include "maps.h"

// ----- LOOKUP MAP ---------------------------------

#undef _MVAL_TYPE
#define _MVAL_TYPE int

typedef struct {
	void *key;
} hl_mlookup__entry;

typedef struct {
	int value;
} hl_mlookup__value;

#define hl_mlookup_hash(h) hl_gc_identity_hash(h)
#define _MKEY_TYPE	void*
#define _MNAME(n)	hl_mlookup_##n
#define _MMATCH(c)	m->entries[c].key == key
#define _MKEY(m,c)	m->entries[c].key
#define	_MSET(c)	m->entries[c].key = key
#define _MERASE(c)
#define _MNO_EXPORTS
#define _MVALUES_NOPTR

#include "maps.h"

/// ----------------------------------------------

#define _IMAP _ABSTRACT(hl_int_map)
DEFINE_PRIM( _IMAP, hialloc, _NO_ARG );
DEFINE_PRIM( _VOID, hiset, _IMAP _I32 _DYN );
DEFINE_PRIM( _BOOL, hiexists, _IMAP _I32 );
DEFINE_PRIM( _DYN, higet, _IMAP _I32 );
DEFINE_PRIM( _BOOL, hiremove, _IMAP _I32 );
DEFINE_PRIM( _ARR, hikeys, _IMAP );
DEFINE_PRIM( _ARR, hivalues, _IMAP );
DEFINE_PRIM( _VOID, hiclear, _IMAP );
DEFINE_PRIM( _IMAP, hicopy, _IMAP );
DEFINE_PRIM( _I32, hisize, _IMAP );

#define _I64MAP _ABSTRACT(hl_int64_map)
DEFINE_PRIM( _I64MAP, hi64alloc, _NO_ARG );
DEFINE_PRIM( _VOID, hi64set, _I64MAP _I64 _DYN );
DEFINE_PRIM( _BOOL, hi64exists, _I64MAP _I64 );
DEFINE_PRIM( _DYN, hi64get, _I64MAP _I64 );
DEFINE_PRIM( _BOOL, hi64remove, _I64MAP _I64 );
DEFINE_PRIM( _ARR, hi64keys, _I64MAP );
DEFINE_PRIM( _ARR, hi64values, _I64MAP );
DEFINE_PRIM( _VOID, hi64clear, _I64MAP );
DEFINE_PRIM( _I64MAP, hi64copy, _I64MAP );
DEFINE_PRIM( _I32, hi64size, _I64MAP );

#define _BMAP _ABSTRACT(hl_bytes_map)
DEFINE_PRIM( _BMAP, hballoc, _NO_ARG );
DEFINE_PRIM( _VOID, hbset, _BMAP _BYTES _DYN );
DEFINE_PRIM( _BOOL, hbexists, _BMAP _BYTES );
DEFINE_PRIM( _DYN, hbget, _BMAP _BYTES );
DEFINE_PRIM( _BOOL, hbremove, _BMAP _BYTES );
DEFINE_PRIM( _ARR, hbkeys, _BMAP );
DEFINE_PRIM( _ARR, hbvalues, _BMAP );
DEFINE_PRIM( _VOID, hbclear, _BMAP );
DEFINE_PRIM( _BMAP, hbcopy, _BMAP );
DEFINE_PRIM( _I32, hbsize, _BMAP );

#define _OMAP _ABSTRACT(hl_obj_map)
DEFINE_PRIM( _OMAP, hoalloc, _NO_ARG );
DEFINE_PRIM( _VOID, hoset, _OMAP _DYN _DYN );
DEFINE_PRIM( _BOOL, hoexists, _OMAP _DYN );
DEFINE_PRIM( _DYN, hoget, _OMAP _DYN );
DEFINE_PRIM( _BOOL, horemove, _OMAP _DYN );
DEFINE_PRIM( _ARR, hokeys, _OMAP );
DEFINE_PRIM( _ARR, hovalues, _OMAP );
DEFINE_PRIM( _VOID, hoclear, _OMAP );
DEFINE_PRIM( _OMAP, hocopy, _OMAP );
DEFINE_PRIM( _I32, hosize, _OMAP );
DEFINE_PRIM( _ABSTRACT(map_walk), howalk, _OMAP );
DEFINE_PRIM( _I32, hoend, _OMAP );
DEFINE_PRIM( _I32, honext, _OMAP _ABSTRACT(map_walk) _I32 _I32 );
DEFINE_PRIM( _DYN, hokey, _OMAP _I32 );
DEFINE_PRIM( _DYN, hovalue, _OMAP _I32 );
