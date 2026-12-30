#ifndef HL_GC_INLINE_H
#define HL_GC_INLINE_H
#include "hl.h"
#include <string.h>

// gc_flags values that keep allocations on the full path.
#define HL_GC_FLAG_PROFILE 1
#define HL_GC_FLAG_FORCE_MAJOR 8
#define HL_GC_FLAG_STRESS 32

/* The guards of a JIT descriptor. The policy flags, allocation tracking and a stopping world (compiled code's
   safepoint poll) are all gathered into `hl_alloc_blocked`, so the fast path tests one word. */
#define HL_TLAB_COMPILED(X) X(hl_alloc_blocked.any, ~(uint64)0, uint64)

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

#ifndef HL_TLAB_STATIC_TLS
#if defined(__linux__) && !defined(__ANDROID__) && defined(__GNUC__) && (defined(__x86_64__) || defined(__aarch64__))
#define HL_TLAB_STATIC_TLS
#endif
#endif

#if defined(HL_TLAB_STATIC_TLS)
static HL_INLINE hl_thread_info *hl_inline_current_thread( const hl_jit_alloc_data *d ) {
	return *(hl_thread_info**)((unsigned char*)__builtin_thread_pointer() + d->tls_offset);
}
#elif defined(HL_THREADS) && (defined(LIBHL_STATIC) || defined(HL_LIBHL_IN_VM) || !defined(HL_WIN))
extern HL_THREAD_VAR hl_thread_info *hl_gc_current_thread;
static HL_INLINE hl_thread_info *hl_inline_current_thread( const hl_jit_alloc_data *d ) {
	(void)d;
	return hl_gc_current_thread;
}
#else
static HL_INLINE hl_thread_info *hl_inline_current_thread( const hl_jit_alloc_data *d ) {
	(void)d;
	return hl_get_thread();
}
#endif

#ifndef HL_TLAB_STATIC_TLS
/* The only thread's allocation buffers, or NULL once a second thread has registered (hl_gc_sole_tlab). Read once per
   use: a second read could return NULL after the first did not. */
static HL_INLINE unsigned char *hl_inline_sole_tlab( void ) {
#if defined(__GNUC__)
	return (unsigned char*)__atomic_load_n(&hl_gc_sole_tlab,__ATOMIC_RELAXED);
#else
	return (unsigned char*)*(void * volatile *)&hl_gc_sole_tlab;
#endif
}
#endif

/* What a compiled function fetches once and passes to the `_t` allocators: it runs on one OS thread, so the info
   does not change under it. Where the info is a TLS lookup through a call (Mach-O, Windows DLLs) this saves the repeats.
   Static TLS reads it at a descriptor's own offset in an instruction or two, and a descriptor that failed to prepare
   has none, so there (and without threads) nothing is kept and the `_t` allocators ignore the argument. While the program
   has one thread the lookup is not needed at all: those allocators use `hl_gc_sole_tlab`. */
static HL_INLINE hl_thread_info *hl_inline_hoisted_thread( void ) {
#if !defined(HL_THREADS) || defined(HL_TLAB_STATIC_TLS)
	return NULL;
#else
	if( hl_inline_sole_tlab() ) return NULL;
	return hl_inline_current_thread(NULL);
#endif
}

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

/* initialized is the contiguous payload prefix overwritten before any observation.
   The ordinary allocator and all slow exits still initialize the entire object.
   thread is the caller's hl_inline_hoisted_thread(). */
static HL_INLINE void *hl_inline_alloc_prefix_t( hl_thread_info *thread, const hl_jit_alloc_data *d, hl_type *t,
	size_t block, size_t initialized ) {
#ifdef HL_THREADS
#if defined(__GNUC__)
#define TLAB_UNLIKELY(x) __builtin_expect(!!(x),0)
#else
#define TLAB_UNLIKELY(x) (x)
#endif
	// Save the validated type before clearing the payload, which can alias
	// descriptor memory from the C compiler's perspective.
	hl_type *type = d->type;
	if( TLAB_UNLIKELY(!type || block != (size_t)d->block || block < HL_WSIZE || initialized > block - HL_WSIZE) )
		return hl_alloc_obj(t);
	if( TLAB_UNLIKELY(hl_alloc_blocked.any) ) return hl_jit_alloc_slow(t);
	if( TLAB_UNLIKELY(!d->runtime->allocation_ready) ) return hl_jit_alloc_slow(t);
#ifdef HL_TLAB_STATIC_TLS
	(void)thread;
	hl_thread_info *th = hl_inline_current_thread(d);
	if( TLAB_UNLIKELY(!th || !th->gc_tlab) ) return hl_jit_alloc_slow(t);
	unsigned char *tlab = (unsigned char*)th->gc_tlab;
#else
	unsigned char *tlab = hl_inline_sole_tlab();
	if( TLAB_UNLIKELY(!tlab) ) {
		// `thread` is NULL if there was one thread when the function fetched it, and a second has registered since.
		hl_thread_info *th = thread ? thread : hl_inline_current_thread(d);
		if( TLAB_UNLIKELY(!th || !th->gc_tlab) ) return hl_jit_alloc_slow(t);
		tlab = (unsigned char*)th->gc_tlab;
	}
#endif
	gc_tlab_slot *slot = (gc_tlab_slot*)(tlab + d->slot_offset);
	if( TLAB_UNLIKELY(!gc_tlab_fixed_available(slot)) ) return hl_jit_alloc_slow(t);
	unsigned char *p = slot->cur;
	slot->cur = p + block;
	memset(p + HL_WSIZE + initialized,0,block - HL_WSIZE - initialized);
	*(hl_type**)p = type;
	return p;
#undef TLAB_UNLIKELY
#else
	(void)thread; (void)d; (void)block; (void)initialized;
	return hl_alloc_obj(t);
#endif
}

static HL_INLINE void *hl_inline_alloc_obj_t( hl_thread_info *thread, const hl_jit_alloc_data *d, hl_type *t, size_t block ) {
	return hl_inline_alloc_prefix_t(thread,d,t,block,0);
}

static HL_INLINE void *hl_inline_alloc_prefix( const hl_jit_alloc_data *d, hl_type *t, size_t block, size_t initialized ) {
	return hl_inline_alloc_prefix_t(hl_inline_hoisted_thread(),d,t,block,initialized);
}

static HL_INLINE void *hl_inline_alloc_obj( const hl_jit_alloc_data *d, hl_type *t, size_t block ) {
	return hl_inline_alloc_prefix(d,t,block,0);
}
#endif
