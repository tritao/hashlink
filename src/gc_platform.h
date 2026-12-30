#ifndef HL_GC_PLATFORM_H
#define HL_GC_PLATFORM_H
/*
 * Centralized GC platform capability defaults (internal to gc.c and its
 * included translation units: allocator.c, gc_young.c, gc_concurrent.c).
 *
 * Keep Linux / macOS / Windows x x86-64 / AArch64 x JIT / AOT parity visible
 * in one place. Standalone AOT C code includes gc_inline.h directly from the
 * SDK without this header, so gc_inline.h retains a self-contained #ifndef
 * fallback for HL_TLAB_STATIC_TLS.
 *
 * Also the OS virtual-memory calls on pages the collector keeps mapped, and the
 * JIT's W^X and instruction-cache primitives. The includer provides hl.h and
 * the system headers (windows.h, or errno.h and sys/mman.h).
 *
 * Capability matrix (release 64-bit threaded builds):
 *   Target          | GC_TLAB | GC_ALLOC_FAST | HL_TLAB_STATIC_TLS | GC_JIT_INLINE_ALLOC | GC_YOUNG_BUILD | GC_KEEP_EMPTY_DEFAULT
 *   ----------------+---------+---------------+--------------------+---------------------+----------------+----------------------
 *   linux-x64       |   yes   |      yes      |        yes         |         yes         |      yes       |          yes
 *   linux-arm64     |   yes   |      yes      |        yes         |         yes         |      yes       |          yes
 *   macos-arm64/x64 |   yes   |      yes      |        no (TLV)    | sole-tlab (arm64)   |      yes       |          yes
 *   windows-x64     |   yes   |      yes      |        no          |         no (AOT ok) |      no        |          yes
 *   android-arm64   |   yes   |      yes      |        no (dynTLS) |         no          |      no        |          yes
 */

/* Static initial-exec TLS pointer offset from __builtin_thread_pointer().
 * Not Android: the VM is a shared library loaded by the app, so current_thread
 * uses dynamic TLS whose offset differs per thread. Not macOS/Windows: Mach-O
 * TLV and Win64 TLS do not expose a constant thread-pointer offset. */
#ifndef HL_TLAB_STATIC_TLS
#	if defined(__linux__) && !defined(__ANDROID__) && defined(__GNUC__) && (defined(__x86_64__) || defined(__aarch64__))
#		define HL_TLAB_STATIC_TLS
#	endif
#endif

/* Per-thread allocation buffers (TLAB) and the compact fixed-size fast path. */
#if defined(HL_THREADS) && !defined(GC_DEBUG) && !defined(GC_MEMCHK) && !defined(HL_GC_LIFETIME)
#	define GC_TLAB
#	define GC_ALLOC_FAST_SUPPORTED
#endif

/* JIT-compiled inline small-object and integer-box allocation requires both
 * TLABs and a static thread-pointer offset to reach current_thread inline.
 * C/AOT inline allocation (hl_c_alloc_supported) works on all GC_TLAB targets. */
#if defined(GC_TLAB) && defined(HL_TLAB_STATIC_TLS)
#	define GC_JIT_INLINE_ALLOC
#endif

/* Systems whose compiled code (JIT or AOT C) may turn young collections on
 * automatically when full collections become costly. */
#if (defined(__linux__) || defined(__APPLE__)) && defined(HL_64) && defined(HL_THREADS) && !defined(__ANDROID__) && !defined(HL_GC_LINES) && !defined(HL_GC_LIFETIME)
#	define GC_YOUNG_BUILD 1
#else
#	define GC_YOUNG_BUILD 0
#endif

/* Keep a bounded cache of empty pages for reuse by default (HL_GC_KEEP_EMPTY=0
 * disables it). Off in debug, console, and Wasm builds. */
#if !defined(GC_DEBUG) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
#	define GC_KEEP_EMPTY_DEFAULT 1
#else
#	define GC_KEEP_EMPTY_DEFAULT 0
#endif

/*
 * Releasing the memory of a mapped, empty page. The page stays mapped and may
 * later read as zeros, as its old contents, or as a mix of both.
 *
 *   Target           | gc_vm_release_lazy | gc_vm_release_eager
 *   -----------------+--------------------+--------------------
 *   Linux, Android   | MADV_FREE          | MADV_DONTNEED
 *   macOS, BSD       | MADV_FREE          | MADV_FREE
 *   Windows          | unsupported        | MEM_RESET
 *   console, Wasm    | unsupported        | nothing
 */

#if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN)
#	include <errno.h>
#	include <sys/mman.h>
#endif

/* Offers the memory to the OS, which takes it only under pressure: writing to a
 * page before then keeps it. False where unsupported, or when the call failed,
 * and the caller then releases it eagerly. */
static inline bool gc_vm_release_lazy( void *base, size_t size ) {
#if !defined(HL_WIN) && !defined(HL_CONSOLE) && !defined(HL_EMSCRIPTEN) && defined(MADV_FREE)
	return madvise(base,size,MADV_FREE) == 0;
#else
	(void)base; (void)size;
	return false;
#endif
}

/* Releases the memory as firmly as the system allows while keeping the mapping.
 * macOS has nothing firmer than MADV_FREE that leaves the page usable as is. */
static inline void gc_vm_release_eager( void *base, size_t size ) {
#if defined(HL_WIN)
	VirtualAlloc(base,size,MEM_RESET,PAGE_READWRITE);
#elif defined(HL_CONSOLE) || defined(HL_EMSCRIPTEN)
	(void)base; (void)size;
#elif defined(__linux__)
	madvise(base,size,MADV_DONTNEED);
#elif defined(MADV_FREE)
	madvise(base,size,MADV_FREE);
#else
	posix_madvise(base,size,POSIX_MADV_DONTNEED);
#endif
}

/* Asks for the memory of [ptr, ptr+size) in one call instead of a fault per
 * page. Only the part aligned for systems with pages of up to 16 KB is asked
 * for, so size must be well over 32 KB. True when that part was populated;
 * false where unsupported (Linux before 5.14, and other systems). Callers hold
 * the global GC lock. */
static inline bool gc_vm_prefault( void *ptr, size_t size ) {
#if defined(__linux__) && !defined(GC_DEBUG)
#	ifndef MADV_POPULATE_WRITE
#		define MADV_POPULATE_WRITE 23
#	endif
	static bool unsupported = false; // kernels before 5.14, or with larger pages
	if( unsupported ) return false;
	int_val from = ((int_val)ptr + 0x3FFF) & ~(int_val)0x3FFF;
	int_val to = ((int_val)ptr + size) & ~(int_val)0x3FFF;
	if( madvise((void*)from,(size_t)(to - from),MADV_POPULATE_WRITE) == 0 )
		return true;
	if( errno == EINVAL )
		unsupported = true;
#else
	(void)ptr; (void)size;
#endif
	return false;
}

/* JIT W^X. Apple arm64 toggles MAP_JIT pages per thread; Android flips whole
 * mappings with mprotect (hl_android_jit_* in gc.c); elsewhere JIT pages are
 * writable and executable and these do nothing. */
#if defined(__APPLE__) && defined(__aarch64__)
#	include <pthread.h>
#	include <libkern/OSCacheControl.h>
#endif

/* Whether the calling thread sees MAP_JIT pages as executable or writable. */
static inline void gc_jit_thread_protect( bool executable ) {
#if defined(__APPLE__) && defined(__aarch64__)
	pthread_jit_write_protect_np(executable);
#else
	(void)executable;
#endif
}

/* Makes instructions just written visible to execution. */
static inline void gc_jit_flush_icache( void *code, int size ) {
	if( !code || size <= 0 ) return;
#if defined(__APPLE__) && defined(__aarch64__)
	sys_icache_invalidate(code,(size_t)size);
#elif defined(__aarch64__) || defined(__arm__)
	__builtin___clear_cache((char*)code,(char*)code + (size_t)size);
#endif
}

#endif /* HL_GC_PLATFORM_H */
