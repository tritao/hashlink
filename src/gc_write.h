#ifndef HL_GC_WRITE_H
#define HL_GC_WRITE_H
/* Included by hl.h after the runtime type declarations. */
#include <string.h>

HL_API int hl_gc_write_barrier_active;
HL_API void hl_gc_write_barrier(void *address, size_t bytes);
/* With concurrent marking (HL_GC_CONCURRENT_MARK=1, gc_concurrent.c), set while a mark runs: a store must shade the
 * pointers it overwrites before it writes, which the helpers below do and compiled code does with the value it loads
 * before its store (hl_gc_satb_shade). hl_gc_satb_enabled selects this barrier for JIT code whenever
 * the process supports concurrent marking, including when it is turned on later (gc_concurrent.c). */
HL_API int hl_gc_satb_active;
HL_API bool hl_gc_satb_enabled(void);
HL_API void hl_gc_satb_shade(void *old);
HL_API void hl_gc_write_barrier_pre(void *address, size_t bytes);
/* The barrier of one family of stores. A native source names its family by defining HL_GC_WRITE_FAMILY before it
 * includes hl.h, and the JIT names the opcode when it generates the store. With the card checker,
 * HL_GC_CARDS_TEST_DROP=<family> leaves that family's barrier out (or every one, with `all`), so a test can show it
 * reaches the family (gc_cards.c). hl_gc_write_barrier belongs to no family. */
HL_API void hl_gc_write_barrier_of(void *address, size_t bytes, const char *family);
HL_API bool hl_gc_write_barrier_dropped(const char *family);
/* A native library (.hdll) whose stores of collector pointers into collector blocks all go through the barrier, by
 * these helpers or hl_gc_write_barrier, says so with HL_GC_BARRIER_STORES at file scope in one of its sources. The
 * loader tells the collector (hl_gc_native_library) of each library it loads: with young collections on, one that does
 * not say so turns them off for the rest of the process (gc_young.c). */
#ifdef __cplusplus
#	define HL_GC_BARRIER_STORES extern "C" HL_EXPORT int hl_gc_barrier_stores = 1;
#else
#	define HL_GC_BARRIER_STORES HL_EXPORT int hl_gc_barrier_stores = 1;
#endif
HL_API void hl_gc_native_library(const char *name, bool barrier_stores);
/* Natives that make no such declaration may run from now on: the collector does not turn young collections on by itself. */
HL_API void hl_gc_undeclared_natives(void);
/* A program compiled to C is starting: young collections may be turned on where they pay (gc_young.c). */
HL_API void hl_gc_young_compiled_code(void);
/* The JIT is about to compile: the first call decides whether its code lets young collections turn on (gc_young.c). */
HL_API void hl_gc_young_jit_starts(void);
/* Whether JIT code marks the cards of a table set after it was compiled. */
HL_API bool hl_gc_young_jit_code(void);
#ifndef HL_GC_WRITE_FAMILY
#	define HL_GC_WRITE_FAMILY "native"
#endif
/* With young collections (HL_GC_YOUNG), the card table: a byte per 512 bytes of address space, at
 * (address >> HL_GC_CARD_BITS) & HL_GC_CARD_MASK; NULL otherwise. HL_GC_CARD_OLD when an old block lies there, and
 * HL_GC_CARD_DIRTY once a store lands there after: a store changes the entry only from the one to the other, compiled
 * code inline. Addresses that share an entry only make a young collection look at more blocks. */
HL_API unsigned char *hl_gc_card_table;
#define HL_GC_CARD_BITS 9
#define HL_GC_CARD_OLD 1
#define HL_GC_CARD_DIRTY 3
#ifdef HL_64
#	define HL_GC_CARD_MASK (((uintptr_t)1 << 24) - 1)
#else
#	define HL_GC_CARD_MASK (((uintptr_t)1 << 23) - 1)
#endif
static HL_INLINE bool hl_gc_satb_on(void) {
#if defined(__GNUC__)
	return __atomic_load_n(&hl_gc_satb_active,__ATOMIC_RELAXED) != 0;
#else
	return hl_gc_satb_active != 0;
#endif
}
/* Before [address, address + bytes) is overwritten: shades the pointers it holds while a concurrent mark runs. */
static HL_INLINE void hl_gc_before_write(void *address, size_t bytes) {
	if( hl_gc_satb_on() ) hl_gc_write_barrier_pre(address,bytes);
}
static HL_INLINE void hl_gc_record_write(void *address, size_t bytes) {
	unsigned char *cards = hl_gc_card_table;
	if( cards ) {
		// young collections: the store lies in one block, and one of its cards is enough (gc_young.c)
		unsigned char *entry = cards + (((uintptr_t)address >> HL_GC_CARD_BITS) & HL_GC_CARD_MASK);
		if( bytes && *entry == HL_GC_CARD_OLD ) *entry = HL_GC_CARD_DIRTY;
		return;
	}
#if defined(__GNUC__)
	if( __atomic_load_n(&hl_gc_write_barrier_active,__ATOMIC_RELAXED) )
#else
	if( hl_gc_write_barrier_active )
#endif
		hl_gc_write_barrier_of(address,bytes,HL_GC_WRITE_FAMILY);
}


/* Typed mutation boundaries go through the write barrier (young collections, cards, HL_GC_MEASURE=2, concurrent
 * marking, which reads the overwritten values before the write). Ownership bookkeeping is not enabled here.
 * These helpers never allocate, take the collector's lock or introduce a safepoint (a concurrent mark's barrier
 * only takes its queue's lock, briefly). Callers must
 * evaluate allocating conversions before entering a mutation operation.
 *
 * copy/move/clear_values describe ordinary value slots of `type`; packed copies
 * describe inline object/struct payloads, NOT pointers to those objects.
 * move_values has memmove semantics: the source is copied, not consumed. A
 * future RC implementation must retain incoming references before releasing
 * overwritten references, including self-assignment and overlapping ranges.
 * This is only a migration boundary, not a complete native ownership contract.
 */
static HL_INLINE void hl_gc_store_ref(void *slot, void *value, hl_type *type) {
	(void)type;
#if defined(__GNUC__)
	if( __builtin_expect(hl_gc_satb_on(),0) ) {
#else
	if( hl_gc_satb_on() ) {
#endif
		void *old;
#if defined(__GNUC__)
		if( ((uintptr_t)slot & (sizeof(void*) - 1)) == 0 )
			old = __atomic_load_n((void**)slot,__ATOMIC_RELAXED);
		else
			memcpy(&old,slot,sizeof(old));
#else
		memcpy(&old,slot,sizeof(old));
#endif
		if( old ) hl_gc_satb_shade(old);
		/* Atomic release store prevents pointer tearing against concurrent mark workers and ensures any prior
		 * object initialization (and SATB pre-barrier) is ordered before publishing `value` on weak-memory CPUs
		 * like ARM64. */
#if defined(__GNUC__)
		if( ((uintptr_t)slot & (sizeof(void*) - 1)) == 0 )
			__atomic_store_n((void**)slot,value,__ATOMIC_RELEASE);
		else
			memcpy(slot,&value,sizeof(value));
#else
		memcpy(slot,&value,sizeof(value));
#endif
	} else {
		/* Stop-the-world collections cannot start without a safepoint between the check above and here, so a
		 * plain non-tearing store avoids an ARM64 release fence (STLR) on every pointer write when no concurrent
		 * mark is running. */
#if defined(__GNUC__)
		if( ((uintptr_t)slot & (sizeof(void*) - 1)) == 0 )
			__atomic_store_n((void**)slot,value,__ATOMIC_RELAXED);
		else
			memcpy(slot,&value,sizeof(value));
#else
		memcpy(slot,&value,sizeof(value));
#endif
	}
	hl_gc_record_write(slot,sizeof(value));
}
static HL_INLINE void hl_gc_copy_values(void *dst, const void *src, size_t bytes, hl_type *type) {
	(void)type;
	hl_gc_before_write(dst,bytes);
	memcpy(dst,src,bytes);
	hl_gc_record_write(dst,bytes);
}
/* Before a memmove: shades what leaves [dst, dst + bytes), the slots of it the source does not cover (the rest only moves
 * within the range). */
static HL_INLINE void hl_gc_before_move(void *dst, const void *src, size_t bytes) {
	if( !hl_gc_satb_on() ) return;
	char *d = (char*)dst, *s = (char*)src;
	if( s >= d + bytes || s + bytes <= d ) hl_gc_write_barrier_pre(d,bytes);
	else if( d < s ) hl_gc_write_barrier_pre(d,(size_t)(s - d));
	else if( d > s ) hl_gc_write_barrier_pre(s + bytes,(size_t)(d - s));
}
static HL_INLINE void hl_gc_move_values(void *dst, const void *src, size_t bytes, hl_type *type) {
	(void)type;
	hl_gc_before_move(dst,src,bytes);
	memmove(dst,src,bytes);
	hl_gc_record_write(dst,bytes);
}
static HL_INLINE void hl_gc_clear_values(void *dst, size_t bytes, hl_type *type) {
	(void)type;
	hl_gc_before_write(dst,bytes);
	memset(dst,0,bytes);
	hl_gc_record_write(dst,bytes);
}
/* Swap is a single mutation operation: neither side is a consumed temporary. */
static HL_INLINE void hl_gc_swap_values(void *left, void *right, size_t bytes, hl_type *type) {
	(void)type;
	hl_gc_before_write(left,bytes);
	hl_gc_before_write(right,bytes);
	unsigned char *a = (unsigned char*)left, *b = (unsigned char*)right;
	for(size_t i = 0; i < bytes; i++) {
		unsigned char value = a[i]; a[i] = b[i]; b[i] = value;
	}
	hl_gc_record_write(left,bytes);
	hl_gc_record_write(right,bytes);
}
static HL_INLINE void hl_gc_copy_packed(void *dst, const void *src, size_t bytes, hl_type *layout) {
	(void)layout;
	hl_gc_before_write(dst,bytes);
	memcpy(dst,src,bytes);
	hl_gc_record_write(dst,bytes);
}
static HL_INLINE void hl_gc_move_packed(void *dst, const void *src, size_t bytes, hl_type *layout) {
	(void)layout;
	hl_gc_before_move(dst,src,bytes);
	memmove(dst,src,bytes);
	hl_gc_record_write(dst,bytes);
}
#endif
