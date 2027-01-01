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
#ifndef HL_H
#define HL_H

/**
	Detailed documentation can be found here:
	https://github.com/HaxeFoundation/hashlink/wiki/
**/

#define HL_VERSION	0x020000

#if defined(_WIN32)
#	define HL_WIN
#	if !defined(_DURANGO) && !defined(_GAMING_XBOX)
#		define HL_WIN_DESKTOP
#	endif
#endif

#if defined(__APPLE__) || defined(__MACH__) || defined(macintosh)
#include <TargetConditionals.h>
#if TARGET_OS_IOS
#define HL_IOS
#elif TARGET_OS_TV
#define HL_TVOS
#elif TARGET_OS_MAC
#define HL_MAC
#endif
#endif

#ifdef __ANDROID__
#	define HL_ANDROID
#endif

#if defined(linux) || defined(__linux__)
#	define HL_LINUX
#	ifndef _GNU_SOURCE
#		define _GNU_SOURCE
#	endif
#endif

#if defined(__EMSCRIPTEN__)
#	define HL_EMSCRIPTEN
#	ifndef _GNU_SOURCE
#		define _GNU_SOURCE
#	endif
#endif

#if defined(HL_IOS) || defined(HL_ANDROID) || defined(HL_TVOS)
#	define HL_MOBILE
#endif

#ifdef __ORBIS__
#	define HL_PS
#endif

#ifdef __NX__
#	define HL_NX
#endif

#ifdef _DURANGO
#	define HL_XBO
#endif

#ifdef _GAMING_XBOX
#	define HL_XBS
#endif

#if defined(HL_PS) || defined(HL_NX) || defined(HL_XBO) || defined(HL_XBS) || defined(HL_OS)
#	define HL_CONSOLE
#endif

#if (defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)) && !defined(HL_CONSOLE)
#	define HL_BSD
#endif

#if defined(_64BITS) || defined(__x86_64__) || defined(_M_X64) || defined(__LP64__) || defined(__wasm64__)
#	define HL_64
#endif

#if defined(__GNUC__)
#	define HL_GCC
#endif

#if defined(__MINGW32__)
#	define HL_MINGW
#endif

#if defined(__CYGWIN__)
#	define HL_CYGWIN
#endif

#if defined(__llvm__)
#	define HL_LLVM
#endif

#if defined(__clang__)
#	define HL_CLANG
#endif

#if defined(_MSC_VER)
#	define HL_VCC
#	pragma warning(disable:4996) // remove deprecated C API usage warnings
#	pragma warning(disable:4055) // void* - to - function cast
#	pragma warning(disable:4152) // void* - to - function cast
#	pragma warning(disable:4201) // anonymous struct
#	pragma warning(disable:4127) // while( true )
#	pragma warning(disable:4710) // inline disabled
#	pragma warning(disable:4711) // inline activated
#	pragma warning(disable:4255) // windows include
#	pragma warning(disable:4820) // windows include
#	pragma warning(disable:4668) // windows include
#	pragma warning(disable:4738) // return float bad performances
#	pragma warning(disable:4061) // explicit values in switch
#	if (_MSC_VER >= 1920)
#		pragma warning(disable:5045) // spectre
#	endif
#endif

#if defined(HL_VCC) || defined(HL_MINGW) || defined(HL_CYGWIN)
#	define HL_WIN_CALL
#endif

#ifdef _DEBUG
#	define HL_DEBUG
#endif

#ifndef HL_CONSOLE
#	define HL_TRACK_ENABLE
#endif

#ifndef HL_NO_THREADS
#	define HL_THREADS
#	ifdef HL_VCC
#		define HL_THREAD_VAR __declspec( thread )
#		define HL_THREAD_STATIC_VAR HL_THREAD_VAR static
#	else
#		define HL_THREAD_VAR __thread
#		define HL_THREAD_STATIC_VAR static HL_THREAD_VAR
#	endif
#else
#	define HL_THREAD_VAR
#	define HL_THREAD_STATIC_VAR static
#endif

#if defined(HL_VCC) && defined(__SANITIZE_ADDRESS__)
#	include <sanitizer/asan_interface.h>
#	define ASAN_JIT_STACK(ptr,size)	__asan_unpoison_memory_region(ptr,size)
#	define ASAN_DISABLE				__declspec(no_sanitize_address)
#else
#	define ASAN_JIT_STACK(ptr,size)
#	define ASAN_DISABLE
#endif

#include <stddef.h>
#include <stdint.h>

#ifndef HL_EXPORT
#	ifdef HL_WIN
#		define HL_EXPORT __declspec( dllexport )
#	elif defined(HL_GCC) || defined(HL_CLANG)
#		define HL_EXPORT __attribute__((visibility("default")))
#	else
#		define HL_EXPORT
#	endif
#endif

/* A program that links libhl statically on Windows (an executable compiled ahead of time) defines HL_IMPORT as extern: its
   references to libhl are then direct, not through a DLL's import table. */
#ifndef HL_IMPORT
#	ifdef HL_WIN
#		define HL_IMPORT __declspec( dllimport )
#	else
#		define HL_IMPORT extern
#	endif
#endif

#ifdef HL_64
#	define HL_WSIZE 8
#	define IS_64	1
#	if defined(HL_VCC) || defined(HL_MINGW)
#		define _PTR_FMT	L"%IX"
#	else
#		define _PTR_FMT	u"%lX"
#	endif
#else
#	define HL_WSIZE 4
#	define IS_64	0
#	if defined(HL_VCC) || defined(HL_MINGW)
#		define _PTR_FMT	L"%IX"
#	else
#		define _PTR_FMT	u"%X"
#	endif
#endif

#ifdef __cplusplus
#	ifndef HL_EXTERN_C
#		define HL_EXTERN_C	extern "C"
# 	endif
#	define C_FUNCTION_BEGIN HL_EXTERN_C {
#	define C_FUNCTION_END	};
#else
#	ifndef HL_EXTERN_C
#		define HL_EXTERN_C
# 	endif
#	define C_FUNCTION_BEGIN
#	define C_FUNCTION_END
#endif

typedef intptr_t int_val;
typedef long long int64;
typedef unsigned long long uint64;

#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <memory.h>

/* With HL_LIBHL_IN_VM the VM's own objects are linked with libhl's, in hl or in a static library of the VM, so they
   reference its functions directly: an import would resolve in a static program only if something else pulled in the
   object that defines the function. */
#if defined(LIBHL_EXPORTS)
#define HL_API extern HL_EXPORT
#elif defined(LIBHL_STATIC) || defined(HL_LIBHL_IN_VM)
#define HL_API extern
#else
#define	HL_API HL_IMPORT
#endif

#if defined(HL_VCC)
#define HL_INLINE __inline
#else
#define HL_INLINE inline
#endif

// -------------- UNICODE -----------------------------------

#if defined(HL_WIN)
#	include <wchar.h>
typedef wchar_t	uchar;
#	define USTR(str)	L##str
#else
#	include <stdarg.h>
#if defined(HL_IOS) || defined(HL_TVOS) || defined(HL_MAC)
#include <stddef.h>
#include <stdint.h>
#if !defined(__cplusplus) || (__cplusplus < 201103L && !defined(_LIBCPP_VERSION))
typedef uint16_t char16_t;
typedef uint32_t char32_t;
#endif
#else
#	include <uchar.h>
#endif
typedef char16_t uchar;
#	undef USTR
#	define USTR(str)	u##str
#endif

C_FUNCTION_BEGIN
HL_API double utod( const uchar *str, uchar **end );
HL_API int utoi( const uchar *str, uchar **end );
HL_API int ustrlen( const uchar *str );
HL_API uchar *ustrdup( const uchar *str );
HL_API int ucmp( const uchar *a, const uchar *b );
HL_API int utostr( char *out, int out_size, const uchar *str );
HL_API int usprintf( uchar *out, int out_size, const uchar *fmt, ... );
HL_API int uvszprintf( uchar *out, int out_size, const uchar *fmt, va_list arglist );
HL_API void uprintf( const uchar *fmt, const uchar *str );
C_FUNCTION_END

#if defined(HL_VCC)
#	define hl_debug_break()	if( hl_detect_debugger() ) __debugbreak()
#elif defined(HL_PS) && defined(_DEBUG)
#	define hl_debug_break()	__debugbreak()
#elif defined(HL_NX)
C_FUNCTION_BEGIN
HL_API void hl_debug_break( void );
C_FUNCTION_END
#elif !defined(HL_CONSOLE)

// use __builtin_debugtrap when available
// fall back to breakpoint instructions for certain architectures
// else raise SIGTRAP
#	ifdef __has_builtin
#	if __has_builtin(__builtin_debugtrap)
#	define USE_BUILTIN_DEBUG_TRAP 1
#	endif
#	endif

#	ifdef USE_BUILTIN_DEBUG_TRAP
#	define hl_debug_break() \
		if( hl_detect_debugger() ) \
			__builtin_debugtrap()
#	elif defined(__x86_64__) || defined(__i386__)
#	define hl_debug_break() \
		if( hl_detect_debugger() ) \
			__asm__("int3;")
#	elif defined(__aarch64__)
#	define hl_debug_break() \
		if( hl_detect_debugger() ) \
			__asm__("brk #0xf000;")
#	elif defined(__riscv)
#	define hl_debug_break() \
		if( hl_detect_debugger() ) \
			__asm__("ebreak;")
#	else
#	include <signal.h>
#	define hl_debug_break() \
		if( hl_detect_debugger() ) \
			raise(SIGTRAP)
#	endif
#undef USE_BUILTIN_DEBUG_TRAP
#else
#	define hl_debug_break()
#endif

#ifdef HL_VCC
#	define HL_NO_RETURN(f) __declspec(noreturn) f
#else
#	define HL_NO_RETURN(f) f __attribute__((noreturn))
#endif
/* Keep a bad exception-jump callback from turning a violated noreturn
   contract into undefined control flow (commonly an optimized spin). */
#define HL_UNREACHABLE abort()

// ---- TYPES -------------------------------------------

typedef enum {
	HVOID	= 0,
	HUI8	= 1,
	HUI16	= 2,
	HI32	= 3,
	HI64	= 4,
	HF32	= 5,
	HF64	= 6,
	HBOOL	= 7,
	HBYTES	= 8,
	HDYN	= 9,
	HFUN	= 10,
	HOBJ	= 11,
	HARRAY	= 12,
	HTYPE	= 13,
	HREF	= 14,
	HVIRTUAL= 15,
	HDYNOBJ = 16,
	HABSTRACT=17,
	HENUM	= 18,
	HNULL	= 19,
	HMETHOD = 20,
	HSTRUCT	= 21,
	HPACKED = 22,
	HGUID	= 23,
	// ---------
	HENUMTAG = 24,
	HLAST	= 25,
	_H_FORCE_INT = 0x7FFFFFFF
} hl_type_kind;

typedef struct hl_type hl_type;

/* A nominal four-byte enum carrier. Cache slots belong to the module's ordinary GC-rooted globals. */
typedef struct {
	hl_type *boxed_type;
	int ncases;
	int *cache_globals;
	void ***cache_slots;
} hl_type_enum_tag;
typedef struct _hl_array_access hl_array_access;
typedef struct hl_runtime_obj hl_runtime_obj;
typedef struct hl_alloc_block hl_alloc_block;
typedef struct { hl_alloc_block *cur; } hl_alloc;
typedef struct _hl_field_lookup hl_field_lookup;

typedef struct {
	hl_alloc alloc;
	void **functions_ptrs;
	hl_type **functions_types;
} hl_module_context;

typedef struct {
	hl_type **args;
	hl_type *ret;
	int nargs;
	// storage for closure
	hl_type *parent;
	struct {
		hl_type_kind kind;
		void *p;
	} closure_type;
	struct {
		hl_type **args;
		hl_type *ret;
		int nargs;
		hl_type *parent;
	} closure;
} hl_type_fun;

typedef struct {
	const uchar *name;
	hl_type *t;
	int hashed_name;
} hl_obj_field;

typedef struct {
	const uchar *name;
	int findex;
	int pindex;
	int hashed_name;
} hl_obj_proto;

typedef struct {
	int nfields;
	int nproto;
	int nbindings;
	const uchar *name;
	hl_type *super;
	hl_obj_field *fields;
	hl_obj_proto *proto;
	int *bindings;
	void **global_value;
	hl_module_context *m;
	hl_runtime_obj *rt;
	/*
		The interfaces the type itself declares, closed over their bases, as their virtual types (HLB 11, section code version
		3): what a reflective type test of an interface reads, a base type's list for what it implements; none from older code.
	*/
	int nimplements;
	hl_type **implements;
} hl_type_obj;

typedef struct {
	hl_obj_field *fields;
	int nfields;
	// runtime
	int dataSize;
	int *indexes;
	hl_field_lookup *lookup;
	const uchar *nominal_identity;
} hl_type_virtual;

typedef struct {
	const uchar *name;
	int nparams;
	hl_type **params;
	int size;
	bool hasptr;
	int *offsets;
} hl_enum_construct;

typedef struct {
	const uchar *name;
	int nconstructs;
	hl_enum_construct *constructs;
	void **global_value;
} hl_type_enum;

/*
	How a scalar type's value relates to its storage: as stored, or an 8- or 16-bit type whose bits hold a signed value, or a
	32- or 64-bit one whose bits hold an unsigned value. Typed code reads such a field by its width; boxing, conversions and
	text read the value it holds. The bytecode writes one as HFLAVORED, then the storage kind and the value kind.
*/
#define HL_VALUE_AS_STORED	0
#define HL_VALUE_SIGNED		1
#define HL_VALUE_UNSIGNED	2
#define HFLAVORED			0x7F
#define hl_is_flavored(t)	(((t)->kind == HUI8 || (t)->kind == HUI16 || (t)->kind == HI32 || (t)->kind == HI64) && (t)->value_kind != HL_VALUE_AS_STORED)
/* A UInt64: its value may not fit the int64 its bits are read as. */
#define hl_is_unsigned64(t)	((t)->kind == HI64 && (t)->value_kind == HL_VALUE_UNSIGNED)

struct hl_type {
	hl_type_kind kind;
	/*
		An object or struct type's dense class id, which its module gives it (HLB 10, HLB 9 sections), or -1: the key of the
		compiler's interface dispatch tables (`hl_class_id`). Other kinds leave it unspecified. It sits in the padding after
		`kind` on 64-bit targets, so the struct's size and every later offset stay as they were.
	*/
	int class_id;
	union {
		const uchar *abs_name;
		int value_kind;
		hl_type_fun *fun;
		hl_type_obj *obj;
		hl_type_enum *tenum;
		hl_type_enum_tag *tenumtag;
		hl_type_virtual *virt;
		hl_type	*tparam;
		hl_array_access *array_access;
	};
	void **vobj_proto;
	unsigned int *mark_bits;
	void *gc_owner;
};

C_FUNCTION_BEGIN

HL_API int hl_type_size( hl_type *t );
HL_API bool hl_integer_value( void *data, hl_type *t, int64 *value );
#define hl_pad_size(size,t)	((t)->kind == HVOID ? 0 : ((-(size)) & (hl_type_size(t) - 1)))
HL_API int hl_pad_struct( int size, hl_type *t );

HL_API hl_runtime_obj *hl_get_obj_rt( hl_type *ot );
HL_API hl_runtime_obj *hl_get_obj_proto( hl_type *ot );
HL_API void hl_flush_proto( hl_type *ot );
HL_API void hl_init_enum( hl_type *et, hl_module_context *m );

/* -------------------- VALUES ------------------------------ */

typedef unsigned char vbyte;

typedef struct {
	hl_type *t;
#	ifndef HL_64
	int __pad; // force align on 16 bytes for double
#	endif
	union {
		bool b;
		unsigned char ui8;
		unsigned short ui16;
		int i;
		float f;
		double d;
		vbyte *bytes;
		void *ptr;
		int64 i64;
	} v;
} vdynamic;

typedef struct {
	hl_type *t;
	/* fields data */
} vobj;

typedef struct _vvirtual vvirtual;
struct _vvirtual {
	hl_type *t;
	vdynamic *value;
	vvirtual *next;
};

#define hl_vfields(v) ((void**)(((vvirtual*)(v))+1))

typedef struct {
	hl_type *t;
	hl_type *at;
	int size;
	int capacity; // allocated element capacity; preserves the 16-byte header alignment
	vbyte *data; // backing allocation base or shared type word at zero capacity
} varray;

// The leading fields of a Haxe `runtime.memory.Span`: `length` elements from `base`, which may lie inside the block
// `owner` starts. The collector keeps a block alive only from its start, so `owner` is what holds the memory; it is
// null for memory the collector does not own.
typedef struct {
	hl_type *t;
	vbyte *base;
	int length;
	vbyte *owner;
} vspan;

/* Optional access for arrays whose elements are not stored as a contiguous native array. */
struct _hl_array_access { vdynamic *(*read)(varray *array, int index); };

typedef struct _vclosure {
	hl_type *t;
	void *fun;
	int hasValue;
#	ifdef HL_64
	int stackCount;
#	endif
	void *value;
} vclosure;

typedef struct {
	vclosure cl;
	vclosure *wrappedFun;
} vclosure_wrapper;

struct _hl_field_lookup {
	hl_type *t;
	int hashed_name;
	int field_index; // negative or zero : index in methods
};

typedef struct {
	void *ptr;
	hl_type *closure;
	int fid;
} hl_runtime_binding;

/* Private method metadata: excluded from ordinary prototypes and reflection. */
#define HL_PROTO_TYPED_ENTRY (-2)

struct hl_runtime_obj {
	hl_type *t;
	// absolute
	int nfields;
	int nproto;
	int size;
	int nmethods;
	int nbindings;
	unsigned char pad_size;
	unsigned char largest_field;
	bool hasPtr;
	void **methods;
	int *fields_indexes;
	hl_runtime_binding *bindings;
	hl_runtime_obj *parent;
	const uchar *(*toStringFun)( vdynamic *obj );
	int (*compareFun)( vdynamic *a, vdynamic *b );
	vdynamic *(*castFun)( vdynamic *obj, hl_type *t );
	vdynamic *(*getFieldFun)( vdynamic *obj, int hfield );
	// relative
	int nlookup;
	int ninterfaces;
	hl_field_lookup *lookup;
	int *interfaces;
	// __string returns a String object rather than UTF-16 bytes
	bool toStringObject;
	volatile bool allocation_ready; // Published after lazy prototype initialization completes.
	void *typed_methods; // Immutable private value-ABI method table; metadata, not instance storage.
};

typedef struct {
	hl_type *t;
	hl_field_lookup *lookup;
	char *raw_data;
	void **values;
	int nfields;
	int raw_size;
	int nvalues;
	vvirtual *virtuals;
} vdynobj;

#define HL_DYNOBJ_INDEX_SHIFT 17
#define HL_DYNOBJ_INDEX_MASK ((1 << HL_DYNOBJ_INDEX_SHIFT) - 1)

typedef struct _venum {
	hl_type *t;
	int index;
} venum;

HL_API hl_type hlt_void;
HL_API hl_type hlt_i32;
HL_API hl_type hlt_i64;
HL_API hl_type hlt_f64;
HL_API hl_type hlt_f32;
HL_API hl_type hlt_dyn;
HL_API hl_type hlt_array;
// The type word of an array's storage block (hl_alloc_array), which code never reads: hlt_array is the header's.
HL_API hl_type hlt_array_storage;
HL_API hl_type hlt_bytes;
HL_API hl_type hlt_dynobj;
HL_API hl_type hlt_bool;

// Boxes for small Ints, shared by every conversion of such a value to Dynamic or Null<Int> (from the JIT and the runtime):
// the box of v is hl_static_ints()[v - HL_STATIC_INT_MIN] when 0 <= v - HL_STATIC_INT_MIN < HL_STATIC_INT_COUNT.
#define HL_STATIC_INT_MIN (-128)
#define HL_STATIC_INT_COUNT 1152
HL_API vdynamic *hl_static_ints( void );
HL_API hl_type hlt_abstract;



#if defined(HL_WIN)
typedef uchar pchar;
#define pstrchr wcschr
#define pstrlen	ustrlen
#else
typedef char pchar;
#define pstrchr strchr
#define pstrlen	strlen
#define HL_UTF8PATH
#endif

#include <setjmp.h>

struct hl_buffer;
typedef struct {
	pchar* file_path;
	pchar** sys_args;
	int sys_nargs;
	void (*throw_jump)(jmp_buf, int);
	uchar* (*resolve_symbol)(void* addr, uchar* out, int* outSize);
	int (*capture_stack)(void** stack, int size);
	bool (*capture_break_context)(void **rip, void **regs);
	bool (*reload_check)(vbyte* alt_file);
	void* (*static_call)(void* fun, hl_type* t, void** args, vdynamic* out);
	void* (*get_wrapper)(hl_type* t);
	void (*profile_event)(int code, vbyte *data, int len);
	void (*before_exit)();
	void (*stop_profiler)();
	void (*free_jit_support)();
	void (*free_runtime_retirements)();
	void (*free_module_registry)();
	void (*debug_module_removed)(void *module);
	void (*vtune_init)();
	bool (*load_plugin)( pchar *file );
	vdynamic* (*resolve_type)( hl_type *t, hl_type *gt );
	bool static_call_ref;
	int closure_stack_capture;
	bool is_debugger_enabled;
	bool is_debugger_attached;
	void (*thread_registered)();
	void (*thread_unregistered)();
	/* True while a profiler records events, so callers can skip building event payloads otherwise. */
	bool (*profile_recording)();
	/* Writes the embedder's text for an enum or abstract value and answers true, or answers false to let the VM print it. */
	bool (*value_text)( struct hl_buffer *b, vdynamic *v );
	/* Enable startup SATB concurrent marking (--gc-concurrent-mark); overridden by HL_GC_CONCURRENT_MARK when set. */
	bool gc_concurrent_mark;
	/* Compile JIT code without the card marks young collections need, which keeps them off (--gc-full-only): for a program that
	 * gains nothing by them, as its stores' code is shorter. HL_GC_YOUNG=auto wins over it. */
	bool gc_full_only;
} hl_setup_t;

HL_API hl_setup_t hl_setup;
HL_API void hl_sys_init();

HL_API double hl_nan( void );
HL_API bool hl_is_dynamic( hl_type *t );
HL_API bool hl_is_ptr( hl_type *t );
HL_API bool hl_same_type( hl_type *a, hl_type *b );
HL_API bool hl_safe_cast( hl_type *t, hl_type *to );

#define hl_aptr(a,t)	((t*)(((varray*)(a))->data + HL_WSIZE))

HL_API varray *hl_alloc_array( hl_type *t, int size );
HL_API void hl_array_reserve( varray *a, int capacity );
HL_API void hl_array_check( varray *a, int index );
HL_API void hl_array_ensure( varray *a, int index );
HL_API HL_NO_RETURN( void hl_array_out_of_bounds( varray *a, int index ) );
HL_API vdynamic *hl_alloc_dynamic( hl_type *t );

HL_API vdynamic *hl_alloc_dynbool( bool b );
HL_API vdynamic *hl_alloc_obj( hl_type *t );
// Non-zero while small allocations must leave the thread's buffers: compiled code and the collector's fast
// path test `any` alone. Each reason has its own byte, so the code setting one needs no lock against another.
enum { HL_ALLOC_BLOCKED_FLAGS, HL_ALLOC_BLOCKED_CENSUS, HL_ALLOC_BLOCKED_CALLBACK, HL_ALLOC_BLOCKED_TRACK, HL_ALLOC_BLOCKED_WORLD };
typedef union {
	volatile unsigned char why[8];
	volatile uint64 any;
} hl_alloc_block_state;
HL_API hl_alloc_block_state hl_alloc_blocked;

/* The allocation buffers (`gc_tlab`) of the program's only registered thread, for compiled code where reading the thread's
   own takes a call (gc_inline.h). Set by the first registration, cleared for good when a second thread registers or that
   thread unregisters, and NULL from then on. */
HL_API void *hl_gc_sole_tlab;

// Private JIT/runtime contract. The descriptor belongs to one compiled function.
typedef struct {
	void *address;
	uint64 mask;
	int bytes;
} hl_jit_alloc_guard;
typedef struct {
	hl_type *type;
	hl_runtime_obj *runtime; // NULL for a fixed primitive box.
	int tls_offset, slot_offset, block;
	int sample_offset; // in gc_tlab: the int64 countdown to the next allocation profiling sample
	int line_bitmap_bytes; // >0 on a line page: offset of `ends` bitmap from 64 KB page base (`starts` is at base).
	hl_jit_alloc_guard guards[8];
	int nguards;
} hl_jit_alloc_data;
/* The owner whose pages hold `block` (gc.c), or NULL for the collector's own pages: where its growth goes. */
HL_API void *hl_gc_owner_of( void *block );

HL_API bool hl_jit_alloc_supported( void );
HL_API bool hl_jit_alloc_prepare(hl_type *type, hl_jit_alloc_data *data);
HL_API bool hl_c_alloc_supported( void );
HL_API bool hl_c_alloc_prepare(hl_type *type, hl_jit_alloc_data *data);
HL_API bool hl_jit_box_prepare(hl_type *type, hl_jit_alloc_data *data);
HL_API vdynamic *hl_jit_box_slow(hl_type *type);
HL_API vdynamic *hl_jit_alloc_slow(hl_type *type);
HL_API venum *hl_enum_tag_box( hl_type *t, int tag );
HL_API int hl_enum_tag_unbox( hl_type *t, vdynamic *value );
HL_API venum *hl_alloc_enum( hl_type *t, int index );
HL_API vvirtual *hl_alloc_virtual( hl_type *t );
HL_API vdynobj *hl_alloc_dynobj( void );
HL_API vbyte *hl_alloc_bytes( int size );
HL_API vbyte *hl_copy_bytes( const vbyte *byte, int size );
HL_API int hl_utf8_length( const vbyte *s, int pos );
HL_API int hl_from_utf8( uchar *out, int outLen, const char *str );
HL_API char *hl_to_utf8( const uchar *bytes );
HL_API uchar *hl_to_utf16( const char *str );
HL_API uchar *hl_guid_str( int64 guid, uchar buf[14] );
HL_API vdynamic *hl_virtual_make_value( vvirtual *v );
HL_API hl_obj_field *hl_obj_field_fetch( hl_type *t, int fid );

HL_API int hl_hash( vbyte *name );
HL_API int hl_hash_utf8( const char *str ); // no cache
HL_API int hl_hash_gen( const uchar *name, bool cache_name );
/* hl_hash_gen that caches a name which stays where it is for as long as the process, without copying it. */
HL_API int hl_hash_lasting( const uchar *name );
/* `hl_hash_lasting` for many names at once, each at its offset from `names` with the hash it was already given. Answers -1,
   or the index of the first name whose hash another name holds, after which none is registered. */
HL_API int hl_hash_register_lasting( const uchar *names, const int *offsets, const int *hashes, int count );
HL_API vbyte *hl_field_name( int hash );

/* What a failed runtime check found, in the order of Haxeon's std.RuntimeErrorKind. */
#define HL_ERROR_INDEX_OUT_OF_BOUNDS 0
#define HL_ERROR_NULL_ACCESS 1
#define HL_ERROR_INVALID_CAST 2
#define HL_ERROR_INVALID_LENGTH 3
#define HL_ERROR_INVALID_STATE 4

/* An error naming what the check found; `hl_error` is one of the runtime's own state. */
#define hl_error_kind(kind, msg, ...) hl_throw_error(kind, hl_alloc_strbytes(USTR(msg), ## __VA_ARGS__))
#define hl_error(msg, ...) hl_error_kind(HL_ERROR_INVALID_STATE, msg, ## __VA_ARGS__)

HL_API vdynamic *hl_alloc_strbytes( const uchar *msg, ... );
HL_API void hl_assert( void );
HL_API HL_NO_RETURN( void hl_throw( vdynamic *v ) );
HL_API HL_NO_RETURN( void hl_rethrow( vdynamic *v ) );
HL_API HL_NO_RETURN( void hl_null_access( void ) );
/* Throws a runtime error of `kind` whose message is `message` (UCS-2 bytes): as the program's thrower makes it, or as the
   bytes when none is installed. */
HL_API HL_NO_RETURN( void hl_throw_error( int kind, vdynamic *message ) );
HL_API void hl_set_error_thrower( void (*thrower)( int kind, vdynamic *message ) );
HL_API void hl_dump_stack( void );
HL_API void hl_print_uncaught_exception( vdynamic *exc );
HL_API varray *hl_exception_stack( void );
HL_API bool hl_detect_debugger( void );
HL_API bool hl_stack_overflow_recover( void );

HL_API vvirtual *hl_to_virtual( hl_type *vt, vdynamic *obj );
HL_API void hl_init_virtual( hl_type *vt, hl_module_context *ctx );
HL_API hl_field_lookup *hl_lookup_find( hl_field_lookup *l, int size, int hash );
HL_API hl_field_lookup *hl_lookup_insert( hl_field_lookup *l, int size, int hash, hl_type *t, int index );

HL_API int hl_dyn_geti( vdynamic *d, int hfield, hl_type *t );
HL_API int64 hl_dyn_geti64( vdynamic *d, int hfield );
HL_API void *hl_dyn_getp( vdynamic *d, int hfield, hl_type *t );
HL_API float hl_dyn_getf( vdynamic *d, int hfield );
HL_API double hl_dyn_getd( vdynamic *d, int hfield );

HL_API int hl_dyn_casti( void *data, hl_type *t, hl_type *to );
HL_API int64 hl_dyn_casti64( void *data, hl_type *t );
HL_API void *hl_dyn_castp( void *data, hl_type *t, hl_type *to );
HL_API float hl_dyn_castf( void *data, hl_type *t );
HL_API double hl_dyn_castd( void *data, hl_type *t );

#define hl_invalid_comparison 0xAABBCCDD
HL_API int hl_dyn_compare( vdynamic *a, vdynamic *b );
HL_API vdynamic *hl_make_dyn( void *data, hl_type *t );
#define HL_BOX_NONE		0
#define HL_BOX_INTEGER	1
#define HL_BOX_FLOAT	2
#define HL_BOX_UNSIGNED	3
HL_API int hl_box_number( vdynamic *v, int64 *integer, double *number );
HL_API void hl_write_dyn( void *data, hl_type *t, vdynamic *v, bool is_tmp );

HL_API void hl_dyn_seti( vdynamic *d, int hfield, hl_type *t, int value );
HL_API void hl_dyn_seti64( vdynamic *d, int hfield, int64 value );
HL_API void hl_dyn_setp( vdynamic *d, int hfield, hl_type *t, void *ptr );
HL_API void hl_dyn_setf( vdynamic *d, int hfield, float f );
HL_API void hl_dyn_setd( vdynamic *d, int hfield, double v );

typedef enum {
	OpAdd,
	OpSub,
	OpMul,
	OpMod,
	OpDiv,
	OpShl,
	OpShr,
	OpUShr,
	OpAnd,
	OpOr,
	OpXor,
	OpLast
} DynOp;
HL_API vdynamic *hl_dyn_op( int op, vdynamic *a, vdynamic *b );

HL_API vclosure *hl_alloc_closure_void( hl_type *t, void *fvalue );
HL_API vclosure *hl_alloc_closure_ptr( hl_type *fullt, void *fvalue, void *ptr );
HL_API vclosure *hl_make_fun_wrapper( vclosure *c, hl_type *to );
HL_API void *hl_wrapper_call( void *value, void **args, vdynamic *ret );
HL_API void *hl_dyn_call_obj( vdynamic *obj, hl_type *ft, int hfield, void **args, vdynamic *ret );
HL_API vdynamic *hl_dyn_call( vclosure *c, vdynamic **args, int nargs );
HL_API vdynamic *hl_dyn_call_safe( vclosure *c, vdynamic **args, int nargs, bool *isException );

/*
	These macros should be only used when the closure `cl` has been type checked beforehand
	so you are sure it's of the used typed. Otherwise use hl_dyn_call
*/
#define hl_call0(ret,cl) \
	(cl->hasValue ? ((ret(*)(vdynamic*))cl->fun)((vdynamic*)cl->value) : ((ret(*)())cl->fun)())
#define hl_call1(ret,cl,t,v) \
	(cl->hasValue ? ((ret(*)(vdynamic*,t))cl->fun)((vdynamic*)cl->value,v) : ((ret(*)(t))cl->fun)(v))
#define hl_call2(ret,cl,t1,v1,t2,v2) \
	(cl->hasValue ? ((ret(*)(vdynamic*,t1,t2))cl->fun)((vdynamic*)cl->value,v1,v2) : ((ret(*)(t1,t2))cl->fun)(v1,v2))
#define hl_call3(ret,cl,t1,v1,t2,v2,t3,v3) \
	(cl->hasValue ? ((ret(*)(vdynamic*,t1,t2,t3))cl->fun)((vdynamic*)cl->value,v1,v2,v3) : ((ret(*)(t1,t2,t3))cl->fun)(v1,v2,v3))
#define hl_call4(ret,cl,t1,v1,t2,v2,t3,v3,t4,v4) \
	(cl->hasValue ? ((ret(*)(vdynamic*,t1,t2,t3,t4))cl->fun)((vdynamic*)cl->value,v1,v2,v3,v4) : ((ret(*)(t1,t2,t3,t4))cl->fun)(v1,v2,v3,v4))

// ----------------------- THREADS --------------------------------------------------

struct _hl_thread;
struct _hl_mutex;
struct _hl_semaphore;
struct _hl_condition;
struct _hl_tls;
typedef struct _hl_thread hl_thread;
typedef struct _hl_mutex hl_mutex;
typedef struct _hl_semaphore hl_semaphore;
typedef struct _hl_condition hl_condition;
typedef struct _hl_tls hl_tls;

HL_API hl_thread *hl_thread_start( void *callback, void *param, bool withGC );
HL_API hl_thread *hl_thread_current( void );
#ifndef HLC_H
/* Names a thread for debuggers, crash dumps and profiler captures. */
HL_API void hl_thread_set_name( hl_thread *t, const char *name );
#endif
HL_API void hl_thread_yield(void);
HL_API void hl_register_thread( void *stack_top );
HL_API void hl_unregister_thread( void );

HL_API hl_mutex *hl_mutex_alloc( bool gc_thread );
HL_API hl_mutex *hl_mutex_alloc_raw( bool gc_thread );
HL_API void hl_mutex_acquire( hl_mutex *l );
HL_API bool hl_mutex_try_acquire( hl_mutex *l );
HL_API void hl_mutex_release( hl_mutex *l );
HL_API void hl_mutex_free( hl_mutex *l );
HL_API void hl_mutex_free_raw( hl_mutex *l );

HL_API hl_semaphore *hl_semaphore_alloc(int value);
HL_API void hl_semaphore_acquire(hl_semaphore *sem);
HL_API bool hl_semaphore_try_acquire(hl_semaphore *sem, vdynamic *timeout);
HL_API void hl_semaphore_release(hl_semaphore *sem);
HL_API void hl_semaphore_free(hl_semaphore *sem);

HL_API hl_condition *hl_condition_alloc();
HL_API void hl_condition_acquire(hl_condition *cond);
HL_API bool hl_condition_try_acquire(hl_condition *cond);
HL_API void hl_condition_release(hl_condition *cond);
HL_API void hl_condition_wait(hl_condition *cond);
HL_API bool hl_condition_timed_wait(hl_condition *cond, double timeout);
HL_API void hl_condition_signal(hl_condition *cond);
HL_API void hl_condition_broadcast(hl_condition *cond);
HL_API void hl_condition_free(hl_condition *cond);

HL_API hl_tls *hl_tls_alloc( bool gc_value );
HL_API void hl_tls_set( hl_tls *l, void *value );
HL_API void *hl_tls_get( hl_tls *l );
HL_API void hl_tls_free( hl_tls *l );

#ifndef HLC_H
HL_API void *hl_atomic_load_ptr( void **address );
HL_API void *hl_atomic_store_ptr( void **address, void *value );
#endif

// ----------------------- ALLOC --------------------------------------------------

#define MEM_HAS_PTR(kind)	(!((kind)&2))
#define MEM_KIND_DYNAMIC	0
#define MEM_KIND_RAW		1
#define MEM_KIND_NOPTR		2
#define MEM_KIND_FINALIZER	3
#define MEM_ALIGN_DOUBLE	128
#define MEM_ZERO			256

HL_API void *hl_gc_alloc_gen( hl_type *t, int size, int flags );
HL_API void *hl_gc_alloc_gen_owner( hl_type *t, int size, int flags, void *owner );
HL_API int hl_gc_owner_live_count( void *owner );
HL_API int hl_gc_owner_live_blocks( void *owner, void **blocks, bool *typed, int max );
/* Gives an allocation owner pages of its own; allocating for an unregistered owner does it implicitly. Release returns the
   pages and the slot once the owner has no live allocation. Owners beyond the sixteen slots share one set of pages. */
HL_API void hl_gc_owner_register( void *owner );
HL_API void *hl_gc_lifetime( const char *name );
HL_API void hl_gc_owner_release( void *owner );
HL_API void hl_add_root( void *ptr );
HL_API void hl_add_root_owner( void *ptr, void *owner );
/* `hl_add_root_owner` for each of `count` slots, taking the collector's lock once. */
HL_API void hl_add_roots_owner( void **const *slots, int count, void *owner );
HL_API void hl_remove_root( void *ptr );
HL_API int hl_gc_owner_root_count( void *owner );
HL_API void hl_gc_major( void );
// Frees a block whose only reference the caller holds and drops, without a collection (gc.c).
HL_API void hl_gc_free_block( void *block );
HL_API void hl_gc_collect( void );
/* How full and young collections and marking are arranged (std.memory.CollectorPolicy, in its order). */
#define HL_GC_POLICY_FULL_ONLY 0
#define HL_GC_POLICY_AUTO_YOUNG 1
#define HL_GC_POLICY_KEEP_YOUNG 2
#define HL_GC_POLICY_CONCURRENT_MARK 3
HL_API bool hl_gc_set_policy( int policy );
HL_API void hl_gc_trim( void );
HL_API bool hl_gc_allow_moving( void );
HL_API bool hl_gc_compact( double limit, double least_freed, double least_fraction );
/**
 * Live objects of any of `types` (object types), after a full mark. The array is pinned: every collection marks the
 * objects in it, from the moment the world restarts, until `hl_gc_live_instances_release` frees it.
 */
HL_API int hl_gc_live_instances( hl_type **types, int ntypes, void ***out );
HL_API void hl_gc_live_instances_release( void **instances );
/**
 * Stops every other thread until `hl_gc_exclusive_end`, while the calling thread keeps running managed code: it
 * allocates and collects as usual, and collections keep the others stopped. The caller must not wait for another
 * thread inside the section, which could not run to answer.
 */
HL_API void hl_gc_exclusive_begin( void );
HL_API void hl_gc_exclusive_end( void );
/** Inside an exclusive section: whether another thread's stack or saved registers hold an address in [lo,hi). */
HL_API bool hl_gc_threads_reference( void *lo, void *hi );
/** Inside an exclusive section: 1 when a root holds `value` (`*root` is where), 2 when a thread's stack or registers do (the caller's above `stack_floor`), else 0. */
HL_API int hl_gc_root_holder( void *value, void *stack_floor, void ***root );
/** Live closures whose code is one of `funs` (valueless ones typed in [types_lo,types_hi)), pinned until `hl_gc_live_instances_release`; the count, or -1. */
HL_API int hl_gc_live_closures( void **funs, int nfuns, void *types_lo, void *types_hi, void ***out );
/** A live block other than `skip` holding `target`, with the offset of the word, and whether the block is typed; or NULL. */
HL_API void *hl_gc_find_referrer( void *target, void *skip, int *offset, bool *typed );
HL_API double hl_gc_trigger_bytes( void );
HL_API bool hl_is_gc_ptr( void *ptr );
HL_API int hl_gc_get_memsize( void *ptr );
/** Address-independent identity hash stable across block moves (gc_move.c). */
HL_API unsigned int hl_gc_identity_hash( void *ptr );
/** Fast object identity hash for block-start keys when evacuation is off (gc_move.c). */
HL_API unsigned int hl_gc_obj_hash( void *ptr );
/** Updates identity-hash tracking when a block is copied from `old_ptr` to `new_ptr` during evacuation. */
HL_API void hl_gc_move_record_relocation( void *old_ptr, void *new_ptr );
/** Refcounted native pin: keeps the block containing `ptr` alive and non-movable until matching `hl_gc_unpin`. */
HL_API void hl_gc_pin( void *ptr );
HL_API void hl_gc_unpin( void *ptr );
HL_API bool hl_gc_is_pinned( void *ptr );
/** Whether the GC heap block containing `ptr` is eligible to move during evacuation. */
HL_API bool hl_gc_can_move( void *ptr );
/** Total blocks moved by HL_GC_MOVE_STRESS=1 so far in this process. */
HL_API int64 hl_gc_move_stress_moved_count( void );

HL_API void hl_blocking( bool b );
HL_API bool hl_is_blocking( void );

typedef void (*hl_types_dump)( void (*)( void *, int) );
HL_API void hl_gc_set_dump_types( hl_types_dump tdump );

#define hl_gc_alloc_noptr(size)		hl_gc_alloc_gen(&hlt_bytes,size,MEM_KIND_NOPTR)
#define hl_gc_alloc(t,size)			hl_gc_alloc_gen(t,size,MEM_KIND_DYNAMIC)
#define hl_gc_alloc_raw(size)		hl_gc_alloc_gen(&hlt_abstract,size,MEM_KIND_RAW)
#define hl_gc_alloc_finalizer(size) hl_gc_alloc_gen(&hlt_abstract,size,MEM_KIND_FINALIZER)

HL_API void hl_alloc_init( hl_alloc *a );
HL_API void *hl_malloc( hl_alloc *a, int size );
HL_API void *hl_zalloc( hl_alloc *a, int size );
HL_API void hl_free( hl_alloc *a );

HL_API void hl_global_init( void );
HL_API void hl_global_free( void );
HL_API void hl_global_lock( bool lock );

HL_API void *hl_alloc_executable_memory( int size );
HL_API void hl_free_executable_memory( void *ptr, int size );

// On platforms that enforce W^X for JIT pages (macOS arm64 hardened runtime,
// Android W^X), wrap every write/patch into an executable buffer between
// hl_jit_write_begin_range(code, size) and hl_jit_write_end_range(code, size).
// On Android, freshly allocated blocks start RW and the range-scoped helpers
// only toggle the block(s) overlapping [code, code + size) so concurrent
// threads executing other JIT blocks never lose PROT_EXEC.
// On macOS arm64, the helpers toggle per-thread W^X mode and flush the i-cache.
// On platforms that do not enforce W^X (Windows, Linux, macOS x86-64), these
// are cheap no-ops (or i-cache flush on Linux ARM), so callers can use them
// unconditionally.
HL_API void hl_jit_write_begin( void );
HL_API void hl_jit_write_end( void *code, int size );
HL_API void hl_jit_write_begin_range( void *code, int size );
HL_API void hl_jit_write_end_range( void *code, int size );

// On macOS arm64 (hardened runtime + MAP_JIT), each thread that wants to
// execute JIT'd code must flip its per-thread W^X state to "executable"
// once. Threads spawned by hl_thread_start call this before invoking the
// user closure. Cheap no-op everywhere else.
HL_API void hl_jit_thread_init( void );

// ----------------------- BUFFER --------------------------------------------------

typedef struct hl_buffer hl_buffer;

HL_API hl_buffer *hl_alloc_buffer( void );
HL_API void hl_buffer_val( hl_buffer *b, vdynamic *v );
HL_API void hl_buffer_char( hl_buffer *b, uchar c );
HL_API void hl_buffer_str( hl_buffer *b, const uchar *str );
HL_API void hl_buffer_cstr( hl_buffer *b, const char *str );
HL_API void hl_buffer_str_sub( hl_buffer *b, const uchar *str, int len );
HL_API int hl_buffer_length( hl_buffer *b );
HL_API uchar *hl_buffer_content( hl_buffer *b, int *len );
HL_API uchar *hl_to_string( vdynamic *v );
HL_API const uchar *hl_type_str( hl_type *t );
HL_API void hl_throw_buffer( hl_buffer *b );

// ----------------------- FFI ------------------------------------------------------

#ifndef HL_DISABLE_LEGACY_FFI

#if defined(HLFFI_H)
#	if defined(_MSC_VER)
#		pragma message("Warning: Please define HL_DISABLE_LEGACY_FFI if using hl.h with hl_ffi.h")
#	else
#		warning	Please define HL_DISABLE_LEGACY_FFI if using hl.h with hl_ffi.h
#	endif
#endif

// match GNU C++ mangling
#define TYPE_STR	"vcsilfdbBDPOATR??X?N?S?gi"

#undef  _VOID
#define _NO_ARG
#define _VOID						"v"
#define	_I8							"c"
#define _I16						"s"
#define _I32						"i"
#define _I64						"l"
#define _F32						"f"
#define _F64						"d"
#define _BOOL						"b"
#define _BYTES						"B"
#define _DYN						"D"
#define _FUN(t, args)				"P" args "_" t
#define _OBJ(fields)				"O" fields "_"
#define _ARR						"A"
#define _TYPE						"T"
#define _REF(t)						"R" t
#define _ABSTRACT(name)				"X" #name "_"
#undef _NULL
#define _NULL(t)					"N" t
#define _STRUCT						"S"
#define _GUID						"g"

#undef _STRING
#define _STRING						_OBJ(_BYTES _I32)

#define HL_CALLB					"C"

#if defined(LIBHL_EXPORTS)
#	define DEFINE_PRIM(t,name,args)						DEFINE_PRIM_WITH_NAME(t,hl_##name,args,name)
#else
#	define DEFINE_PRIM(t,name,args)						DEFINE_PRIM_WITH_NAME(t,name,args,name)
#endif

#if (defined(HL_NAME) && !defined(LIBHL_STATIC)) || defined(LIBHL_EXPORTS)
#	ifndef HL_PRIM
#		define	HL_PRIM				HL_EXTERN_C HL_EXPORT
#	endif
#   define DEFINE_PRIM_WITH_NAME(t,name,args,realName)	HL_EXTERN_C HL_EXPORT void *hlp_##realName( const char **sign ) { *sign = _FUN(t,args); return (void*)(&HL_NAME(name)); }
/* A callee declaration, also exported by external HDLLs. Absence means an ordinary call. */
#   define DEFINE_PRIM_NORETURN(t,name,args) DEFINE_PRIM(t,name,args) HL_EXTERN_C HL_EXPORT const unsigned char hlnr_##name = 1
#else
#	ifndef HL_PRIM
#		define	HL_PRIM				HL_EXTERN_C
#	endif
#	define DEFINE_PRIM_WITH_NAME(t,name,args,realName)
#   define DEFINE_PRIM_NORETURN(t,name,args) DEFINE_PRIM(t,name,args)
#endif

#ifndef HL_NAME
#   define HL_NAME(p) p
#endif

#define EXPORT HL_EXPORT
#define IMPORT HL_IMPORT

#endif // HL_DISABLE_LEGACY_FFI

typedef struct {
	hl_type *t;
	uchar *bytes;
	// Bytes of UTF-8 in `bytes`.
	int length;
	// The hash string maps use, 0 until one computes it.
	int hash;
} vstring;

/* The first loaded module's `String` object type; strings from any module share its layout. */
HL_API hl_type *hl_string_type;
HL_API bool hl_is_string_type( hl_type *t );
HL_API void hl_register_string_type( hl_type *t );
/* Wraps UTF-8 data (not copied) in a String object; NULL when no String type is registered. */
HL_API vstring *hl_alloc_string_utf8( vbyte *bytes, int byte_length );

#if defined(HL_GCC) && !defined(HL_CONSOLE)
#	ifdef HL_CLANG
#		define HL_NO_OPT	__attribute__ ((optnone))
#	else
#		define HL_NO_OPT	__attribute__((optimize("-O0")))
#	endif
#else
#	define HL_NO_OPT
#endif

// -------------- EXTRA ------------------------------------

#define hl_fatal(msg)			hl_fatal_error(msg,__FILE__,__LINE__)
#define hl_fatal1(msg,p0)		hl_fatal_fmt(__FILE__,__LINE__,msg,p0)
#define hl_fatal2(msg,p0,p1)	hl_fatal_fmt(__FILE__,__LINE__,msg,p0,p1)
#define hl_fatal3(msg,p0,p1,p2)	hl_fatal_fmt(__FILE__,__LINE__,msg,p0,p1,p2)
#define hl_fatal4(msg,p0,p1,p2,p3)	hl_fatal_fmt(__FILE__,__LINE__,msg,p0,p1,p2,p3)
HL_API void *hl_fatal_error( const char *msg, const char *file, int line );
HL_API void hl_fatal_fmt( const char *file, int line, const char *fmt, ...);

#define HL_EXC_MAX_STACK 0x100

typedef struct _hl_trap_ctx hl_trap_ctx;
struct _hl_trap_ctx {
	jmp_buf buf;
	hl_trap_ctx *prev;
	vdynamic *tcheck;
	int prof_depth;
};
/* A cleanup guard is allocated in the JIT frame only while preserving an in-flight exception. */
typedef struct _hl_cleanup_trap_ctx {
	hl_trap_ctx trap;
	struct _hl_cleanup_trap_ctx *previous;
	int stack_count;
	void *stack_trace[HL_EXC_MAX_STACK];
} hl_cleanup_trap_ctx;
HL_API void hl_cleanup_trap_enter( hl_cleanup_trap_ctx *guard );
HL_API void hl_cleanup_trap_leave( hl_cleanup_trap_ctx *guard );
/* A catch in C closes the profiler slices of the instrumented calls the throw skipped, as Haxe catches do. */
HL_API int hl_prof_depth( void );
HL_API void hl_prof_unwind( int depth );
#define hl_trap(ctx,r,label) { hl_thread_info *__tinf = hl_get_thread(); ctx.tcheck = NULL; ctx.prof_depth = hl_prof_depth(); ctx.prev = __tinf->trap_current; __tinf->trap_current = &ctx; if( setjmp(ctx.buf) ) { hl_prof_unwind(ctx.prof_depth); r = __tinf->exc_value; __tinf->exc_value = NULL; goto label; } }
#define hl_endtrap(ctx)	hl_get_thread()->trap_current = ctx.prev

#define HL_EXC_RETHROW		1
#define HL_EXC_CATCH_ALL	2
#define HL_EXC_IS_THROW		4
#define HL_THREAD_INVISIBLE	16
#define HL_THREAD_PROFILER_PAUSED 32
#define HL_EXC_KILL			64
#define HL_TREAD_TRACK_SHIFT 16

#define HL_TRACK_ALLOC		1
#define HL_TRACK_CAST		2
#define HL_TRACK_DYNFIELD	4
#define HL_TRACK_DYNCALL	8
#define HL_TRACK_MASK		(HL_TRACK_ALLOC | HL_TRACK_CAST | HL_TRACK_DYNFIELD | HL_TRACK_DYNCALL)

#define HL_MAX_EXTRA_STACK 64
#define HL_BREAK_REGS 32

#ifdef HL_MAC
#include <mach/mach.h>
#include <signal.h>
#endif
#if defined(HL_THREADS) && !defined(HL_WIN)
#include <pthread.h>
#endif

typedef struct {
	int thread_id;
	// gc vars
	volatile int gc_blocking;
	void *stack_top;
	void *stack_cur;
	// exception handling
	hl_trap_ctx *trap_current;
	hl_trap_ctx *trap_uncaught;
	vclosure *exc_handler;
	vdynamic *exc_value;
	int flags;
	int exc_stack_count;
	// extra
	char thread_name[128];
	jmp_buf gc_regs;
	void *exc_stack_trace[HL_EXC_MAX_STACK];
	void *break_rip;
	void *break_regs[HL_BREAK_REGS];
	void *extra_stack_data[HL_MAX_EXTRA_STACK];
	int extra_stack_size;
	// allocation buffers of the collector (gc.c): small blocks reserved for this thread
	void *gc_tlab;
	#ifdef HL_MAC
	thread_t mach_thread_id;
	#endif
	#if defined(HL_THREADS) && !defined(HL_WIN)
	// the thread as hl_thread_current() gives it: Linux gives no kernel id of another thread to find it by
	pthread_t pthread_id;
	#endif
	hl_cleanup_trap_ctx *cleanup_trap;
} hl_thread_info;

typedef struct {
	int count;
	volatile bool stopping_world;
	hl_thread_info **threads;
	hl_mutex *global_lock;
	hl_mutex *exclusive_lock;
	void *guid_map;
} hl_threads_info;

HL_API hl_thread_info *hl_get_thread();
HL_API hl_threads_info *hl_gc_threads_info();
/* Holds the thread list still, for a registered thread to read it: threads register and unregister under this lock. */
HL_API void hl_gc_threads_lock( bool lock );
/* hl_gc_threads_lock(true) unless another thread holds the lock; release it with hl_gc_threads_lock(false). */
HL_API bool hl_gc_threads_try_lock( void );

#ifdef HL_TRACK_ENABLE

typedef struct {
	int flags;
	void (*on_alloc)(hl_type *,int,int,void*);
	void (*on_cast)(hl_type *, hl_type*);
	void (*on_dynfield)( vdynamic *, int );
	void (*on_dyncall)( vdynamic *, int );
} hl_track_info;

#define hl_is_tracking(flag) ((hl_track.flags&(flag)) && (hl_get_thread()->flags & (flag<<HL_TREAD_TRACK_SHIFT)))
#define hl_track_call(flag,call) if( hl_is_tracking(flag) ) hl_track.call

HL_API hl_track_info hl_track;

#else

#define hl_is_tracking(_) false
#define hl_track_call(a,b)

#endif

#include "gc_write.h"

C_FUNCTION_END

#ifndef HL_DISABLE_LEGACY_FFI
#	undef C_FUNCTION_BEGIN
#	undef C_FUNCTION_END
#endif

#endif
