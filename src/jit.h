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
#ifndef JIT_H
#define JIT_H

#include <hlmodule.h>
#include <math.h>

#ifdef HL_MINGW
#	define SETJMP_FUN	_setjmp
#else
#	define SETJMP_FUN	setjmp
#endif

// A unary double operation the JIT emits itself (x86-64 only), numbered above every hl_op.
#define OJitArrayGet 0x7E10
// A span element: OJitArrayGet's check and scaled load, at vspan's offsets.
#define OJitSpanGet 0x7E11
#define OJitSpanGetU8 0x7E12
#define OJitSpanGetI8 0x7E13
#define OJitSpanGetU16 0x7E14
#define OJitSpanGetI16 0x7E15
#define OJitArrayCheck 0x7E16
#define OJitArrayGetUnchecked 0x7E17
#define OJitSelect 0x7E18
#define OJitBitCast 0x7E19
#define OJitTrunc 0x7E1A
#define OJitNearest 0x7E1B
#define OJitSqrt	0x7E00
#define OJitAbs	0x7E01
#define OJitFloor	0x7E02
#define OJitCeil	0x7E03

typedef enum {
	LOAD_ADDR,
	LOAD_CONST,
	ALLOC_OBJECT, // Inline allocation. size_offs is a mask of words initialized by following stores.
	ALLOC_BOXED, // Same expansion for a fixed primitive box.
	LOAD_ARG,
	LOAD_FUN,
	STORE,
	LEA,
	TEST,
	CMP,
	JCOND,
	JUMP,
	JUMP_TABLE,
	BINOP,
	UNOP,
	CONV,
	CONV_UNSIGNED,
	RET,
	CALL_PTR,
	CALL_REG,
	CALL_FUN,
	MOV,
	CMOV,
	XCHG,
	CXCHG,
	PUSH_CONST,
	PUSH_ADDR,
	PUSH,
	POP,
	ALLOC_STACK,
	PREFETCH,
	DEBUG_BREAK,
	BLOCK,
	ENTER,
	STACK_OFFS,
	CATCH,
	ADDRESS,
	NOP,
} emit_op;

typedef enum {
	M_NONE,
	M_UI8,
	M_UI16,
	M_I32,
	M_PTR,
	M_F64,
	M_F32,
	M_VOID,
	M_NORET,
} emit_mode;

typedef int ereg;

typedef struct {
	union {
		struct {
			unsigned char op;
			unsigned char mode;
			unsigned short nargs;
		};
		int header;
	};
	int size_offs;
	union {
		struct {
			ereg a;
			ereg b;
		};
		uint64 value;
	};
} einstr;

// A LOAD_ADDR reads memory of the mode in the low byte of `nargs`; a narrow read flagged signed sign-extends to the
// result's mode (a field of a signed byte or short type), any other narrow read zero-extends.
#define LOAD_SIGNED 0x100
#define LOAD_MEM_MODE(e) ((emit_mode)((e)->nargs & 0xFF))
#define LOAD_MEM_SIGNED(e) (((e)->nargs & LOAD_SIGNED) != 0)

typedef enum {
	R_VALUE			= 0,
	R_REG			= 0x40000000,
	R_REG_PTR		= 0x50000000,
	R_CONST			= 0x60000000,
	R_PHI			= 0x70000000,
} rkind;

// reg representation is :
// higher bits
// 0000 = positive value (for IR only VXXX)
// X100 = native register, lower 7 bits is the register, bits 8-28 are the offset (21 bits)
// X101 = same as above, but indirect address
// X110 = small constant value stored in offset
// 1111 = negative value (for IR phi  PXXX)
// 10XX = unused

#define STACK_REG	5

#define UNUSED						((ereg)0)
#define MK_REG(v,kind)				(((v)&0x7F) | (kind))
#define MK_REG_VAL(v,kind,val)		(MK_REG(v,kind) | (((val) << 7)&0x8FFFFF80))

#define REG_KIND(r)		((r)&0x70000000)
#define REG_REG(r)		((r)&0x7F)
#define REG_VALUE(r)	(((int)(((r) & 0x8000000) ? ((r) | 0xF0000000) : ((r)&0x0FFFFFFF)))>>7)
#define REG_PTR(r)		_reg_chk(r,R_REG,(r)|R_REG_PTR)
#define REG_ADD_OFFSET(r,offs) _reg_chk(r,R_REG_PTR,MK_REG_VAL(r,REG_KIND(r),REG_VALUE(r)+(offs)))
#define REG_IS_VAL(r)		(REG_KIND(r) == R_VALUE || REG_KIND(r) == R_PHI)

#define IS_NULL(r)			((r) == 0)
#define IS_REG(r)			(REG_KIND(r) == R_REG)
#define MK_STACK_REG(v)		MK_REG_VAL(STACK_REG,R_REG_PTR,v)
#define MK_STACK_OFFS(v)	MK_REG_VAL(STACK_REG,R_REG,v)
#define MK_CONST(v)			MK_REG_VAL(0,R_CONST,v)
#define MK_ADDR(reg,offs)	MK_REG_VAL(reg,R_REG_PTR,offs)

#define IS_CALL(op)	((op) == CALL_PTR || (op) == CALL_REG || (op) == CALL_FUN)
#define IS_FLOAT(mode)	((mode) == M_F64 || (mode) == M_F32)

#define MAX_ARGS	16

#if defined(HL_WIN_CALL) && defined(HL_64)
#	define IS_WINCALL64 1
#else
#	define IS_WINCALL64 0
#endif

typedef struct {
	int *data;
	int max;
	int cur;
} int_alloc;

typedef struct _ephi ephi;

struct _ephi {
	ereg value;
	int nvalues;
	emit_mode mode;
	ereg *values;
	int *blocks;
};

typedef struct _eblock eblock;

struct _eblock {
	int start_pos;
	int end_pos;
	int next_count;
	int pred_count;
	int phi_count;
	int loop_end;
	int *nexts;
	int *preds;
	ephi *phis;
	eblock *loop_parent;
};

typedef struct _emit_ctx emit_ctx;
typedef struct _regs_ctx regs_ctx;
typedef struct _code_ctx code_ctx;
typedef struct _jit_ctx jit_ctx;

typedef struct {
	int nscratchs;
	int npersists;
	int nargs;
	ereg ret;
	ereg *scratch;
	ereg *persist;
	ereg *arg;
} reg_config;

// HL-to-native stack argument layouts. HL-to-HL calls use the internal HL
// convention; CALL_PTR can request the platform C ABI when it differs.
typedef enum {
	NATIVE_STACK_LAYOUT_HL = 0,
	NATIVE_STACK_LAYOUT_AAPCS64,
	NATIVE_STACK_LAYOUT_APPLE_ARM64,
} native_stack_layout_kind;

#define JIT_REGOPT_CALL_SAVE 1
#define JIT_REGOPT_LOOP_PHI 4
#define JIT_REGOPT_NORET 16
#define JIT_REGOPT_LOOP_CONST 32
#define JIT_REGOPT_XMM_COPY 64

typedef struct {
	reg_config regs;
	reg_config floats;
	ereg stack_reg;
	ereg stack_pos;
	int stack_align;
	// Minimum bytes consumed by one stack-passed HL argument. AArch64 uses
	// 8-byte value slots and rounds the aggregate call area to stack_align.
	int stack_arg_size;
	// Bytes consumed by one callee-saved register in the machine prologue.
	// This can differ from HL_WSIZE when the backend uses aligned save slots.
	int persist_reg_size;
	// Layout for CALL_PTR stack arguments. The default is the HL convention.
	int native_stack_layout;
	// Conservative GC targets dead JIT stack slots. Targets may request that
	// their local frame is scrubbed before the epilogue restores the caller.
	int clear_stack_on_return;
	// The target saves registers and passes HL stack arguments with stores into an area reserved by one SP adjustment,
	// never moving SP one word at a time: AArch64 faults on a load or store through an SP that is not 16-byte aligned.
	bool stack_stores;
	int debug_prefix_size;
	bool alloc_inline; // Inline small-object allocation: on for Linux x86-64 and AArch64; false on all other targets.
	bool alloc_box; // Independent opt-in integer boxing expansion.
	bool inline_arrays; // Backend handles OJitArrayGet / OJitArrayCheck / OJitArrayGetUnchecked.
	bool fp_intrinsics; // Backend handles OJitSqrt / OJitAbs / OJitFloor / OJitCeil / OJitTrunc / OJitNearest / OJitSpanGet*.
	bool fp_select; // Backend handles OJitSelect for M_F32 / M_F64 (e.g. AArch64 FCSEL).
	bool imm_folding; // Backend handles folded non-negative integer BINOP and CMP immediates.
	bool phi_loop_pressure; // Judge a register phi by its own loop's pressure (regs_relax_loop_phis).
	int regopt; // Backend-supported HL_JIT_REGOPT bits; zero retains baseline.
	ereg req_bit_shifts;
	ereg req_div_a;
	ereg req_div_b;
} regs_config;

typedef struct {
	int c2hl;
	int hl2c;
	int trampoline;
#ifdef JIT_CUSTOM_LONGJUMP
	int longjump;
#endif
} jit_special_funs;

// What compiling a module's functions would otherwise create on the way, made before the first one is compiled
// (hl_emit_prepare): the functions then only read the module, so several threads can compile them, and what the code refers
// to has the same address whichever thread compiles it.
typedef struct {
	vclosure *closures; // one for each OStaticClosure of the module, in order
	int *first_closure; // by function, the index of its first one
	int *name_hashes; // by function, the hash of its name where a null check names it, else 0
	int length_hash;
} jit_shared;

struct _jit_ctx {
	hl_module *mod;
	hl_function *fun;
	hl_alloc falloc;
	hl_alloc galloc;
	emit_ctx *emit;
	regs_ctx *regs;
	code_ctx *code;
	regs_config cfg;
	jit_shared *shared; // NULL when functions are compiled one by one into a patch
	bool relocatable; // the output will move: positions relative to the code of hl_codegen_init are listed
	hl_mutex *error_lock; // of the threads compiling the module, NULL when there is one
	// emit output
	int instr_count;
	int block_count;
	int value_count;
	int phi_count;
	int track_count;
	einstr *instrs;
	eblock *blocks;
	int *values_writes;
	int *values_track;
	int live_ends_count;
	int *live_ends;
	int *emit_pos_map;
	// regs output
	int reg_instr_count;
	int regs_track_count;
	bool regstats_enabled;
	int regstats_stack_values;
	int regstats_loop_stack_phis;
	int regstats_phi_moves;
	einstr *reg_instrs;
	ereg *reg_writes;
	int *reg_pos_map;
	int *regs_track;
	// codegen output
	int code_size;
	unsigned char *code_instrs;
	int *code_pos_map;
	jit_special_funs code_funs;
	int special_code_size;
	// accum output
	int fdef_index;
	int out_pos;
	int out_max;
	unsigned char *output;
	unsigned char *final_code;
};

jit_ctx *hl_jit_alloc();
void hl_jit_free( jit_ctx *ctx, h_bool can_reset );
void hl_jit_reset( jit_ctx *ctx, hl_module *m );
void hl_jit_init( jit_ctx *ctx, hl_module *m );
int hl_jit_function( jit_ctx *ctx, hl_module *m, hl_function *f );
/* Compiles every function of the module, on several threads when there are enough of them, and leaves each one's offset in
   functions_ptrs. The code is the same whatever the number of threads. */
bool hl_jit_functions( jit_ctx *ctx, hl_module *m, bool dump );
void hl_jit_define_function( jit_ctx *ctx, int start, int size );

bool hl_jit_is_callback( void *native );
void hl_jit_null_field_access( int fhash );
void hl_jit_assert();
void *hl_jit_wrapper_ptr( vclosure_wrapper *c, char *stack_args, void **regs );
double hl_jit_wrapper_d( vclosure_wrapper *c, char *stack_args, void **regs );

// emit & dump
void hl_emit_dump( jit_ctx *ctx );
const char *hl_emit_regstr( ereg v, emit_mode m );
void hl_emit_store_args( emit_ctx *ctx, einstr *e, ereg *args, int count );
void hl_emit_store_table( emit_ctx *ctx, einstr *e, ereg *targets, int count );
void hl_emit_remap_jumps( emit_ctx *ctx, void *jumps, einstr *instrs, int *pos_map );
ereg *hl_emit_get_args( emit_ctx *ctx, einstr *e );
int hl_emit_get_regs( einstr *e, ereg *regs[2] );
void hl_emit_reg_iter( jit_ctx *jit, einstr *e, void *ctx, void (*iter_reg)( void *, ereg * ) );
extern int hl_emit_mode_sizes[];
extern vdynamic * const hl_emit_dyn_bools[2];
#define val_str(v,m) hl_emit_regstr(v,m)

#ifdef HL_DEBUG
#	define JIT_DEBUG
#endif

#define jit_error(msg)	{ hl_jit_error(msg,__func__,__LINE__); hl_debug_break(); exit(-1); }
#define jit_assert()	jit_error("")

#if defined(JIT_DEBUG)
#	define jit_debug(...)	printf(__VA_ARGS__)
#else
#	define jit_debug(...)
#endif

#define DEF_ALLOC &ctx->jit->falloc

#define jit_pad_size(size,k)	((k == 0) ? 0 : ((-(size)) & (k - 1)))

static void __ignore( void *value ) {}

void hl_jit_error( const char *msg, const char *func, int line );

void *hl_jit_code( jit_ctx *ctx, hl_module *m, int *codesize, hl_debug_infos **debug, hl_module *previous );
void *hl_jit_patch_code( jit_ctx *ctx, hl_module *m, int *codesize, hl_debug_infos **debug );
void hl_jit_patch_method( void *old_fun, void **new_fun_table );
/* Turns the patchable nop at a function entry into a jmp rel32 to stub with one aligned store. False when the entry has no
   nop (or is already redirected another way) or stub is out of rel32 reach: use hl_jit_patch_method then. */
bool hl_jit_patch_entry_jump( void *entry, void *stub );
/* Bytes of patchable nop that start every function of the module being compiled (0 when calls go through the table). */
int hl_jit_entry_pad( hl_module *m );
/** Where a jump table entry to register-pass instruction `target` lands: past the edge blocks that hold only a jump. */
int hl_jit_jump_destination( jit_ctx *jit, int target );

// The multiplier and shift that divide an int32 n by a constant d without a divide instruction. With L = ceil(log2 d),
// k = 31 + L and M = floor(2^k / d) + 1, trunc(n / d) is ((int64)n * M >> k) - (n >> 31) for every int32 n: M overshoots
// 2^k / d by a little (never zero, never more than 1), which keeps floor(n * M / 2^k) within 1 / d of n / d for
// |n| <= 2^31 without crossing an integer; the subtraction then turns the floor for a negative n into the truncation.
// M < 2^32 + 1, so the product fits in 64 bits. Checked against hardware division for every n at several divisors,
// including 139968, and for edge and random n at every divisor below 70000 and around every power of two.
// Precondition: d >= 2 (the formula does not hold for d = 1, and d <= 0 has no magic number here). Powers of two are
// valid, though shifts do better: x86-64 passes them, AArch64 only d >= 3 that are not one.
static inline void jit_div_const_magic( int d, int *shift, uint64 *magic ) {
	int L = 0;
	while( ((int64)1 << L) < d ) L++;
	*shift = 31 + L;
	*magic = (((uint64)1 << *shift) / (uint64)d) + 1;
}

// Granlund-Montgomery / Warren (Hacker's Delight ch. 10, magicu) parameters for unsigned 32-bit division by a constant
// d >= 3 that is not a power of two. For every uint32 a:
//   add == 0: floor(a / d) = ((uint64)a * m) >> (32 + shift)               (shift in [0, 31])
//   add == 1: t = ((uint64)a * m) >> 32; floor(a / d) = ((uint64)a + t) >> shift  (shift in [1, 32])
typedef struct {
	unsigned int m;
	int add;
	int shift;
} jit_udiv_magic;

static inline jit_udiv_magic jit_udiv_const_magic( unsigned int d ) {
	jit_udiv_magic mag;
	unsigned int p = 31;
	unsigned int nc = 0xFFFFFFFFu - (unsigned int)(-d) % d;
	unsigned int q1 = 0x80000000u / nc;
	unsigned int r1 = 0x80000000u - q1 * nc;
	unsigned int q2 = 0x7FFFFFFFu / d;
	unsigned int r2 = 0x7FFFFFFFu - q2 * d;
	unsigned int delta;
	mag.add = 0;
	do {
		p++;
		if( r1 >= nc - r1 ) {
			q1 = 2 * q1 + 1;
			r1 = 2 * r1 - nc;
		} else {
			q1 = 2 * q1;
			r1 = 2 * r1;
		}
		if( r2 + 1 >= d - r2 ) {
			if( q2 >= 0x7FFFFFFFu ) mag.add = 1;
			q2 = 2 * q2 + 1;
			r2 = 2 * r2 + 1 - d;
		} else {
			if( q2 >= 0x80000000u ) mag.add = 1;
			q2 = 2 * q2;
			r2 = 2 * r2 + 1;
		}
		delta = d - 1 - r2;
	} while( p < 64 && (q1 < delta || (q1 == delta && r1 == 0)) );
	mag.m = q2 + 1;
	mag.shift = (int)(p - 32);
	return mag;
}

// The constant divisor of the 32-bit div/mod BINOP being emitted at `cur_op`, when held in a register because it did
// not fit in a small non-negative R_CONST immediate. A value whose address is taken lives in memory and is skipped.
static inline bool jit_binop_const_divisor( jit_ctx *jit, int cur_op, hl_op op, int *d ) {
	if( !jit->reg_pos_map ) return false;
	int lo = 0, hi = jit->instr_count - 1; // the instruction whose expansion holds cur_op
	while( lo < hi ) {
		int mid = (lo + hi + 1) >> 1;
		if( jit->reg_pos_map[mid] <= cur_op ) lo = mid; else hi = mid - 1;
	}
	einstr *e = jit->instrs + lo;
	if( e->op != BINOP || e->size_offs != op || e->mode != M_I32 || e->b <= 0 || REG_KIND(e->b) != R_VALUE )
		return false;
	einstr *c = jit->instrs + jit->values_writes[e->b];
	if( c->op != LOAD_CONST )
		return false;
	for(int i=0;i<jit->instr_count;i++) {
		einstr *a = jit->instrs + i;
		if( a->op == ADDRESS && a->a == e->b ) return false;
	}
	*d = (int)c->value;
	return true;
}

static inline bool jit_mod_const_divisor( jit_ctx *jit, int cur_op, int *d ) {
	return jit_binop_const_divisor(jit, cur_op, OSMod, d);
}

static ereg _reg_chk( ereg r, rkind k, ereg ret ) {
	if( REG_KIND(r) != k ) jit_assert();
	return ret;
}


#endif
