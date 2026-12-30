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
 * Capability matrix (release 64-bit threaded builds):
 *   Target          | GC_TLAB | GC_ALLOC_FAST | HL_TLAB_STATIC_TLS | GC_JIT_INLINE_ALLOC | GC_YOUNG_BUILD | GC_KEEP_EMPTY_DEFAULT
 *   ----------------+---------+---------------+--------------------+---------------------+----------------+----------------------
 *   linux-x64       |   yes   |      yes      |        yes         |         yes         |      yes       |          yes
 *   linux-arm64     |   yes   |      yes      |        yes         |         yes         |      yes       |          yes
 *   macos-arm64/x64 |   yes   |      yes      |        no (TLV)    |         no (AOT ok) |      yes       |          yes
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

#endif /* HL_GC_PLATFORM_H */
