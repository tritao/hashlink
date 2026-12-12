#ifndef HL_GC_INLINE_H
#define HL_GC_INLINE_H
#include "hl.h"
#include <string.h>

// Shared flag values let generated C test immediate masks after descriptor validation.
#define HL_GC_FLAG_PROFILE 1
#define HL_GC_FLAG_FORCE_MAJOR 8
#define HL_GC_FLAG_STRESS 32

/* The collector, JIT descriptors and generated C share the same ordered guard list.
   Only gc.c expands the private variable names. Compiled code also polls for a safepoint. */
#ifdef HL_TRACK_ENABLE
#define HL_TLAB_TRACK(X) X(hl_track.flags, HL_TRACK_ALLOC, unsigned int)
#else
#define HL_TLAB_TRACK(X)
#endif
#define HL_TLAB_POLICY(X) \
	X(gc_flags, HL_GC_FLAG_PROFILE|HL_GC_FLAG_FORCE_MAJOR|HL_GC_FLAG_STRESS, unsigned int) \
	X(gc_census_on, 1, unsigned char) \
	X(gc_profile_allocation_callback, ~(uint64)0, uintptr_t) \
	HL_TLAB_TRACK(X)
#define HL_TLAB_COMPILED(X) HL_TLAB_POLICY(X) X(gc_threads.stopping_world, 1, unsigned char)

#define COUNT_GUARD(value,bits,T) + 1
enum { HL_TLAB_GUARD_COUNT = 0 HL_TLAB_COMPILED(COUNT_GUARD) };
#undef COUNT_GUARD
typedef char hl_tlab_guard_capacity[HL_TLAB_GUARD_COUNT <= sizeof(((hl_jit_alloc_data*)0)->guards) / sizeof(hl_jit_alloc_guard) ? 1 : -1];

typedef struct {
	unsigned char *cur;
	unsigned char *end;
} gc_tlab_slot;

// Fixed-size runs contain whole blocks. Reset slots have cur == end == NULL.
// Line pages can have a partial block left and must check the requested size.
static HL_INLINE bool gc_tlab_fixed_available( const gc_tlab_slot *slot ) {
	return (uintptr_t)slot->cur < (uintptr_t)slot->end;
}

#if defined(__linux__) && !defined(__ANDROID__) && defined(__GNUC__) && (defined(__x86_64__) || defined(__aarch64__))
#define HL_TLAB_STATIC_TLS
#endif

/* Validate once at module startup. The C path does not update line-page bitmaps. */
static HL_INLINE bool hl_inline_alloc_layout( const hl_jit_alloc_data *d ) {
	int i = 0;
	if( !d->type || !d->runtime || d->line_bitmap_bytes ) return false;
#define CHECK_LAYOUT(value,bits,T) \
	if( i >= d->nguards || d->guards[i].bytes != sizeof(T) || d->guards[i].mask != (uint64)(bits) ) return false; \
	i++;
	HL_TLAB_COMPILED(CHECK_LAYOUT)
#undef CHECK_LAYOUT
	return i == d->nguards;
}

// A separate call for every small object defeats the inline allocation path.
// Keep debug and size-optimized builds under the compiler's normal policy.
#if defined(HL_TLAB_STATIC_TLS) && defined(__OPTIMIZE__) && !defined(__OPTIMIZE_SIZE__)
#define HL_TLAB_INLINE static HL_INLINE __attribute__((always_inline))
#else
#define HL_TLAB_INLINE static HL_INLINE
#endif

/* initialized is the contiguous payload prefix overwritten before any observation.
   The ordinary allocator and all slow exits still initialize the entire object. */
HL_TLAB_INLINE void *hl_inline_alloc_prefix( const hl_jit_alloc_data *d, hl_type *t, size_t block, size_t initialized ) {
#ifdef HL_TLAB_STATIC_TLS
	// Save the validated type before clearing the payload, which can alias
	// descriptor memory from the C compiler's perspective.
	hl_type *type = d->type;
#define TLAB_UNLIKELY(x) __builtin_expect(!!(x),0)
	if( TLAB_UNLIKELY(!type || block != (size_t)d->block || block < HL_WSIZE || initialized > block - HL_WSIZE) ) return hl_alloc_obj(t);
	const hl_jit_alloc_guard *g = d->guards;
#define CHECK_GUARD(value,bits,T) if( TLAB_UNLIKELY(*(volatile T*)g->address & (bits)) ) return hl_jit_alloc_slow(t); g++;
	HL_TLAB_COMPILED(CHECK_GUARD)
#undef CHECK_GUARD
	if( TLAB_UNLIKELY(!d->runtime->allocation_ready) ) return hl_jit_alloc_slow(t);
	hl_thread_info *th = *(hl_thread_info**)((unsigned char*)__builtin_thread_pointer() + d->tls_offset);
	if( TLAB_UNLIKELY(!th || !th->gc_tlab) ) return hl_jit_alloc_slow(t);
	gc_tlab_slot *slot = (gc_tlab_slot*)((unsigned char*)th->gc_tlab + d->slot_offset);
	if( TLAB_UNLIKELY(!gc_tlab_fixed_available(slot)) ) return hl_jit_alloc_slow(t);
	unsigned char *p = slot->cur;
	slot->cur = p + block;
	memset(p + HL_WSIZE + initialized,0,block - HL_WSIZE - initialized);
	*(hl_type**)p = type;
#undef TLAB_UNLIKELY
	return p;
#else
	(void)d; (void)block; (void)initialized;
	return hl_alloc_obj(t);
#endif
}

HL_TLAB_INLINE void *hl_inline_alloc_obj( const hl_jit_alloc_data *d, hl_type *t, size_t block ) {
	return hl_inline_alloc_prefix(d,t,block,0);
}
#undef HL_TLAB_INLINE
#endif
