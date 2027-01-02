/*
 * Copyright (C)2015-2026 Haxe Foundation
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

/*
 * AArch64 JIT backend for the HL2 IR JIT.
 *
 * The backend consumes only the HL2 IR emitted by jit_emit.c and lowered by
 * jit_regs.c. It includes the AAPCS64/Apple ABI paths, calls/trampolines,
 * relocations, constant pools, jump tables, and Haxeon's stable patch entries.
 */

#if !defined(__aarch64__) && !defined(_M_ARM64)
#  error "This file is for AArch64 architecture only."
#endif

#include <hlmodule.h>
#include <jit.h>
#include "jit_aarch64_emit.h"
#include "gc_platform.h"
#include <string.h>
#include <stdio.h>

#ifdef HL_DEBUG
#	define GEN_DEBUG
#endif

// IR ereg encoding 5 is reserved (`STACK_REG` in jit.h) — the regs phase uses
// it to label stack-bound vregs.  ARM hardware register X5 happens to use the
// same hardware encoding, which would create a fatal aliasing if we exposed
// X5 through the regs configuration as encoding 5.  Re-encode X5 as the
// otherwise-unused IR slot 32; gpr_id maps it back to hardware X5 at emit
// time.  (FP regs encode in the 64..127 range and have no such conflict.)
#define X5_LOGICAL	32

#define R(id)		MK_REG(id, R_REG)
#define V(id)		MK_REG((id) + 64, R_REG)

// ============================================================================
// Register class declaration (AAPCS64, Linux + Apple)
// ============================================================================

void hl_jit_init_regs( regs_config *cfg ) {
	cfg->inline_arrays = true;
	cfg->fp_intrinsics = true;
	cfg->fp_select = true;
	cfg->imm_folding = true;

	const char *option = getenv("HL_JIT_REGOPT");
	const int supported = JIT_REGOPT_CALL_SAVE | JIT_REGOPT_LOOP_PHI |
		JIT_REGOPT_NORET | JIT_REGOPT_LOOP_CONST;
	cfg->regopt = option ? (int)strtol(option,NULL,0) & supported : supported;

	// Integer registers.
	// X15/X16/X17 reserved as backend-private temporaries. X16/X17 are the
	// linker IP0/IP1 (the Apple dynamic linker may clobber them at indirect
	// branches). X15 (ARM_TMP3) is reserved as a third scratch for op
	// handlers that need three independent temps at once — notably emit_store
	// when both base and data are spilled (TMP1 holds base, TMP2 holds data,
	// and emit_ld_st still needs a temp for the offset-register encoding).
	// X18 reserved on Apple/Windows as platform register; conservatively skipped on Linux too.
	// X29 = FP, X30 = LR, X31 = SP/XZR — special-purpose.
	static int scratch_regs[] = {
		R(X0), R(X1), R(X2), R(X3), R(X4), R(X5_LOGICAL), R(X6), R(X7),
		R(X8), R(X9), R(X10), R(X11), R(X12), R(X13), R(X14)
	};
	static int persist_regs[] = {
		R(X19), R(X20), R(X21), R(X22), R(X23),
		R(X24), R(X25), R(X26), R(X27), R(X28)
	};
	static int arg_regs[] = {
		R(X0), R(X1), R(X2), R(X3), R(X4), R(X5_LOGICAL), R(X6), R(X7)
	};
	cfg->regs.ret = scratch_regs[0];
	cfg->regs.nscratchs = sizeof(scratch_regs) / sizeof(int);
	cfg->regs.npersists = sizeof(persist_regs) / sizeof(int);
	cfg->regs.nargs = sizeof(arg_regs) / sizeof(int);
	cfg->regs.scratch = (ereg*)scratch_regs;
	cfg->regs.persist = (ereg*)persist_regs;
	cfg->regs.arg = (ereg*)arg_regs;

	// Float registers (V0-V31; lower 64 bits of V8-V15 are callee-saved per AAPCS64).
	static int float_scratch[] = {
		V(0), V(1), V(2), V(3), V(4), V(5), V(6), V(7),
		V(16), V(17), V(18), V(19), V(20), V(21), V(22), V(23),
		V(24), V(25), V(26), V(27), V(28)
	};
	static int float_persist[] = {
		V(8), V(9), V(10), V(11), V(12), V(13), V(14), V(15)
	};
	static int float_args[] = {
		V(0), V(1), V(2), V(3), V(4), V(5), V(6), V(7)
	};
	cfg->floats.ret = float_scratch[0];
	cfg->floats.nscratchs = sizeof(float_scratch) / sizeof(int);
	cfg->floats.npersists = sizeof(float_persist) / sizeof(int);
	cfg->floats.nargs = sizeof(float_args) / sizeof(int);
	cfg->floats.scratch = (ereg*)float_scratch;
	cfg->floats.persist = (ereg*)float_persist;
	cfg->floats.arg = (ereg*)float_args;

	// ARM has no register pinning constraints for shifts (LSLV/LSRV/ASRV accept
	// any source) or division (SDIV/UDIV write any destination).
	cfg->req_bit_shifts = 0;
	cfg->req_div_a = 0;
	cfg->req_div_b = 0;

	cfg->stack_reg = R(SP_REG); // X31 (SP)
	cfg->stack_pos = R(FP);     // X29
	cfg->stack_align = 16;      // AAPCS64 mandates
	cfg->clear_stack_on_return = 1;
	cfg->stack_stores = true;
	// Small objects are allocated inline (ALLOC_OBJECT), with a cold call when the thread's run is exhausted.
	cfg->alloc_inline = true;
	const char *box = getenv("HL_JIT_ALLOC_BOX");
	cfg->alloc_box = box && strcmp(box,"1") == 0;
	// HL's internal calling convention uses one 8-byte slot per stack-passed
	// value, so the callee sees adjacent arguments at FP+16, FP+24, ...; the
	// caller reserves the whole area, rounded to 16 bytes, and stores into it
	// (stack_stores), as it does for saved registers.
	cfg->stack_arg_size = HL_WSIZE;
	cfg->persist_reg_size = HL_WSIZE;
	// HL→native calls follow the platform C ABI, which differs from the HL
	// internal convention. Linux/Windows AAPCS64 uses 8-byte slots; Apple
	// ARM64 packs args at their natural size with natural alignment. The
	// regs phase emits these via STACK_OFFS + STORE-to-[SP+offs] instead of
	// the PUSH-based path used for HL→HL.
#if defined(HL_MAC) || defined(HL_IOS) || defined(HL_TVOS)
	cfg->native_stack_layout = NATIVE_STACK_LAYOUT_APPLE_ARM64;
#else
	cfg->native_stack_layout = NATIVE_STACK_LAYOUT_AAPCS64;
#endif

#ifdef GEN_DEBUG
	cfg->debug_prefix_size = 4; // ARM instructions are fixed 4 bytes
#endif
}

// ============================================================================
// Disassembly helper
// ============================================================================

const char *hl_natreg_str( int reg, emit_mode m ) {
	static char out[16];
	int r = REG_REG(reg);
	// Reverse the remappings used in gpr_id so debug output reflects the
	// hardware register actually emitted.
	int hw = (r == X5_LOGICAL) ? 5 : (r == STACK_REG) ? 29 : r;
	switch( m ) {
	case M_I32:
	case M_UI16:
	case M_UI8:
		if( hw == 31 )
			sprintf(out, "WZR");
		else if( hw < 31 )
			sprintf(out, "W%d", hw);
		else
			sprintf(out, "W%d???", hw);
		break;
	case M_F32:
		hw = r - 64;
		sprintf(out, "S%d%s", hw, hw >= 0 && hw < 32 ? "" : "???");
		break;
	case M_F64:
		hw = r - 64;
		sprintf(out, "D%d%s", hw, hw >= 0 && hw < 32 ? "" : "???");
		break;
	default:
		if( hw == 31 )
			sprintf(out, "SP");
		else if( hw == 29 )
			sprintf(out, "FP");
		else if( hw == 30 )
			sprintf(out, "LR");
		else if( hw < 31 )
			sprintf(out, "X%d", hw);
		else
			sprintf(out, "X%d???", hw);
		break;
	}
	return out;
}

// ============================================================================
// Backend lifecycle
// ============================================================================

void hl_codegen_alloc( jit_ctx *jit ) {
	code_ctx *ctx = (code_ctx*)malloc(sizeof(code_ctx));
	memset(ctx, 0, sizeof(code_ctx));
	jit->code = ctx;
	ctx->jit = jit;
}

// ============================================================================
// Helpers
// ============================================================================

#define ARM_TMP1	X16    // backend-private scratch (IP0)
#define ARM_TMP2	X17    // backend-private scratch (IP1)
#define ARM_TMP3	X15    // backend-private scratch (excluded from regalloc)

// Map an IR ereg to a physical AArch64 GPR encoding (0..31).
//   IR encoding 5 (STACK_REG) → ARM FP (X29); the regs phase uses 5 as a
//     stack-bound-vreg marker, and after ENTER lowers `MOV stack_pos,
//     stack_reg` we keep that in X29.
//   IR encoding X5_LOGICAL (32) → ARM X5; the remap shifts X5 out of slot 5
//     so the IR's STACK_REG sentinel does not alias it.
static Arm64Reg gpr_id( ereg r ) {
	int v = REG_REG(r);
	if( v == STACK_REG ) return FP;
	if( v == X5_LOGICAL ) return X5;
	return (Arm64Reg)v;
}

static Arm64FpReg fpr_id( ereg r ) {
	return (Arm64FpReg)(REG_REG(r) - 64);
}

// LDR/STR `size` field: 0=8b, 1=16b, 2=32b, 3=64b.
static int ls_size_for( emit_mode m ) {
	switch( m ) {
	case M_UI8:  return 0;
	case M_UI16: return 1;
	case M_I32:
	case M_F32:  return 2;
	case M_PTR:
	case M_F64:  return 3;
	default:     return 3;
	}
}

static int sf_for( emit_mode m ) {
	// 1 = 64-bit, 0 = 32-bit (sub-word loads/stores still use 64-bit reg encoding).
	return (m == M_PTR || m == M_F64) ? 1 : 0;
}

static bool is_fp_mode( emit_mode m ) { return m == M_F32 || m == M_F64; }

// ----------------------------------------------------------------------------
// Stack pointer arithmetic with arbitrary signed delta.
// `delta > 0` => SP += delta, `delta < 0` => SP -= |delta|.
// Uses imm12 + optional LSL #12 when possible; falls back through ARM_TMP1.
// ----------------------------------------------------------------------------
static void emit_sp_offs( code_ctx *ctx, int delta ) {
	if( delta == 0 ) return;
	int op = (delta < 0) ? 1 : 0; // 0 = ADD, 1 = SUB
	uint32_t mag = (uint32_t)(delta < 0 ? -delta : delta);
	if( mag <= 0xFFF ) {
		encode_add_sub_imm(ctx, 1, op, 0, 0, (int)mag, SP_REG, SP_REG);
		return;
	}
	if( (mag & 0xFFF) == 0 && (mag >> 12) <= 0xFFF ) {
		encode_add_sub_imm(ctx, 1, op, 0, 1, (int)(mag >> 12), SP_REG, SP_REG);
		return;
	}
	// Try two-step imm: hi part (LSL #12) + lo part, both ≤ 0xFFF.
	uint32_t mag_lo = mag & 0xFFF;
	uint32_t mag_hi = mag >> 12;
	if( mag_hi <= 0xFFF ) {
		encode_add_sub_imm(ctx, 1, op, 0, 1, (int)mag_hi, SP_REG, SP_REG);
		if( mag_lo )
			encode_add_sub_imm(ctx, 1, op, 0, 0, (int)mag_lo, SP_REG, SP_REG);
		return;
	}
	// Fall back to register form.  Must use ADD/SUB (extended register) — the
	// shifted-register form interprets register 31 as XZR, not SP, so
	// `SUB SP, SP, X16` would silently become `SUB XZR, XZR, X16` (a NOP).
	// Extended-register form with option=UXTX(011), imm3=0 treats Rd/Rn=31
	// as SP, which is what we want.
	load_immediate(ctx, (int64_t)mag, ARM_TMP1, true);
	encode_add_sub_ext(ctx, 1, op, 0, ARM_TMP1, /*option=UXTX*/3, /*imm3=*/0, SP_REG, SP_REG);
}

// ----------------------------------------------------------------------------
// ADD/SUB-imm with optional 12-bit shift, returns true if `mag` fits.
// Emits `op (ADD/SUB) Rd, Rn, #mag` using up to two instructions.
// Caller picks 0=ADD or 1=SUB.
// ----------------------------------------------------------------------------
static bool emit_addsub_imm_2step( code_ctx *ctx, int op, Arm64Reg Rd, Arm64Reg Rn, uint32_t mag ) {
	if( mag <= 0xFFF ) {
		encode_add_sub_imm(ctx, 1, op, 0, 0, (int)mag, Rn, Rd);
		return true;
	}
	if( (mag >> 12) <= 0xFFF ) {
		uint32_t hi = mag >> 12, lo = mag & 0xFFF;
		encode_add_sub_imm(ctx, 1, op, 0, 1, (int)hi, Rn, Rd);
		if( lo )
			encode_add_sub_imm(ctx, 1, op, 0, 0, (int)lo, Rd, Rd);
		return true;
	}
	return false;
}

// ----------------------------------------------------------------------------
// Load/store with FP-relative or arbitrary base+offs.
// Picks LDR/STR(unsigned imm scaled) when offset fits, else LDUR/STUR (signed,
// unscaled, ±256), else falls back to a register-offset form.
//
// Register-form offset requires a scratch register that must NOT collide with
// reg_t (for STR Xt,[base,Xt] would store the offset value at the offset
// location). When base also lives in a backend temp (ARM_TMP1/TMP2), we may
// run out of disjoint temps. In that case, fold the offset into base in place
// using ADD/SUB-imm (preserving base across the load/store), which is valid
// for magnitudes up to 0xFFFFFF.
// ----------------------------------------------------------------------------
static void emit_ld_st_ex( code_ctx *ctx, bool is_load, emit_mode mode, int reg_t, Arm64Reg base, int offs, Arm64Reg avoid ) {
	int size = ls_size_for(mode);
	int V = is_fp_mode(mode) ? 1 : 0;
	int opc = is_load ? 1 : 0; // 0=STR, 1=LDR (for V=0 GPR; same for V=1 FP)
	int scale = 1 << size;
	if( offs >= 0 && (offs & (scale - 1)) == 0 && (offs / scale) < 0x1000 ) {
		encode_ldr_str_imm(ctx, size, V, opc, offs / scale, base, (Arm64Reg)reg_t);
		return;
	}
	if( offs >= -256 && offs < 256 ) {
		encode_ldur_stur(ctx, size, V, opc, offs, base, (Arm64Reg)reg_t);
		return;
	}
	// Pick an offset temp.  Constraints:
	//   - For stores, off_tmp must not equal reg_t (else STR Xt,[base,Xt]
	//     writes the offset value instead of the data).  Loads are immune
	//     since LDR reads the offset register before writing reg_t.
	//   - off_tmp must not equal base (the load/store needs base intact).
	//   - off_tmp must not equal `avoid` (a caller-supplied register the
	//     caller has parked a live value in — typically the OUTER base in
	//     emit_store/emit_load_addr while loading the data argument).
	// For FP loads/stores, reg_t is a V-register, so V-vs-X never collides.
	Arm64Reg off_tmp = ARM_TMP1;
	if( V == 0 ) {
		bool bad_t1 = (!is_load && reg_t == ARM_TMP1) || base == ARM_TMP1 || avoid == ARM_TMP1;
		if( bad_t1 ) off_tmp = ARM_TMP2;
		bool bad_t2 = (!is_load && reg_t == off_tmp) || base == off_tmp || avoid == off_tmp;
		if( bad_t2 ) off_tmp = ARM_TMP3;
		bool bad_t3 = (!is_load && reg_t == off_tmp) || base == off_tmp || avoid == off_tmp;
		if( bad_t3 ) jit_error("aarch64 emit_ld_st: no free offset temp");
	}
	load_immediate(ctx, offs, off_tmp, true);
	encode_ldr_str_reg(ctx, size, V, opc, off_tmp, /*option=*/3 /*LSL*/, /*S=*/0, base, (Arm64Reg)reg_t);
}

static void emit_ld_st( code_ctx *ctx, bool is_load, emit_mode mode, int reg_t, Arm64Reg base, int offs ) {
	emit_ld_st_ex(ctx, is_load, mode, reg_t, base, offs, (Arm64Reg)-1 /*no avoid*/);
}

// MOV between two GPRs. Handles SP as source/dest (ARM disallows ORR with SP).
static void emit_mov_gpr( code_ctx *ctx, Arm64Reg dst, Arm64Reg src, int sf ) {
	if( dst == src ) return;
	if( dst == SP_REG || src == SP_REG ) {
		// ADD <dst>, <src>, #0  (only form that accepts SP).
		encode_add_sub_imm(ctx, sf, 0, 0, 0, 0, src, dst);
	} else {
		// ORR <dst>, XZR, <src>
		encode_logical_reg(ctx, sf, 0x01, 0, 0, src, 0, XZR, dst);
	}
}

// MOV between two FP regs (preserves the lane size used by the mode).
// Uses ORR.16B (same encoding regardless of S/D since it's a bitwise move).
// FMOV is also an option; we use FMOV (scalar) for clarity.
static void emit_mov_fpr( code_ctx *ctx, Arm64FpReg dst, Arm64FpReg src, emit_mode mode ) {
	if( dst == src ) return;
	int type = (mode == M_F64) ? 1 : 0; // 1=double, 0=single
	// FMOV (register) opcode = 0
	encode_fp_1src(ctx, /*M=*/0, /*S=*/0, type, /*opcode=*/0, src, dst);
}

// Generic MOV that mirrors x86's emit_mov: handles reg/reg, reg/mem, mem/reg.
// imm-to-reg goes through emit_load_const.
static void emit_load_const( code_ctx *ctx, ereg out, uint64_t value, emit_mode mode );

// Phase 4 forward declarations (defined later in this file).
static int  reserve_const_segment( code_ctx *ctx, int size, int align );
static int  alloc_const( code_ctx *ctx, uint64_t value, int adrp_pos );
static void emit_const_load( code_ctx *ctx, Arm64Reg dst, uint64_t value );
static void emit_const_addr( code_ctx *ctx, Arm64Reg dst, uint64_t value );
static void emit_pool_offset_addr( code_ctx *ctx, Arm64Reg dst, int const_offset );
static Arm64FpReg materialize_fpr( code_ctx *ctx, ereg src, emit_mode mode, Arm64FpReg tmp );
static Arm64Reg   materialize_gpr( code_ctx *ctx, ereg src, emit_mode mode, Arm64Reg tmp );
static Arm64Reg   materialize_gpr_ex( code_ctx *ctx, ereg src, emit_mode mode, Arm64Reg tmp, Arm64Reg avoid );

// LEA-like: out = base + offs.  Used when an operand encodes an address as
// (R_REG, value=offs) — e.g. MK_STACK_OFFS, or the LEA-rewritten ADDRESS op.
static void emit_lea_imm( code_ctx *ctx, Arm64Reg out, Arm64Reg base, int offs ) {
	if( offs == 0 ) {
		emit_mov_gpr(ctx, out, base, 1);
	} else if( offs > 0 && offs <= 0xFFF ) {
		encode_add_sub_imm(ctx, 1, 0, 0, 0, offs, base, out);
	} else if( offs < 0 && -offs <= 0xFFF ) {
		encode_add_sub_imm(ctx, 1, 1, 0, 0, -offs, base, out);
	} else {
		load_immediate(ctx, offs, ARM_TMP1, true);
		encode_add_sub_reg(ctx, 1, 0, 0, 0, ARM_TMP1, 0, base, out);
	}
}

static void emit_mov( code_ctx *ctx, ereg dst, ereg src, emit_mode mode ) {
	int dst_kind = REG_KIND(dst);
	int src_kind = REG_KIND(src);

	if( dst_kind == R_REG && src_kind == R_REG ) {
		// MK_STACK_OFFS / LEA-rewritten ADDRESS: src encodes (reg, offs).
		// Treat as an address computation: dst = src_reg + offs.
		if( !is_fp_mode(mode) && REG_VALUE(src) != 0 ) {
			emit_lea_imm(ctx, gpr_id(dst), gpr_id(src), REG_VALUE(src));
			return;
		}
		if( is_fp_mode(mode) )
			emit_mov_fpr(ctx, fpr_id(dst), fpr_id(src), mode);
		else
			emit_mov_gpr(ctx, gpr_id(dst), gpr_id(src), sf_for(mode));
		return;
	}
	if( dst_kind == R_REG && src_kind == R_REG_PTR ) {
		// LOAD: dst <- [base + offs]
		Arm64Reg base = gpr_id(src);
		int offs = REG_VALUE(src);
		int reg_t = is_fp_mode(mode) ? fpr_id(dst) : gpr_id(dst);
		emit_ld_st(ctx, /*is_load=*/true, mode, reg_t, base, offs);
		return;
	}
	if( dst_kind == R_REG_PTR && src_kind == R_REG ) {
		// STORE: [base + offs] <- src
		Arm64Reg base = gpr_id(dst);
		int offs = REG_VALUE(dst);
		int reg_t = is_fp_mode(mode) ? fpr_id(src) : gpr_id(src);
		emit_ld_st(ctx, /*is_load=*/false, mode, reg_t, base, offs);
		return;
	}
	if( dst_kind == R_REG && src_kind == R_CONST ) {
		emit_load_const(ctx, dst, (uint64_t)REG_VALUE(src), mode);
		return;
	}
	if( dst_kind == R_REG_PTR && src_kind == R_REG_PTR ) {
		// memory-to-memory: load through a scratch register, then store.
		// Use V31 for FP modes and ARM_TMP1 for integer/pointer modes — both
		// are reserved as backend-private scratch.
		Arm64Reg sb = gpr_id(src);
		int so = REG_VALUE(src);
		Arm64Reg db = gpr_id(dst);
		int doff = REG_VALUE(dst);
		if( is_fp_mode(mode) ) {
			emit_ld_st(ctx, /*is_load=*/true,  mode, (Arm64FpReg)31, sb, so);
			emit_ld_st(ctx, /*is_load=*/false, mode, (Arm64FpReg)31, db, doff);
		} else {
			emit_ld_st(ctx, /*is_load=*/true,  mode, ARM_TMP1, sb, so);
			emit_ld_st(ctx, /*is_load=*/false, mode, ARM_TMP1, db, doff);
		}
		return;
	}
	jit_error("aarch64 emit_mov: unhandled operand kinds");
}

// ----------------------------------------------------------------------------
// LOAD_CONST: integer immediate or floating constant.
// Uses single-instruction FMOV Dd/Sd, XZR/WZR for exact +0.0 and FMOV #imm8
// for ARMv8-A 8-bit FP immediates before falling back to the literal pool.
// ----------------------------------------------------------------------------
static void emit_load_fp_const( code_ctx *ctx, Arm64FpReg fp_dst, uint64_t value, emit_mode mode ) {
	bool is_f32 = (mode == M_F32);
	uint64_t bits = is_f32 ? (uint64_t)(uint32_t)value : value;
	if( bits == 0 ) {
		// Exact +0.0 only (-0.0 has sign bit set and falls through to literal pool).
		// FMOV Sd, WZR (sf=0, type=0, rmode=0, opc=7) / FMOV Dd, XZR (sf=1, type=1, rmode=0, opc=7).
		encode_int_fcvt(ctx, is_f32 ? 0 : 1, 0, is_f32 ? 0 : 1, 0, 7, XZR, fp_dst);
		return;
	}
	int imm8;
	if( is_f32 ? encode_fp_imm8_f32((uint32_t)bits, &imm8) : encode_fp_imm8_f64(bits, &imm8) ) {
		encode_fp_mov_imm(ctx, is_f32 ? 0 : 1, imm8, fp_dst);
		return;
	}
	// Float constants not representable as FMOV immediates live in the literal pool:
	// ADRP+LDR into the FP reg. jit_emit.c packs F32 constants into the low 32 bits
	// of `value` with the upper 32 bits zeroed, so we use size=2 for F32 and size=3 for F64.
	int adrp_pos = byte_count(ctx->code);
	int size = is_f32 ? 2 : 3;
	encode_adrp(ctx, 0, 0, ARM_TMP1);                              // ADRP X16, page
	// LDR Sd|Dd, [X16, #lo12]   V=1, opc=01, imm12=placeholder
	encode_ldr_str_imm(ctx, size, 1, 1, 0, ARM_TMP1, (Arm64Reg)fp_dst);
	alloc_const(ctx, value, adrp_pos);
}

static void emit_load_const( code_ctx *ctx, ereg out, uint64_t value, emit_mode mode ) {
	if( REG_KIND(out) != R_REG ) {
		// emit-into-memory: store XZR/WZR directly for zero, else load the bit
		// pattern into ARM_TMP1 and store as the requested width.
		emit_mode store_mode = is_fp_mode(mode) ? (mode == M_F32 ? M_I32 : M_PTR) : mode;
		Arm64Reg base = gpr_id(out);
		int offs = REG_VALUE(out);
		uint64_t mask = sf_for(store_mode) ? value : (uint64_t)(uint32_t)value;
		if( mask == 0 ) {
			emit_ld_st(ctx, /*is_load=*/false, store_mode, XZR, base, offs);
			return;
		}
		load_immediate(ctx, (int64_t)value, ARM_TMP1, sf_for(store_mode) == 1);
		emit_ld_st(ctx, /*is_load=*/false, store_mode, ARM_TMP1, base, offs);
		return;
	}
	if( is_fp_mode(mode) ) {
		emit_load_fp_const(ctx, fpr_id(out), value, mode);
		return;
	}
	load_immediate(ctx, (int64_t)value, gpr_id(out), sf_for(mode) == 1);
}

// ----------------------------------------------------------------------------
// PUSH / POP. ARM has no explicit push/pop; we use STR/LDR with pre/post-index
// on SP. To match the x86 stack-offset accounting (which assumes 16 bytes are
// already consumed by RIP+RBP), PUSH X29 emits STP X29, X30, [SP, #-16]! so
// LR is implicitly saved as part of FP-save. POP X29 mirrors with LDP.
// All other PUSH/POPs use one 8-byte HL slot. The register allocator inserts
// aggregate alignment padding around call arguments and the frame allocator
// accounts for any odd number of saved registers.
// ----------------------------------------------------------------------------
// With stack_stores the shared allocator never pushes a single word: the only PUSH and POP are the frame record (FP and
// LR together), so SP stays 16-byte aligned, as AArch64 requires of every load and store through it.
static void emit_push( code_ctx *ctx, ereg r, emit_mode mode ) {
	if( !is_fp_mode(mode) && REG_KIND(r) == R_REG && REG_VALUE(r) == 0 && gpr_id(r) == FP ) {
		// STP x29, x30, [sp, #-16]!
		encode_ldp_stp(ctx, /*opc=*/2, /*V=*/0, /*mode=*/0x03, /*imm7=*/-2 & 0x7F, LR, SP_REG, FP);
		return;
	}
	jit_error("aarch64 PUSH of one word would misalign SP");
}

static void emit_pop( code_ctx *ctx, ereg r, emit_mode mode ) {
	if( !is_fp_mode(mode) && REG_KIND(r) == R_REG && gpr_id(r) == FP ) {
		// LDP x29, x30, [sp], #16
		encode_ldp_stp(ctx, /*opc=*/2, /*V=*/0, /*mode=*/0x01, /*imm7=*/2, LR, SP_REG, FP);
		return;
	}
	jit_error("aarch64 POP of one word would misalign SP");
}

// ----------------------------------------------------------------------------
// CMP / TEST.  e->mode tells us int width / float; e->size_offs holds the
// upstream OJxxx opcode (consumed later by the JCOND/CMOV that follows).
// ----------------------------------------------------------------------------
static void emit_cmp( code_ctx *ctx, einstr *e ) {
	if( is_fp_mode(e->mode) ) {
		// FCMP. NaN handling deferred; bare FCMP is correct for ordered compares
		// and gives QNaN-as-unordered which matches ARM defaults.
		Arm64FpReg ra = materialize_fpr(ctx, e->a, e->mode, (Arm64FpReg)29);
		Arm64FpReg rb = materialize_fpr(ctx, e->b, e->mode, (Arm64FpReg)30);
		int type = (e->mode == M_F64) ? 1 : 0;
		encode_fp_compare(ctx, /*M=*/0, /*S=*/0, type, rb, /*op=*/0, ra);
		return;
	}
	// Integer compare: SUBS XZR, Xa, Xb  (or imm form).
	// materialize_gpr handles R_REG (incl. MK_STACK_OFFS via emit_lea_imm),
	// R_CONST, and R_REG_PTR — picking gpr_id alone would drop the FP+N
	// offset for stack-allocated addresses.
	int sf = sf_for(e->mode);
	Arm64Reg a = materialize_gpr(ctx, e->a, e->mode, ARM_TMP1);
	if( REG_KIND(e->b) == R_CONST ) {
		int64_t val = (int64_t)REG_VALUE(e->b);
		if( val >= 0 && val <= 0xFFF ) {
			// CMP Xa, #imm  (SUBS XZR, Xa, #imm; sf, op=1, S=1)
			encode_add_sub_imm(ctx, sf, 1, 1, 0, (int)val, a, XZR);
			return;
		}
		if( val < 0 && -val <= 0xFFF ) {
			// CMN Xa, #imm  (ADDS XZR, Xa, #imm)
			encode_add_sub_imm(ctx, sf, 0, 1, 0, (int)-val, a, XZR);
			return;
		}
		load_immediate(ctx, val, ARM_TMP2, sf == 1);
		encode_add_sub_reg(ctx, sf, 1, 1, 0, ARM_TMP2, 0, a, XZR);
		return;
	}
	Arm64Reg b = materialize_gpr_ex(ctx, e->b, e->mode, ARM_TMP2, a);
	encode_add_sub_reg(ctx, sf, 1, 1, 0, b, 0, a, XZR);
}

static void emit_test( code_ctx *ctx, einstr *e ) {
	if( is_fp_mode(e->mode) ) jit_error("aarch64 TEST float not supported");
	int sf = sf_for(e->mode);
	// materialize_gpr folds MK_STACK_OFFS (R_REG kind + non-zero REG_VALUE)
	// into FP+N so we never TST raw FP for stack-allocated address operands.
	Arm64Reg a = materialize_gpr(ctx, e->a, e->mode, ARM_TMP1);
	// TST Xa, Xa  (ANDS XZR, Xa, Xa); opc=11 (ANDS), shift=0, N=0
	encode_logical_reg(ctx, sf, 0x03, 0, 0, a, 0, a, XZR);
}

// ----------------------------------------------------------------------------
// JCOND / JUMP — branch fixups patched after function emit.
// ----------------------------------------------------------------------------
static void add_branch_fixup( code_ctx *ctx, int code_pos, int target_op, int is_cond ) {
	int_arr_add_impl(&ctx->jit->galloc, &ctx->branch_fixups, code_pos);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->branch_fixups, target_op);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->branch_fixups, is_cond);
}

static void emit_jump( code_ctx *ctx, int target_op_offset ) {
	// target_op_offset is the IR-relative displacement, target = cur_op + 1 + offset
	int target = ctx->cur_op + 1 + target_op_offset;
	int pos = byte_count(ctx->code);
	encode_branch_uncond(ctx, 0); // placeholder
	add_branch_fixup(ctx, pos, target, 0);
}

static void emit_jump_cond( code_ctx *ctx, ArmCondition cond, int target_op_offset ) {
	int target = ctx->cur_op + 1 + target_op_offset;
	if( ctx->far_branches ) {
		// Skip the unconditional branch when the condition does not hold.
		encode_branch_cond(ctx, 2, (ArmCondition)(cond ^ 1));
		int pos = byte_count(ctx->code);
		encode_branch_uncond(ctx, 0);
		add_branch_fixup(ctx, pos, target, 0);
		return;
	}
	int pos = byte_count(ctx->code);
	encode_branch_cond(ctx, 0, cond);
	add_branch_fixup(ctx, pos, target, 1);
}

// Mirror x86 get_cond_jump: walk back through MOV/JCOND/CMOV/XCHG/CXCHG to find
// the comparison whose flags this JCOND/CMOV consumes.  Translate the upstream
// OJxxx opcode into an ARM condition code.
static ArmCondition get_cond_jump( code_ctx *ctx ) {
	int prev = 0;
	einstr *p;
	do {
		p = ctx->jit->reg_instrs + ctx->cur_op - (++prev);
	} while( p->op == MOV || p->op == JCOND || p->op == CMOV || p->op == XCHG || p->op == CXCHG );
	switch( p->size_offs ) {
	case OJFalse:
	case OJNull:
		return COND_EQ;
	case OJTrue:
	case OJNotNull:
		return COND_NE;
	// For ARM64 FCMP, NaN sets N=0, Z=0, C=1, V=1.  IEEE 754 ordered
	// predicates need to evaluate FALSE for NaN. HS (C==1) and HI (C==1
	// && Z==0) both fire on NaN — wrong. GE (N==V) and GT (Z==0 && N==V)
	// reject NaN since V differs from N. The x86 backend can use JUGte/JUGt
	// for FP only because x86 UCOMISS sets CF=1 on NaN, making JAE/JA
	// reject it; ARM's carry conventions are inverted from x86's.
	// LO (C==0) and LS (C==0 || Z==1) already reject NaN on ARM (C=1).
	case OJSGte:
		return COND_GE;
	case OJSGt:
		return COND_GT;
	case OJUGte:
		return COND_HS;
	case OJSLt:
		return is_fp_mode(p->mode) ? COND_LO : COND_LT;
	case OJSLte:
		return is_fp_mode(p->mode) ? COND_LS : COND_LE;
	case OJULt:
		return COND_LO;
	case OJEq:
		return COND_EQ;
	case OJNotEq:
		return COND_NE;
	case OJNotLt:
		// HS (C==1) fires on NaN (C=1) and on ordered >= (C=1) ✓.
		// GE (N==V) would reject NaN (V=1, N=0) — wrong, NaN means
		// "not less than" should fire.
		return COND_HS;
	case OJNotGte:
		// LT (N!=V) is signed less-than for INT, and for FP it fires on
		// NaN (V=1) — the right semantics for "not >=".
		// LO (C==0) would not fire on NaN (C=1) — wrong for FP.
		return COND_LT;
	case 0:
		if( p->op == DEBUG_BREAK ) return COND_EQ;
		// fallthrough
	default:
		jit_error("aarch64 get_cond_jump: unknown OJ opcode");
		return COND_AL;
	}
}

/** Whether a branch at `pos` can reach `target_byte_pos`: B.cond within ±1 MB, B within ±128 MB. */
static bool branch_reaches( int pos, int target_byte_pos, int is_cond ) {
	int imm = (target_byte_pos - pos) >> 2;
	return is_cond ? imm >= -(1 << 18) && imm < (1 << 18) : imm >= -(1 << 25) && imm < (1 << 25);
}

static void patch_branch( code_ctx *ctx, int pos, int target_byte_pos, int is_cond ) {
	int delta = target_byte_pos - pos;
	if( delta & 3 ) jit_error("aarch64 branch target not 4-byte aligned");
	int imm = delta >> 2;
	unsigned int *insn = (unsigned int*)&ctx->code.values[pos];
	if( is_cond ) {
		// imm19 lives in bits [23:5]; cond + 0x54000000 prefix retained.
		if( imm < -(1 << 18) || imm >= (1 << 18) )
			jit_error("aarch64 B.cond out of range");
		*insn = (*insn & ~(0x7FFFF << 5)) | ((imm & 0x7FFFF) << 5);
	} else {
		// imm26 lives in bits [25:0]; opcode 000101.
		if( imm < -(1 << 25) || imm >= (1 << 25) )
			jit_error("aarch64 B out of range");
		*insn = (*insn & ~0x03FFFFFF) | (imm & 0x03FFFFFF);
	}
}

// ----------------------------------------------------------------------------
// Operand materialization: ensure src is a live register; load through a temp
// if it's a constant or memory.  Returns the GPR encoding to use.
// ----------------------------------------------------------------------------
static Arm64Reg materialize_gpr_ex( code_ctx *ctx, ereg src, emit_mode mode, Arm64Reg tmp, Arm64Reg avoid ) {
	if( REG_KIND(src) == R_REG ) {
		Arm64Reg base = gpr_id(src);
		int v = REG_VALUE(src);
		if( v == 0 ) return base;
		emit_lea_imm(ctx, tmp, base, v);
		return tmp;
	}
	if( REG_KIND(src) == R_CONST ) {
		load_immediate(ctx, (int64_t)REG_VALUE(src), tmp, sf_for(mode) == 1);
		return tmp;
	}
	if( REG_KIND(src) == R_REG_PTR ) {
		// Load directly via emit_ld_st_ex so the offset-temp picker can avoid
		// `avoid` (typically the caller's outer base register).
		emit_ld_st_ex(ctx, true, mode, tmp, gpr_id(src), REG_VALUE(src), avoid);
		return tmp;
	}
	emit_mov(ctx, R(tmp), src, mode);
	return tmp;
}

static Arm64Reg materialize_gpr( code_ctx *ctx, ereg src, emit_mode mode, Arm64Reg tmp ) {
	return materialize_gpr_ex(ctx, src, mode, tmp, (Arm64Reg)-1);
}

static Arm64FpReg materialize_fpr( code_ctx *ctx, ereg src, emit_mode mode, Arm64FpReg tmp ) {
	if( REG_KIND(src) == R_REG ) return fpr_id(src);
	if( REG_KIND(src) == R_REG_PTR ) {
		Arm64Reg base = gpr_id(src);
		int offs = REG_VALUE(src);
		emit_ld_st(ctx, /*is_load=*/true, mode, tmp, base, offs);
		return tmp;
	}
	if( REG_KIND(src) == R_CONST ) {
		emit_load_fp_const(ctx, tmp, (uint64_t)REG_VALUE(src), mode);
		return tmp;
	}
	jit_error("aarch64 materialize_fpr: unsupported operand kind");
	return (Arm64FpReg)0;
}

// ----------------------------------------------------------------------------
// Bitfield helpers (SBFM / UBFM raw encoding) for sign/zero-extension.
// ----------------------------------------------------------------------------
static void emit_bitfield( code_ctx *ctx, int sf, int opc, int immr, int imms, Arm64Reg Rn, Arm64Reg Rd ) {
	// [31]=sf, [30:29]=opc (00=SBFM, 01=BFM, 10=UBFM), [28:23]=100110, [22]=N(=sf),
	// [21:16]=immr, [15:10]=imms, [9:5]=Rn, [4:0]=Rd
	unsigned int insn = ((unsigned)sf << 31) | ((unsigned)opc << 29) | (0x26u << 23) |
	                    ((unsigned)sf << 22) | ((immr & 0x3F) << 16) | ((imms & 0x3F) << 10) |
	                    ((Rn & 0x1F) << 5) | (Rd & 0x1F);
	EMIT32(ctx, insn);
}

static void emit_sxt_to_int( code_ctx *ctx, emit_mode in_mode, Arm64Reg Rn, Arm64Reg Rd ) {
	// SXTB Wd, Wn / SXTH Wd, Wn — produce sign-extended 32-bit result.
	switch( in_mode ) {
	case M_UI8:  emit_bitfield(ctx, 0, 0x00, 0, 7, Rn, Rd); break;
	case M_UI16: emit_bitfield(ctx, 0, 0x00, 0, 15, Rn, Rd); break;
	default: jit_error("emit_sxt_to_int unsupported in_mode");
	}
}

static void emit_sxt_to_ptr( code_ctx *ctx, emit_mode in_mode, Arm64Reg Rn, Arm64Reg Rd ) {
	// SBFM Xd, Xn, #0, #N — sign-extend to 64-bit.
	switch( in_mode ) {
	case M_UI8:  emit_bitfield(ctx, 1, 0x00, 0, 7, Rn, Rd); break;
	case M_UI16: emit_bitfield(ctx, 1, 0x00, 0, 15, Rn, Rd); break;
	case M_I32:  emit_bitfield(ctx, 1, 0x00, 0, 31, Rn, Rd); break;
	default: jit_error("emit_sxt_to_ptr unsupported in_mode");
	}
}

static void emit_uxt_to_w( code_ctx *ctx, emit_mode in_mode, Arm64Reg Rn, Arm64Reg Rd ) {
	// UXTB Wd, Wn / UXTH Wd, Wn — implemented as AND Wd, Wn, #mask.
	switch( in_mode ) {
	case M_UI8:  encode_logical_imm(ctx, 0, 0x00, 0, 0, 7, Rn, Rd); break;   // AND Wd, Wn, #0xFF
	case M_UI16: encode_logical_imm(ctx, 0, 0x00, 0, 0, 15, Rn, Rd); break;  // AND Wd, Wn, #0xFFFF
	default: jit_error("emit_uxt_to_w unsupported in_mode");
	}
}

// ----------------------------------------------------------------------------
// BINOP / UNOP integer.  e->size_offs encodes the upstream Haxe op (OAdd, ...).
// ARM has 3-operand ALU so we can write directly to `out` from `a, b`.
// ----------------------------------------------------------------------------
static void emit_div_mod( code_ctx *ctx, hl_op op, Arm64Reg out, Arm64Reg a, Arm64Reg b, int sf );

// a % (1 << k), 1 <= k <= 30, is a less the multiple of 1 << k that it truncates to toward zero: a biased by (1 << k) - 1
// when negative, with the low k bits cleared. `a` must not be TMP2.
static void emit_mod_pow2( code_ctx *ctx, Arm64Reg out, Arm64Reg a, int d ) {
	int k = 0;
	while( (1 << k) < d ) k++;
	emit_bitfield(ctx, 0, 0, 31, 31, a, ARM_TMP2);                                   // ASR #31
	encode_add_sub_reg(ctx, 0, 0, 0, SHIFT_LSR, ARM_TMP2, 32 - k, a, ARM_TMP2);       // a + bias
	encode_logical_imm(ctx, 0, 0x00, 0, 32 - k, 31 - k, ARM_TMP2, ARM_TMP2);          // AND #~(d - 1)
	encode_add_sub_reg(ctx, 0, 1, 0, 0, ARM_TMP2, 0, a, out);
}

// The remainder by a constant that needs no SDIV: a positive one the IR took as an immediate, or a power of two of either
// sign or INT_MIN it holds in a register. False for any other divisor, with nothing emitted.
static bool emit_mod_const( code_ctx *ctx, Arm64Reg out, Arm64Reg a, int d ) {
	if( d == INT32_MIN ) {
		// a itself but for INT_MIN, which gives 0. Comparing with 1 overflows for INT_MIN alone.
		encode_add_sub_imm(ctx, 0, 1, 1, 0, 1, a, XZR);
		encode_cond_select(ctx, 0, 0, a, COND_VS, 0, XZR, out);
		return true;
	}
	int ad = d < 0 ? -d : d;
	if( ad < 2 || (ad & (ad - 1)) != 0 )
		return false;
	emit_mod_pow2(ctx, out, a, ad);
	return true;
}

// Signed 32-bit division or remainder of `a` by a constant d >= 3 that is not a power of two, without SDIV
// (jit_div_const_magic in jit.h). `a` must not be TMP2/TMP3.
static void emit_div_const( code_ctx *ctx, hl_op op, Arm64Reg out, Arm64Reg a, int d ) {
	int k;
	uint64 magic;
	jit_div_const_magic(d, &k, &magic);
	emit_bitfield(ctx, 1, 0, 0, 31, a, ARM_TMP3);                                   // SXTW
	load_immediate(ctx, (int64_t)magic, ARM_TMP2, true);
	encode_madd_msub(ctx, 1, 0, ARM_TMP2, XZR, ARM_TMP3, ARM_TMP3);                 // MUL
	emit_bitfield(ctx, 1, 0, k, 63, ARM_TMP3, ARM_TMP3);                            // ASR #k
	encode_add_sub_reg(ctx, 0, 1, 0, SHIFT_ASR, a, 31, ARM_TMP3, ARM_TMP3);         // quotient
	if( op == OSDiv )
		emit_mov_gpr(ctx, out, ARM_TMP3, 0);
	else {
		load_immediate(ctx, d, ARM_TMP2, false);
		encode_madd_msub(ctx, 0, 1, ARM_TMP2, a, ARM_TMP3, out);                    // a - q * d
	}
}

// Unsigned 32-bit division or remainder of `a` by a constant d >= 1, without UDIV
// (jit_udiv_const_magic in jit.h). `a` must not be TMP2/TMP3.
static void emit_udiv_const( code_ctx *ctx, hl_op op, Arm64Reg out, Arm64Reg a, unsigned int d ) {
	if( d == 1 ) {
		if( op == OUDiv )
			emit_mov_gpr(ctx, out, a, 0);
		else
			load_immediate(ctx, 0, out, false);
		return;
	}
	if( (d & (d - 1)) == 0 ) {
		int k = 0;
		while( (1u << k) < d ) k++;
		if( op == OUDiv )
			emit_bitfield(ctx, 0, 2, k, 31, a, out);                               // LSR Wout, Wa, #k
		else
			encode_logical_imm(ctx, 0, 0x00, 0, 0, k - 1, a, out);                  // AND Wout, Wa, #(d - 1)
		return;
	}
	jit_udiv_magic mag = jit_udiv_const_magic(d);
	emit_mov_gpr(ctx, ARM_TMP3, a, 0);                                              // zero-extend Wa into X_TMP3
	load_immediate(ctx, (int64_t)(uint64_t)mag.m, ARM_TMP2, false);                 // zero-extend m into X_TMP2
	if( mag.add == 0 ) {
		encode_madd_msub(ctx, 1, 0, ARM_TMP2, XZR, ARM_TMP3, ARM_TMP3);             // MUL X_TMP3, X_TMP3, X_TMP2
		emit_bitfield(ctx, 1, 2, 32 + mag.shift, 63, ARM_TMP3, ARM_TMP3);           // LSR #(32 + shift)
	} else {
		encode_madd_msub(ctx, 1, 0, ARM_TMP2, XZR, ARM_TMP3, ARM_TMP2);             // MUL X_TMP2, X_TMP3, X_TMP2
		encode_add_sub_reg(ctx, 1, 0, 0, SHIFT_LSR, ARM_TMP2, 32, ARM_TMP3, ARM_TMP3); // ADD X_TMP3, X_TMP3, X_TMP2, LSR #32
		emit_bitfield(ctx, 1, 2, mag.shift, 63, ARM_TMP3, ARM_TMP3);                // LSR #shift
	}
	if( op == OUDiv )
		emit_mov_gpr(ctx, out, ARM_TMP3, 0);
	else {
		load_immediate(ctx, (int64_t)(uint64_t)d, ARM_TMP2, false);
		encode_madd_msub(ctx, 0, 1, ARM_TMP2, a, ARM_TMP3, out);                    // MSUB Wout, W_TMP3, W_TMP2, Wa
	}
}

static void emit_binop_int( code_ctx *ctx, hl_op op, ereg out_e, ereg a_e, ereg b_e, emit_mode mode ) {
	int sf = sf_for(mode);
	Arm64Reg out = (REG_KIND(out_e) == R_REG) ? gpr_id(out_e) : ARM_TMP1;
	Arm64Reg a = materialize_gpr(ctx, a_e, mode, ARM_TMP1);

	// Constant-imm fast paths (ADD/SUB, shifts, and positive constant div/mod).
	if( REG_KIND(b_e) == R_CONST ) {
		int64_t v = (int64_t)REG_VALUE(b_e);
		if( (op == OAdd || op == OSub) && v >= 0 && v <= 0xFFF ) {
			encode_add_sub_imm(ctx, sf, op == OSub ? 1 : 0, 0, 0, (int)v, a, out);
			goto mask_subword;
		}
		if( (op == OAdd || op == OSub) && v < 0 && -v <= 0xFFF ) {
			encode_add_sub_imm(ctx, sf, op == OSub ? 0 : 1, 0, 0, (int)-v, a, out);
			goto mask_subword;
		}
		if( op == OShl || op == OUShr || op == OSShr ) {
			int top = sf ? 63 : 31;
			int k = (int)(v & top);
			if( k == 0 )
				emit_mov_gpr(ctx, out, a, sf);
			else if( op == OShl )
				emit_bitfield(ctx, sf, 2, top + 1 - k, top - k, a, out);
			else if( op == OUShr )
				emit_bitfield(ctx, sf, 2, k, top, a, out);
			else
				emit_bitfield(ctx, sf, 0, k, top, a, out);
			goto mask_subword;
		}
		if( sf == 0 && op == OSDiv && v >= 1 ) {
			if( v == 1 ) {
				emit_mov_gpr(ctx, out, a, 0);
			} else if( (v & (v - 1)) == 0 && v <= (1LL << 30) ) {
				int k = 0;
				while( (1LL << k) < v ) k++;
				if( k == 1 ) {
					encode_add_sub_reg(ctx, 0, 0, 0, SHIFT_LSR, a, 31, a, ARM_TMP2);
					emit_bitfield(ctx, 0, 0, 1, 31, ARM_TMP2, out);
				} else {
					emit_bitfield(ctx, 0, 0, 31, 31, a, ARM_TMP2);
					encode_add_sub_reg(ctx, 0, 0, 0, SHIFT_LSR, ARM_TMP2, 32 - k, a, ARM_TMP2);
					emit_bitfield(ctx, 0, 0, k, 31, ARM_TMP2, out);
				}
			} else {
				emit_div_const(ctx, op, out, a, (int)v);
			}
			goto mask_subword;
		}
		if( sf == 0 && op == OSMod && v >= 1 ) {
			if( v == 1 ) {
				load_immediate(ctx, 0, out, false);
			} else if( !emit_mod_const(ctx, out, a, (int)v) ) {
				emit_div_const(ctx, op, out, a, (int)v);
			}
			goto mask_subword;
		}
	}

	int d;
	if( sf == 0 && (op == OUDiv || op == OUMod) && mode == M_I32 ) {
		unsigned int ud = 0;
		bool has_const = false;
		if( REG_KIND(b_e) == R_CONST ) {
			ud = (unsigned int)REG_VALUE(b_e);
			has_const = true;
		} else if( jit_binop_const_divisor(ctx->jit, ctx->cur_op, op, &d) ) {
			ud = (unsigned int)d;
			has_const = true;
		}
		if( has_const && ud >= 1 ) {
			emit_udiv_const(ctx, op, out, a, ud);
			goto mask_subword;
		}
	}
	if( sf == 0 && op == OSMod && mode == M_I32 && jit_mod_const_divisor(ctx->jit, ctx->cur_op, &d) && emit_mod_const(ctx, out, a, d) )
		goto mask_subword;

	Arm64Reg b = materialize_gpr_ex(ctx, b_e, mode, ARM_TMP2, a);

	switch( op ) {
	case OAdd: encode_add_sub_reg(ctx, sf, 0, 0, 0, b, 0, a, out); break;
	case OSub: encode_add_sub_reg(ctx, sf, 1, 0, 0, b, 0, a, out); break;
	case OMul: encode_madd_msub(ctx, sf, 0, b, XZR, a, out); break;
	case OAnd: encode_logical_reg(ctx, sf, 0x00, 0, 0, b, 0, a, out); break;
	case OOr:  encode_logical_reg(ctx, sf, 0x01, 0, 0, b, 0, a, out); break;
	case OXor: encode_logical_reg(ctx, sf, 0x02, 0, 0, b, 0, a, out); break;
	case OShl: encode_shift_reg(ctx, sf, 0x00, b, a, out); break;  // LSLV
	case OUShr: encode_shift_reg(ctx, sf, 0x01, b, a, out); break; // LSRV
	case OSShr: encode_shift_reg(ctx, sf, 0x02, b, a, out); break; // ASRV
	case OSDiv:
	case OUDiv:
	case OSMod:
	case OUMod:
		emit_div_mod(ctx, op, out, a, b, sf);
		break;
	default:
		jit_error("aarch64 emit_binop_int: unsupported op");
	}

	// Sub-word result truncation.  Loads/stores already truncate, but ALU on
	// 32-bit reg leaves upper W zero already; we only need a mask for 8/16-bit.
mask_subword:
	if( mode == M_UI8 ) {
		encode_logical_imm(ctx, 0, 0x00, 0, 0, 7, out, out);   // AND Wd, Wd, #0xFF
	} else if( mode == M_UI16 ) {
		encode_logical_imm(ctx, 0, 0x00, 0, 0, 15, out, out);  // AND Wd, Wd, #0xFFFF
	}

	if( REG_KIND(out_e) != R_REG ) {
		emit_mov(ctx, out_e, R(ARM_TMP1), mode);
	}
}

// ----------------------------------------------------------------------------
// Integer divide / modulo with Haxe semantics:
//   OUDiv:  b == 0       => 0
//   OUMod:  b == 0       => 0
//   OSDiv:  b == 0 || -1 => a*b   (matches x86; avoids INT_MIN/-1 overflow trap)
//   OSMod:  b == 0 || -1 => 0
// ARM SDIV/UDIV give 0 for div/0, but mod via MSUB needs explicit guarding.
// ----------------------------------------------------------------------------
static void emit_div_mod( code_ctx *ctx, hl_op op, Arm64Reg out, Arm64Reg a, Arm64Reg b, int sf ) {
	bool unsign = (op == OUDiv || op == OUMod);
	bool is_div = (op == OSDiv || op == OUDiv);

	// Test b for 0; signed ops also test for -1.
	encode_logical_reg(ctx, sf, 0x03, 0, 0, b, 0, b, XZR);  // TST b, b
	int jz_pos = byte_count(ctx->code);
	encode_branch_cond(ctx, 0, COND_EQ);  // patched later

	int jneg_pos = -1;
	if( !unsign ) {
		// CMN b, #1  (= b + 1; sets Z if b == -1)
		encode_add_sub_imm(ctx, sf, 0, 1, 0, 1, b, XZR);
		jneg_pos = byte_count(ctx->code);
		encode_branch_cond(ctx, 0, COND_EQ);
	}

	// Mainline.  encode_div's U bit is 0=UDIV, 1=SDIV (per the ARM ARM
	// bit-10 encoding) — pass `unsign ? 0 : 1`, NOT the inverse.
	if( is_div ) {
		// SDIV/UDIV out, a, b
		encode_div(ctx, sf, unsign ? 0 : 1, b, a, out);
	} else {
		// MSUB needs the ORIGINAL `a` and `b` after the divide; SDIV writes
		// `out`, so any of {out==a, out==b} would clobber a source.  Spill
		// the aliased operand(s) to backend temps first.  ARM_TMP3 is
		// reserved precisely for cases like this where we need a third
		// independent register.
		Arm64Reg a_safe = a, b_safe = b;
		if( out == a ) {
			emit_mov_gpr(ctx, ARM_TMP3, a, sf);
			a_safe = ARM_TMP3;
			if( b == a ) b_safe = ARM_TMP3; // a==b too: same value in TMP3
		}
		if( out == b && b_safe == b ) {
			// Need a different temp from a_safe (which may be ARM_TMP3 already).
			Arm64Reg t = (a_safe == ARM_TMP1) ? ARM_TMP2 : ARM_TMP1;
			emit_mov_gpr(ctx, t, b, sf);
			b_safe = t;
		}
		encode_div(ctx, sf, unsign ? 0 : 1, b_safe, a_safe, out);
		// MSUB out, out, b_safe, a_safe  =>  out = a_safe - out * b_safe
		encode_madd_msub(ctx, sf, 1, b_safe, a_safe, out, out);
	}
	int jdone_pos = byte_count(ctx->code);
	encode_branch_uncond(ctx, 0);

	// Special case path: result = 0 (mod or unsigned div) or a*b (signed div).
	int special_pos = byte_count(ctx->code);
	if( op == OSDiv ) {
		// out = a * b
		encode_madd_msub(ctx, sf, 0, b, XZR, a, out);
	} else {
		// out = 0
		encode_logical_reg(ctx, sf, 0x01, 0, 0, XZR, 0, XZR, out);  // ORR out, XZR, XZR
	}

	int after = byte_count(ctx->code);

	// Patch branches.
	int delta_jz = (special_pos - jz_pos) >> 2;
	*(unsigned int*)&ctx->code.values[jz_pos] =
		(*(unsigned int*)&ctx->code.values[jz_pos] & ~(0x7FFFF << 5)) | ((delta_jz & 0x7FFFF) << 5);
	if( jneg_pos >= 0 ) {
		int delta_jn = (special_pos - jneg_pos) >> 2;
		*(unsigned int*)&ctx->code.values[jneg_pos] =
			(*(unsigned int*)&ctx->code.values[jneg_pos] & ~(0x7FFFF << 5)) | ((delta_jn & 0x7FFFF) << 5);
	}
	int delta_done = (after - jdone_pos) >> 2;
	*(unsigned int*)&ctx->code.values[jdone_pos] =
		(*(unsigned int*)&ctx->code.values[jdone_pos] & ~0x03FFFFFF) | (delta_done & 0x03FFFFFF);
}

// ----------------------------------------------------------------------------
// BINOP / UNOP float.
// ----------------------------------------------------------------------------
static void emit_binop_fp( code_ctx *ctx, hl_op op, ereg out_e, ereg a_e, ereg b_e, emit_mode mode ) {
	bool out_to_mem = (REG_KIND(out_e) != R_REG);
	Arm64FpReg out = out_to_mem ? (Arm64FpReg)31 : fpr_id(out_e);
	// Use V29/V30 as scratch FP regs (in our scratch list, won't collide with `out`=V31).
	Arm64FpReg a = materialize_fpr(ctx, a_e, mode, (Arm64FpReg)29);
	Arm64FpReg b = materialize_fpr(ctx, b_e, mode, (Arm64FpReg)30);
	int type = (mode == M_F64) ? 1 : 0;
	int opcode;
	switch( op ) {
	case OAdd:  opcode = 0x02; break; // FADD
	case OSub:  opcode = 0x03; break; // FSUB
	case OMul:  opcode = 0x00; break; // FMUL
	case OSDiv: opcode = 0x01; break; // FDIV
	default: jit_error("aarch64 emit_binop_fp: unsupported op");
	}
	encode_fp_arith(ctx, /*M=*/0, /*S=*/0, type, b, opcode, a, out);
	if( out_to_mem ) {
		Arm64Reg base = gpr_id(out_e);
		int offs = REG_VALUE(out_e);
		emit_ld_st(ctx, false, mode, out, base, offs);
	}
}

// ----------------------------------------------------------------------------
// Fused multiply-add.  A float multiply whose product is read only by the add or
// subtract that follows it becomes one FMADD / FMSUB / FNMSUB, rounding once.
// Disabled by default: Haxeon rounds each Float operation separately to match
// x86-64 JIT, AOT (`-ffp-contract=off`), and Wasm (see float-multiply-add-rounding).
// Define HL_JIT_FP_CONTRACT to opt into single-rounding FMA contraction.
// ----------------------------------------------------------------------------
#ifdef HL_JIT_FP_CONTRACT
static void count_value_use( void *ptr, ereg *r ) {
	code_ctx *ctx = (code_ctx*)ptr;
	if( REG_KIND(*r) == R_VALUE && *r > 0 && ctx->value_uses[*r] < 2 ) ctx->value_uses[*r]++;
}

static void count_value_uses( code_ctx *ctx ) {
	jit_ctx *jit = ctx->jit;
	ctx->value_uses = (unsigned char*)hl_zalloc(&jit->falloc, jit->value_count);
	for(int i=0;i<jit->instr_count;i++)
		hl_emit_reg_iter(jit, jit->instrs + i, ctx, count_value_use);
	for(int b=0;b<jit->block_count;b++) {
		eblock *bl = jit->blocks + b;
		for(int p=0;p<bl->phi_count;p++)
			for(int k=0;k<bl->phis[p].nvalues;k++)
				count_value_use(ctx, bl->phis[p].values + k);
	}
}

// The IR instruction whose expansion holds register-pass instruction `pos`.
static int ir_instr_at( jit_ctx *jit, int pos ) {
	int lo = 0, hi = jit->instr_count - 1;
	while( lo < hi ) {
		int mid = (lo + hi + 1) >> 1;
		if( jit->reg_pos_map[mid] <= pos ) lo = mid; else hi = mid - 1;
	}
	return lo;
}

// The value written by IR instruction `pos`, or 0. values_writes increases from index 1.
static ereg ir_value_of( jit_ctx *jit, int pos ) {
	int lo = 1, hi = jit->value_count - 1;
	while( lo <= hi ) {
		int mid = (lo + hi) >> 1;
		int w = jit->values_writes[mid];
		if( w == pos ) return mid;
		if( w < pos ) lo = mid + 1; else hi = mid - 1;
	}
	return 0;
}

// The block holding IR instruction `pos`.
static eblock *ir_block_at( jit_ctx *jit, int pos ) {
	int lo = 0, hi = jit->block_count - 1;
	while( lo < hi ) {
		int mid = (lo + hi + 1) >> 1;
		if( jit->blocks[mid].start_pos <= pos ) lo = mid; else hi = mid - 1;
	}
	return jit->blocks + lo;
}

// Whether `v` is computed from `from` through nothing but float adds, subtracts, moves and the
// phis of the loop's body.
static bool adds_up_from( jit_ctx *jit, eblock *header, ereg v, ereg from, int depth ) {
	if( v == from ) return true;
	if( depth == 0 || IS_NULL(v) || !REG_IS_VAL(v) ) return false;
	if( v > 0 ) {
		einstr *e = jit->instrs + jit->values_writes[v];
		if( e->op == MOV ) return adds_up_from(jit, header, e->a, from, depth - 1); // the update of a local in a branch
		if( e->op != BINOP || !is_fp_mode(e->mode) || (e->size_offs != OAdd && e->size_offs != OSub) ) return false;
		return adds_up_from(jit, header, e->a, from, depth - 1) || adds_up_from(jit, header, e->b, from, depth - 1);
	}
	// a join inside the body: `if( c ) sum += x;`
	for(eblock *bl=header+1;bl<jit->blocks+jit->block_count && bl->start_pos<=header->loop_end;bl++)
		for(int p=0;p<bl->phi_count;p++) {
			ephi *phi = bl->phis + p;
			if( phi->value != v ) continue;
			for(int k=0;k<phi->nvalues;k++)
				if( adds_up_from(jit, header, phi->values[k], from, depth - 1) )
					return true;
			return false;
		}
	return false;
}

// Whether a back edge of the loop starting at `header` brings `phi` a new value computed from `from` in that way.
static bool carries_round( jit_ctx *jit, eblock *header, ephi *phi, ereg from, int depth ) {
	for(int k=0;k<phi->nvalues;k++)
		if( jit->blocks[phi->blocks[k]].start_pos >= header->start_pos && phi->values[k] != phi->value &&
			adds_up_from(jit, header, phi->values[k], from, depth) )
			return true;
	return false;
}

#define REDUCTION_DEPTH 12
#define FUSED_REDUCTIONS_MIN 3

/**
 * Whether fusing the add at IR position `pos`, which adds a product to `acc` and produces `sum`, would make its loop
 * slower.  A separate FADD leaves only a 2 cycle add on the path from one iteration's sum to the next, the multiply
 * running ahead of it, while FMADD puts its whole 4 cycle latency there (Neoverse N2, Apple cores).  In a short loop
 * with a lone reduction such as `sum += a[i] * b[i]`, that path is what bounds the iteration.
 *
 * It does not when the body is long enough to hide the latency, which is assumed of a loop that has a square root,
 * contains another loop, or carries FUSED_REDUCTIONS_MIN or more float reductions.  Only a recurrence through the
 * addend counts: in `x = x * r + c` the multiply is on the path either way, and fusing shortens it.
 */
static bool fusion_lengthens_reduction( jit_ctx *jit, int pos, ereg acc, ereg sum ) {
	eblock *block = ir_block_at(jit, pos);
	eblock *header = block->loop_end > 0 ? block : block->loop_parent;
	if( !header || pos > header->loop_end ) return false;

	bool carried = false;
	int reductions = 0;
	for(int p=0;p<header->phi_count;p++) {
		ephi *phi = header->phis + p;
		if( !is_fp_mode(phi->mode) ) continue;
		if( !carries_round(jit, header, phi, phi->value, REDUCTION_DEPTH) ) continue;
		reductions++;
		if( adds_up_from(jit, header, acc, phi->value, REDUCTION_DEPTH) && carries_round(jit, header, phi, sum, REDUCTION_DEPTH) )
			carried = true;
	}
	if( !carried || reductions >= FUSED_REDUCTIONS_MIN ) return false;

	for(eblock *bl=header+1;bl<jit->blocks+jit->block_count && bl->start_pos<=header->loop_end;bl++)
		if( bl->loop_end > 0 ) return false;
	for(int i=header->start_pos;i<=header->loop_end;i++)
		if( jit->instrs[i].op == UNOP && jit->instrs[i].size_offs == OJitSqrt )
			return false;
	return true;
}

/**
 * Emits the multiply at `cur_pos` together with the add or subtract after it, or returns false and emits nothing.
 * The two must be adjacent both in the IR, so no jump lands between them (a jump target starts with a BLOCK), and in
 * the register pass, so the multiply's operands are still in place.  A short loop's lone reduction is left unfused,
 * see fusion_lengthens_reduction.
 */
static bool emit_fused_mul_add( code_ctx *ctx, int cur_pos ) {
	jit_ctx *jit = ctx->jit;
	einstr *mul = jit->reg_instrs + cur_pos;
	if( cur_pos + 1 >= jit->reg_instr_count || mul->size_offs != OMul || !is_fp_mode(mul->mode) ) return false;
	einstr *add = mul + 1;
	if( add->op != BINOP || add->mode != mul->mode || (add->size_offs != OAdd && add->size_offs != OSub) ) return false;
	// A debugger may read the product.
	if( jit->mod->debug || !jit->reg_pos_map ) return false;

	int ir = ir_instr_at(jit, cur_pos);
	if( ir_instr_at(jit, cur_pos + 1) != ir + 1 ) return false;
	einstr *ir_mul = jit->instrs + ir, *ir_add = ir_mul + 1;
	if( ir_mul->op != BINOP || ir_mul->size_offs != OMul || ir_add->op != BINOP || ir_add->size_offs != add->size_offs )
		return false;
	ereg product = ir_value_of(jit, ir);
	if( !product || (ir_add->a != product && ir_add->b != product) ) return false;
	if( !ctx->value_uses ) count_value_uses(ctx);
	// One read in the whole function: the add's (so not both of its operands), and nothing needs the product later.
	if( ctx->value_uses[product] != 1 ) return false;

	bool product_first = ir_add->a == product;
	ereg acc_value = product_first ? ir_add->b : ir_add->a;
	if( fusion_lengthens_reduction(jit, ir + 1, acc_value, ir_value_of(jit, ir + 1)) ) return false;
	emit_mode mode = (emit_mode)mul->mode;
	ereg out_e = jit->reg_writes[cur_pos + 1];
	bool out_to_mem = (REG_KIND(out_e) != R_REG);
	Arm64FpReg out = out_to_mem ? (Arm64FpReg)31 : fpr_id(out_e);
	Arm64FpReg a = materialize_fpr(ctx, mul->a, mode, (Arm64FpReg)29);
	Arm64FpReg b = materialize_fpr(ctx, mul->b, mode, (Arm64FpReg)30);
	// V31 may also be the destination: the sources are all read before it is written.
	Arm64FpReg acc = materialize_fpr(ctx, product_first ? add->b : add->a, mode, (Arm64FpReg)31);
	int o1 = 0, o0 = 0; // FMADD: acc + a*b
	if( add->size_offs == OSub ) {
		o0 = 1; // FMSUB: acc - a*b
		if( product_first ) o1 = 1; // FNMSUB: a*b - acc
	}
	encode_fp_3src(ctx, mode == M_F64 ? 1 : 0, o1, o0, b, acc, a, out);
	if( out_to_mem )
		emit_ld_st(ctx, false, mode, out, gpr_id(out_e), REG_VALUE(out_e));
	return true;
}
#endif

static void emit_unop( code_ctx *ctx, int op, ereg out_e, ereg a_e, emit_mode mode ) {
	if( op == OJitBitCast ) {
		bool to_fp = is_fp_mode(mode);
		bool is64 = (mode == M_F64 || mode == M_PTR);
		int sf = is64 ? 1 : 0;
		int type = is64 ? 1 : 0;
		if( to_fp ) {
			emit_mode src_mode = is64 ? M_PTR : M_I32;
			bool out_to_mem = (REG_KIND(out_e) != R_REG);
			Arm64FpReg dst = out_to_mem ? (Arm64FpReg)31 : fpr_id(out_e);
			Arm64Reg src = materialize_gpr(ctx, a_e, src_mode, ARM_TMP1);
			// FMOV Dd, Xn (sf=1,type=1,opc=7) / FMOV Sd, Wn (sf=0,type=0,opc=7)
			encode_int_fcvt(ctx, sf, 0, type, 0, 7, src, dst);
			if( out_to_mem )
				emit_ld_st(ctx, false, mode, dst, gpr_id(out_e), REG_VALUE(out_e));
		} else {
			emit_mode src_mode = is64 ? M_F64 : M_F32;
			Arm64Reg dst = (REG_KIND(out_e) == R_REG) ? gpr_id(out_e) : ARM_TMP1;
			Arm64FpReg src = materialize_fpr(ctx, a_e, src_mode, (Arm64FpReg)29);
			// FMOV Xd, Dn (sf=1,type=1,opc=6) / FMOV Wd, Sn (sf=0,type=0,opc=6)
			encode_fcvt_int(ctx, sf, 0, type, 0, 6, src, dst);
			if( REG_KIND(out_e) != R_REG )
				emit_ld_st(ctx, false, mode, dst, gpr_id(out_e), REG_VALUE(out_e));
		}
		return;
	}
	if( is_fp_mode(mode) ) {
		bool out_to_mem = (REG_KIND(out_e) != R_REG);
		Arm64FpReg out = out_to_mem ? (Arm64FpReg)31 : fpr_id(out_e);
		Arm64FpReg a = materialize_fpr(ctx, a_e, mode, (Arm64FpReg)29);
		int type = (mode == M_F64) ? 1 : 0;
		switch( op ) {
		case ONeg:      encode_fp_1src(ctx, 0, 0, type, /*FNEG=*/2, a, out); break;
		case OJitAbs:   encode_fp_1src(ctx, 0, 0, type, /*FABS=*/1, a, out); break;
		case OJitSqrt:  encode_fp_1src(ctx, 0, 0, type, /*FSQRT=*/3, a, out); break;
		case OJitCeil:    encode_fp_1src(ctx, 0, 0, type, /*FRINTP=*/9, a, out); break;
		case OJitFloor:   encode_fp_1src(ctx, 0, 0, type, /*FRINTM=*/10, a, out); break;
		case OJitTrunc:   encode_fp_1src(ctx, 0, 0, type, /*FRINTZ=*/11, a, out); break;
		case OJitNearest: encode_fp_1src(ctx, 0, 0, type, /*FRINTN=*/8, a, out); break;
		default: jit_error("aarch64 emit_unop float: unsupported op");
		}
		if( out_to_mem ) {
			Arm64Reg base = gpr_id(out_e);
			int offs = REG_VALUE(out_e);
			emit_ld_st(ctx, false, mode, out, base, offs);
		}
		return;
	}
	int sf = sf_for(mode);
	Arm64Reg out = (REG_KIND(out_e) == R_REG) ? gpr_id(out_e) : ARM_TMP1;
	Arm64Reg a = materialize_gpr(ctx, a_e, mode, ARM_TMP1);
	switch( op ) {
	case ONeg:
		// SUB out, XZR, a  (NEG alias)
		encode_add_sub_reg(ctx, sf, 1, 0, 0, a, 0, XZR, out);
		break;
	case ONot:
		// EOR out, a, #1  (boolean toggle).  N must equal sf for value 1.
		encode_logical_imm(ctx, sf, 0x02, sf, 0, 0, a, out);
		break;
	case OIncr:
		encode_add_sub_imm(ctx, sf, 0, 0, 0, 1, a, out);
		break;
	case ODecr:
		encode_add_sub_imm(ctx, sf, 1, 0, 0, 1, a, out);
		break;
	default:
		jit_error("aarch64 emit_unop: unsupported op");
	}
	if( mode == M_UI8 ) {
		encode_logical_imm(ctx, 0, 0x00, 0, 0, 7, out, out);
	} else if( mode == M_UI16 ) {
		encode_logical_imm(ctx, 0, 0x00, 0, 0, 15, out, out);
	}
	if( REG_KIND(out_e) != R_REG ) emit_mov(ctx, out_e, R(ARM_TMP1), mode);
}

// ----------------------------------------------------------------------------
// Inline array and span bounds checks + indexed loads (OJitArrayGet/Check/Unchecked, OJitSpanGet*).
// Unsigned CMP W_idx, W_len rejects negative indices too; cold per-(file,line) OOB stubs
// set LR to the PC right after the branch and tail-branch to array_bounds_pos so stack
// traces resolve to the failing access.
// ----------------------------------------------------------------------------
static void emit_array_or_span_op( code_ctx *ctx, int op, ereg out_e, ereg array_e, ereg index_e, emit_mode mode ) {
	bool span = (op != OJitArrayGet && op != OJitArrayCheck && op != OJitArrayGetUnchecked);
	bool checked = (op != OJitArrayGetUnchecked);
	int size_offset = span ? (int)offsetof(vspan, length) : (int)offsetof(varray, size);
	int data_offset = span ? (int)offsetof(vspan, base) : (int)offsetof(varray, data);
	Arm64Reg array = materialize_gpr(ctx, array_e, M_PTR, ARM_TMP1);
	Arm64Reg index = materialize_gpr_ex(ctx, index_e, M_I32, ARM_TMP2, array);
	if( checked ) {
		emit_ld_st_ex(ctx, /*is_load=*/true, M_I32, ARM_TMP3, array, size_offset, index);
		encode_add_sub_reg(ctx, /*sf=*/0, /*SUB*/1, /*S=*/1, 0, ARM_TMP3, 0, index, XZR); // CMP W_index, W_len
		int branch_pos;
		if( !ctx->far_branches ) {
			branch_pos = byte_count(ctx->code);
			encode_branch_cond(ctx, 0, COND_HS);
		} else {
			encode_branch_cond(ctx, 2, COND_LO);
			branch_pos = byte_count(ctx->code);
			encode_branch_uncond(ctx, 0);
		}
		int_arr_add_impl(&ctx->jit->galloc, &ctx->array_fail_refs, branch_pos);
		int_arr_add_impl(&ctx->jit->galloc, &ctx->array_fail_refs, ctx->cur_bc_op);
	}
	if( op == OJitArrayCheck ) {
		Arm64Reg dst = (REG_KIND(out_e) == R_REG) ? gpr_id(out_e) : ARM_TMP1;
		emit_ld_st_ex(ctx, /*is_load=*/true, M_PTR, dst, array, data_offset, index);
		if( REG_KIND(out_e) != R_REG )
			emit_mov(ctx, out_e, R(ARM_TMP1), M_PTR);
		return;
	}
	emit_ld_st_ex(ctx, /*is_load=*/true, M_PTR, ARM_TMP1, array, data_offset, index);
	if( !span )
		encode_add_sub_imm(ctx, 1, 0, 0, 0, HL_WSIZE, ARM_TMP1, ARM_TMP1); // varray header word
	int size, V = 0, opc = 1, S;
	if( op == OJitSpanGetU8 ) {
		size = 0; opc = 1; S = 0; // LDRB Wt
	} else if( op == OJitSpanGetI8 ) {
		size = 0; opc = 3; S = 0; // LDRSB Wt
	} else if( op == OJitSpanGetU16 ) {
		size = 1; opc = 1; S = 1; // LDRH Wt, [base, idx, UXTW #1]
	} else if( op == OJitSpanGetI16 ) {
		size = 1; opc = 3; S = 1; // LDRSH Wt, [base, idx, UXTW #1]
	} else if( mode == M_I32 ) {
		size = 2; V = 0; opc = 1; S = 1; // LDR Wt, [base, idx, UXTW #2]
	} else if( mode == M_PTR ) {
		size = 3; V = 0; opc = 1; S = 1; // LDR Xt, [base, idx, UXTW #3]
	} else if( mode == M_F32 ) {
		size = 2; V = 1; opc = 1; S = 1; // LDR St, [base, idx, UXTW #2]
	} else if( mode == M_F64 ) {
		size = 3; V = 1; opc = 1; S = 1; // LDR Dt, [base, idx, UXTW #3]
	} else {
		jit_error("aarch64 emit_array_or_span_op: unsupported mode");
		return;
	}
	bool out_to_mem = (REG_KIND(out_e) != R_REG);
	if( V ) {
		Arm64FpReg dst = out_to_mem ? (Arm64FpReg)31 : fpr_id(out_e);
		encode_ldr_str_reg(ctx, size, 1, opc, index, EXTEND_UXTW, S, ARM_TMP1, (Arm64Reg)dst);
		if( out_to_mem )
			emit_ld_st(ctx, false, mode, dst, gpr_id(out_e), REG_VALUE(out_e));
	} else {
		Arm64Reg dst = out_to_mem ? ARM_TMP3 : gpr_id(out_e);
		encode_ldr_str_reg(ctx, size, 0, opc, index, EXTEND_UXTW, S, ARM_TMP1, dst);
		if( out_to_mem )
			emit_mov(ctx, out_e, R(ARM_TMP3), mode);
	}
}

// ----------------------------------------------------------------------------
// CONV / CONV_UNSIGNED.  e->mode = output mode, e->size_offs = input mode.
// ----------------------------------------------------------------------------
static void emit_conv( code_ctx *ctx, einstr *e, ereg out_e, bool unsign ) {
	emit_mode out_mode = e->mode;
	emit_mode in_mode = (emit_mode)e->size_offs;
	bool out_fp = is_fp_mode(out_mode);
	bool in_fp = is_fp_mode(in_mode);

	// Materialize source.
	Arm64Reg a_gpr = 0;
	Arm64FpReg a_fpr = (Arm64FpReg)0;
	if( in_fp ) {
		a_fpr = materialize_fpr(ctx, e->a, in_mode, (Arm64FpReg)29);
	} else {
		a_gpr = materialize_gpr(ctx, e->a, in_mode, ARM_TMP1);
	}

	// Pick output register encoding.  When the result lives in memory we route
	// the value through a backend-private temporary in the appropriate class.
	bool out_to_mem = REG_KIND(out_e) != R_REG;
	Arm64Reg dst_gpr = (!out_fp && !out_to_mem) ? gpr_id(out_e)
	                  : (!out_fp ? ARM_TMP2 : 0);
	// V31 is in our scratch list and serves as an FP temp; we still need to
	// emit a follow-up STR if the output is memory.
	Arm64FpReg dst_fpr = (out_fp && !out_to_mem) ? fpr_id(out_e)
	                    : (out_fp ? (Arm64FpReg)31 : (Arm64FpReg)0);

	if( in_fp && out_fp ) {
		// FCVT between F32/F64
		int type = (in_mode == M_F64) ? 1 : 0;       // input type
		int opcode = (in_mode == M_F32) ? 0x05 : 0x04; // F32->F64 = 0x05, F64->F32 = 0x04
		encode_fp_1src(ctx, 0, 0, type, opcode, a_fpr, dst_fpr);
	} else if( in_fp && !out_fp ) {
		// FP -> int.  FCVTZS / FCVTZU (round toward zero).
		int sf = sf_for(out_mode);
		int type = (in_mode == M_F64) ? 1 : 0;
		int rmode = 3;       // round toward zero
		int opc = unsign ? 1 : 0;  // 0=FCVTZS, 1=FCVTZU
		encode_fcvt_int(ctx, sf, 0, type, rmode, opc, a_fpr, dst_gpr);
	} else if( !in_fp && out_fp ) {
		// int -> FP. SCVTF / UCVTF.
		int sf = sf_for(in_mode);
		int type = (out_mode == M_F64) ? 1 : 0;
		int rmode = 0;
		int opc = unsign ? 3 : 2;  // 2=SCVTF, 3=UCVTF
		// First, widen sub-word inputs to full width.  UI8/UI16 are
		// unsigned regardless of the `unsign` flag (which here selects
		// SCVTF vs UCVTF), so always zero-extend the byte/half before
		// the FP conversion.
		Arm64Reg src = a_gpr;
		if( in_mode == M_UI8 || in_mode == M_UI16 ) {
			emit_uxt_to_w(ctx, in_mode, src, ARM_TMP1);
			src = ARM_TMP1;
		}
		encode_int_fcvt(ctx, sf, 0, type, rmode, opc, src, dst_fpr);
	} else {
		// int -> int.
		switch( in_mode ) {
		case M_UI8:
		case M_UI16:
			// UI8/UI16 are inherently unsigned in HL — widening to a larger
			// integer must always zero-extend, matching x86's MOVZX.  The
			// `unsign` flag is only meaningful for FP conversions.
			if( out_mode == M_PTR || out_mode == M_I32 ) {
				emit_uxt_to_w(ctx, in_mode, a_gpr, dst_gpr);
			} else if( out_mode == M_UI16 || out_mode == M_UI8 ) {
				emit_uxt_to_w(ctx, out_mode, a_gpr, dst_gpr);
			}
			break;
		case M_I32:
			if( out_mode == M_PTR ) {
				if( unsign ) emit_mov_gpr(ctx, dst_gpr, a_gpr, 0); // MOV Wd, Wn — zero-extends to X
				else emit_sxt_to_ptr(ctx, M_I32, a_gpr, dst_gpr);
			} else {
				emit_mov_gpr(ctx, dst_gpr, a_gpr, sf_for(out_mode));
				if( out_mode == M_UI8 || out_mode == M_UI16 )
					emit_uxt_to_w(ctx, out_mode, dst_gpr, dst_gpr);
			}
			break;
		case M_PTR:
			if( out_mode == M_I32 ) {
				emit_mov_gpr(ctx, dst_gpr, a_gpr, 0);  // truncate
			} else if( out_mode == M_UI8 || out_mode == M_UI16 ) {
				emit_uxt_to_w(ctx, out_mode, a_gpr, dst_gpr);
			} else {
				emit_mov_gpr(ctx, dst_gpr, a_gpr, 1);
			}
			break;
		default:
			jit_error("aarch64 emit_conv: unsupported int conversion");
		}
	}

	if( out_to_mem ) {
		if( out_fp ) {
			// STR D31/S31, [base+offs] — base might be inside a register operand
			// of `out_e`; use emit_ld_st with the FP class.
			Arm64Reg base = gpr_id(out_e);
			int offs = REG_VALUE(out_e);
			emit_ld_st(ctx, false, out_mode, dst_fpr, base, offs);
		} else {
			emit_mov(ctx, out_e, R(ARM_TMP2), out_mode);
		}
	}
}

// ----------------------------------------------------------------------------
// STORE / LOAD_ADDR / LEA.
// ----------------------------------------------------------------------------
static void emit_store( code_ctx *ctx, einstr *e ) {
	int offs = e->size_offs;
	Arm64Reg base;
	if( REG_KIND(e->a) == R_REG ) {
		base = gpr_id(e->a);
		// MK_STACK_OFFS(v) and MK_ADDR-like values encode the offset in the
		// register's value field; combine it with size_offs.  For regular
		// register operands REG_VALUE is 0, so this is a no-op.
		offs += REG_VALUE(e->a);
	} else {
		emit_mov(ctx, R(ARM_TMP1), e->a, M_PTR);
		base = ARM_TMP1;
	}
	if( is_fp_mode(e->mode) ) {
		if( REG_KIND(e->b) == R_REG ) {
			emit_ld_st(ctx, false, e->mode, fpr_id(e->b), base, offs);
		} else {
			// Route the bit pattern through a GPR.  STR writes the same bytes
			// regardless of FP vs. INT class.
			Arm64Reg tmp = (base == ARM_TMP1) ? ARM_TMP2 : ARM_TMP1;
			emit_mode int_mode = (e->mode == M_F32) ? M_I32 : M_PTR;
			if( REG_KIND(e->b) == R_CONST ) {
				if( REG_VALUE(e->b) == 0 ) {
					emit_ld_st_ex(ctx, false, int_mode, XZR, base, offs, (Arm64Reg)-1);
					return;
				}
				load_immediate(ctx, (int64_t)REG_VALUE(e->b), tmp, sf_for(int_mode) == 1);
			} else if( REG_KIND(e->b) == R_REG_PTR ) {
				// Spilled FP vreg: load via emit_ld_st_ex so the offset-temp picker
				// can avoid clobbering `base` (parked in ARM_TMP1 when e->a was spilled).
				emit_ld_st_ex(ctx, true, int_mode, tmp, gpr_id(e->b), REG_VALUE(e->b), base);
			} else {
				emit_mov(ctx, R(tmp), e->b, int_mode);
			}
			emit_ld_st_ex(ctx, false, int_mode, tmp, base, offs, (Arm64Reg)-1);
		}
		return;
	}
	int reg_t;
	if( REG_KIND(e->b) == R_REG && REG_VALUE(e->b) == 0 ) {
		reg_t = gpr_id(e->b);
	} else if( REG_KIND(e->b) == R_CONST && REG_VALUE(e->b) == 0 ) {
		reg_t = XZR;
	} else {
		Arm64Reg tmp = (base == ARM_TMP1) ? ARM_TMP2 : ARM_TMP1;
		if( REG_KIND(e->b) == R_REG ) {
			// MK_STACK_OFFS / LEA-rewritten ADDRESS: source encodes (reg, offs).
			// Materialize the effective address into tmp.
			emit_lea_imm(ctx, tmp, gpr_id(e->b), REG_VALUE(e->b));
		} else if( REG_KIND(e->b) == R_CONST ) {
			load_immediate(ctx, (int64_t)REG_VALUE(e->b), tmp, sf_for(e->mode) == 1);
		} else if( REG_KIND(e->b) == R_REG_PTR ) {
			// Load directly via emit_ld_st_ex so we can tell it to avoid
			// clobbering `base` (which lives in ARM_TMP1 when e->a was spilled).
			emit_ld_st_ex(ctx, true, e->mode, tmp, gpr_id(e->b), REG_VALUE(e->b), base);
		} else {
			emit_mov(ctx, R(tmp), e->b, e->mode);
		}
		reg_t = tmp;
	}
	emit_ld_st_ex(ctx, false, e->mode, reg_t, base, offs, (Arm64Reg)-1);
}

static void emit_load_addr( code_ctx *ctx, einstr *e, ereg out_e ) {
	emit_mode lmode = LOAD_MEM_MODE(e);
	Arm64Reg base;
	int offs = e->size_offs;
	if( REG_KIND(e->a) == R_REG ) {
		base = gpr_id(e->a);
		offs += REG_VALUE(e->a);
	} else {
		emit_mov(ctx, R(ARM_TMP1), e->a, M_PTR);
		base = ARM_TMP1;
	}
	if( is_fp_mode(lmode) ) {
		if( REG_KIND(out_e) == R_REG ) {
			emit_ld_st(ctx, true, lmode, fpr_id(out_e), base, offs);
		} else {
			// FP load into V31 then STR to memory dst.
			emit_ld_st(ctx, true, lmode, (Arm64FpReg)31, base, offs);
			Arm64Reg out_base = gpr_id(out_e);
			int out_offs = REG_VALUE(out_e);
			emit_ld_st(ctx, false, lmode, (Arm64FpReg)31, out_base, out_offs);
		}
		return;
	}
	Arm64Reg dst = (REG_KIND(out_e) == R_REG) ? gpr_id(out_e) : ARM_TMP2;
	emit_ld_st(ctx, true, lmode, dst, base, offs);
	if( LOAD_MEM_SIGNED(e) ) {
		if( e->mode == M_PTR ) emit_sxt_to_ptr(ctx, lmode, dst, dst);
		else emit_sxt_to_int(ctx, lmode, dst, dst);
	}
	if( REG_KIND(out_e) != R_REG ) {
		emit_mov(ctx, out_e, R(ARM_TMP2), e->mode);
	}
}

static void emit_lea( code_ctx *ctx, einstr *e, ereg out_e ) {
	int mult = e->size_offs & 0xFF;
	int offs = e->size_offs >> 8;
	if( REG_KIND(e->a) == R_REG ) offs += REG_VALUE(e->a);

	Arm64Reg out = (REG_KIND(out_e) == R_REG) ? gpr_id(out_e) : ARM_TMP1;
	Arm64Reg a;
	if( REG_KIND(e->a) == R_REG ) {
		a = gpr_id(e->a);
	} else {
		emit_mov(ctx, R(ARM_TMP1), e->a, M_PTR);
		a = ARM_TMP1;
	}

	if( mult == 0 || IS_NULL(e->b) ) {
		// out = a + offs
		if( offs == 0 ) {
			emit_mov_gpr(ctx, out, a, 1);
		} else if( offs > 0 && offs <= 0xFFF ) {
			encode_add_sub_imm(ctx, 1, 0, 0, 0, offs, a, out);
		} else if( offs < 0 && -offs <= 0xFFF ) {
			encode_add_sub_imm(ctx, 1, 1, 0, 0, -offs, a, out);
		} else {
			load_immediate(ctx, offs, ARM_TMP2, true);
			encode_add_sub_reg(ctx, 1, 0, 0, 0, ARM_TMP2, 0, a, out);
		}
	} else {
		if( mult != 1 && mult != 2 && mult != 4 && mult != 8 )
			jit_error("aarch64 LEA: unsupported scale");
		int shift = (mult == 1) ? 0 : (mult == 2) ? 1 : (mult == 4) ? 2 : 3;
		// Index width matches HL semantics — array indexes are M_I32.  Materialize
		// from a 32-bit slot so we don't read garbage from the adjacent vreg, and
		// use the extended-register ADD with UXTW so only the lower 32 bits feed
		// the address calculation.
		Arm64Reg b = materialize_gpr_ex(ctx, e->b, M_I32, ARM_TMP2, a);
		// out = a + UXTW(b) << shift
		encode_add_sub_ext(ctx, /*sf=*/1, /*op=*/0, /*S=*/0, b, /*option=UXTW*/2, shift, a, out);
		if( offs != 0 ) {
			if( offs > 0 && offs <= 0xFFF ) {
				encode_add_sub_imm(ctx, 1, 0, 0, 0, offs, out, out);
			} else if( offs < 0 && -offs <= 0xFFF ) {
				encode_add_sub_imm(ctx, 1, 1, 0, 0, -offs, out, out);
			} else {
				load_immediate(ctx, offs, ARM_TMP2, true);
				encode_add_sub_reg(ctx, 1, 0, 0, 0, ARM_TMP2, 0, out, out);
			}
		}
	}

	if( REG_KIND(out_e) != R_REG ) emit_mov(ctx, out_e, R(ARM_TMP1), M_PTR);
}

// ----------------------------------------------------------------------------
// CMOV / XCHG / PUSH_CONST / PREFETCH.
// ----------------------------------------------------------------------------
// ----------------------------------------------------------------------------
// ALLOC_OBJECT / ALLOC_BOXED: allocation from the thread's TLAB, as the x86-64
// backend expands it (see hl_jit_alloc_prepare). The register allocator treats
// the op as clobbering only its output, so the slow path keeps every scratch
// register it could hold a value in. Saving them takes far more code than the
// fast path, so each site only calls a helper that hl_codegen_init emits once.
// ----------------------------------------------------------------------------

// Room for the longest expansion: six guards, the bump, the line marks, zeroing and the slow path's call.
#define ALLOC_EXPANSION_BYTES	2048

// A forward CBZ/CBNZ (sf=1) or B.cond to the slow path, patched once that is placed (both keep imm19 in bits 5-23).
static int alloc_cbz( code_ctx *ctx, Arm64Reg r, bool nonzero ) {
	int pos = byte_count(ctx->code);
	encode_cbz_cbnz(ctx, 1, nonzero ? 1 : 0, 0, r);
	return pos;
}

static int alloc_branch_cond( code_ctx *ctx, ArmCondition cond ) {
	int pos = byte_count(ctx->code);
	encode_branch_cond(ctx, 0, cond);
	return pos;
}

// LDR/STR of the sampling countdown at [X16 + offset]. An offset beyond the scaled imm12 moves X16 there and back: the
// register-offset form would need a third scratch register, and X15 may hold the block.
static void emit_alloc_countdown( code_ctx *ctx, bool is_load, int offset ) {
	int high = offset & ~0x7FFF;
	if( high ) encode_add_sub_imm(ctx, 1, 0 /*ADD*/, 0, 1 /*LSL 12*/, high >> 12, ARM_TMP1, ARM_TMP1);
	emit_ld_st(ctx, is_load, M_PTR, ARM_TMP2, ARM_TMP1, offset - high);
	if( high ) encode_add_sub_imm(ctx, 1, 1 /*SUB*/, 0, 1 /*LSL 12*/, high >> 12, ARM_TMP1, ARM_TMP1);
}

// The checks between the guards and taking the block: leaves the buffers in X16 and the block's end in dst.
static void emit_alloc_slot( code_ctx *ctx, Arm64Reg dst, hl_jit_alloc_data *data, int *slow, int *nslow, bool sampling ) {
	// Object layouts keep lazy prototype initialization; primitive boxes need no prototype.
	if( data->runtime ) {
		load_immediate(ctx, (int64_t)(uintptr_t)&data->runtime->allocation_ready, ARM_TMP1, true);
		emit_ld_st(ctx, true, M_UI8, ARM_TMP1, ARM_TMP1, 0);
		slow[(*nslow)++] = alloc_cbz(ctx, ARM_TMP1, false);
	}
#ifdef HL_TLAB_STATIC_TLS
	// The thread's hl_thread_info, at the offset from the thread pointer that prepare measured, then its TLAB.
	EMIT32(ctx, 0xD53BD040 | ARM_TMP1); // MRS X16, TPIDR_EL0
	emit_ld_st(ctx, true, M_PTR, ARM_TMP1, ARM_TMP1, data->tls_offset);
	slow[(*nslow)++] = alloc_cbz(ctx, ARM_TMP1, false);
	emit_ld_st(ctx, true, M_PTR, ARM_TMP1, ARM_TMP1, (int)offsetof(hl_thread_info,gc_tlab));
	slow[(*nslow)++] = alloc_cbz(ctx, ARM_TMP1, false);
#else
	// The only thread's TLAB; NULL once a second thread has registered, and then every allocation takes the slow path.
	load_immediate(ctx, (int64_t)(uintptr_t)&hl_gc_sole_tlab, ARM_TMP1, true);
	emit_ld_st(ctx, true, M_PTR, ARM_TMP1, ARM_TMP1, 0);
	slow[(*nslow)++] = alloc_cbz(ctx, ARM_TMP1, false);
#endif
	if( sampling ) {
		// The allocation due to be sampled takes the slow call.
		emit_alloc_countdown(ctx, true, data->sample_offset);
		encode_add_sub_imm(ctx, 1, 1 /*SUB*/, 1 /*S*/, 0, 1, ARM_TMP2, XZR); // CMP X17, #1
		slow[(*nslow)++] = alloc_branch_cond(ctx, COND_LE);
	}
	// Bump the slot's cursor when the block fits below its limit.
	emit_ld_st(ctx, true, M_PTR, dst, ARM_TMP1, data->slot_offset);
	slow[(*nslow)++] = alloc_cbz(ctx, dst, false);
	encode_add_sub_imm(ctx, 1, 0 /*ADD*/, 0, 0, data->block, dst, dst);
	emit_ld_st(ctx, true, M_PTR, ARM_TMP2, ARM_TMP1, data->slot_offset + HL_WSIZE);
	encode_add_sub_reg(ctx, 1, 1 /*SUB*/, 1 /*S*/, 0, ARM_TMP2, 0, dst, XZR); // CMP dst, limit
	slow[(*nslow)++] = alloc_branch_cond(ctx, COND_HI);
}

static void emit_small_alloc( code_ctx *ctx, ereg out, hl_jit_alloc_data *data, int initialized ) {
	Arm64Reg dst = REG_KIND(out) == R_REG ? gpr_id(out) : ARM_TMP3;
	int slow[16], nslow = 0;
	// Under allocation profiling the one guard fails, and an out-of-line copy of the checks counts the allocation.
	bool can_sample = data->nguards == 1 && data->guards[0].address == (void*)&hl_alloc_blocked;
	int sample_ref = 0;
	// Policy guards (tracking, a pending stop of the world): any set bit takes the slow path.
	for( int i = 0; i < data->nguards; i++ ) {
		hl_jit_alloc_guard *guard = data->guards + i;
		load_immediate(ctx, (int64_t)(uintptr_t)guard->address, ARM_TMP1, true);
		emit_ld_st(ctx, true, guard->bytes == 1 ? M_UI8 : guard->bytes == 4 ? M_I32 : M_PTR, ARM_TMP1, ARM_TMP1, 0);
		if( guard->mask != ~(uint64)0 ) {
			load_immediate(ctx, (int64_t)guard->mask, ARM_TMP2, true);
			encode_logical_reg(ctx, 1, 0x00 /*AND*/, 0, 0, ARM_TMP2, 0, ARM_TMP1, ARM_TMP1);
		}
		if( can_sample )
			sample_ref = alloc_cbz(ctx, ARM_TMP1, true);
		else
			slow[nslow++] = alloc_cbz(ctx, ARM_TMP1, true);
	}
	emit_alloc_slot(ctx, dst, data, slow, &nslow, false);
	int take = byte_count(ctx->code);
	emit_ld_st(ctx, false, M_PTR, dst, ARM_TMP1, data->slot_offset);
	encode_add_sub_imm(ctx, 1, 1 /*SUB*/, 0, 0, data->block, dst, dst);
	if( data->line_bitmap_bytes ) {
		// Interleaved line-meta at base + line*4 (uint16_t starts at +0, uint16_t ends at +2 per 128 B line).
		bool spill_x0 = (dst == ARM_TMP3);
		Arm64Reg tmp3 = spill_x0 ? X0 : ARM_TMP3;
		if( spill_x0 ) {
			emit_sp_offs(ctx, -16);
			emit_ld_st(ctx, false, M_PTR, X0, SP_REG, 0);
		}
		for( int pass = 0; pass < 2; pass++ ) {
			int add_bytes = pass ? (data->block - 8) : 0;
			int field_offs = pass ? 2 : 0;
			// ARM_TMP2 = ptr + add_bytes
			if( add_bytes ) encode_add_sub_imm(ctx, 1, 0 /*ADD*/, 0, 0, add_bytes, dst, ARM_TMP2);
			else encode_logical_reg(ctx, 1, 0x01 /*ORR*/, 0, 0, dst, 0, XZR, ARM_TMP2);
			// ARM_TMP1 = (ptr & ~0xFFFF) + ((tmp2 & 0xFF80) >> 5) + field_offs
			load_immediate(ctx, -65536, tmp3, true);
			encode_logical_reg(ctx, 1, 0x00 /*AND*/, 0, 0, tmp3, 0, dst, ARM_TMP1);
			load_immediate(ctx, 0xFF80, tmp3, true);
			encode_logical_reg(ctx, 1, 0x00 /*AND*/, 0, 0, tmp3, 0, ARM_TMP2, tmp3);
			encode_add_sub_reg(ctx, 1, 0 /*ADD*/, 0, 1 /*LSR*/, tmp3, 5, ARM_TMP1, ARM_TMP1);
			if( field_offs ) encode_add_sub_imm(ctx, 1, 0 /*ADD*/, 0, 0, field_offs, ARM_TMP1, ARM_TMP1);
			// ARM_TMP2 = 1 << ((tmp2 >> 3) & 15)
			load_immediate(ctx, 3, tmp3, true);
			encode_shift_reg(ctx, 1, 0x01 /*LSRV*/, tmp3, ARM_TMP2, ARM_TMP2);
			load_immediate(ctx, 15, tmp3, true);
			encode_logical_reg(ctx, 0, 0x00 /*AND*/, 0, 0, tmp3, 0, ARM_TMP2, ARM_TMP2);
			load_immediate(ctx, 1, tmp3, false);
			encode_shift_reg(ctx, 0, 0x00 /*LSLV*/, ARM_TMP2, tmp3, ARM_TMP2);
			emit_ld_st(ctx, true, M_UI16, tmp3, ARM_TMP1, 0);
			encode_logical_reg(ctx, 0, 0x01 /*ORR*/, 0, 0, ARM_TMP2, 0, tmp3, tmp3);
			emit_ld_st(ctx, false, M_UI16, tmp3, ARM_TMP1, 0);
		}
		if( spill_x0 ) {
			emit_ld_st(ctx, true, M_PTR, X0, SP_REG, 0);
			emit_sp_offs(ctx, 16);
		}
	}
	// Preserve all default values, including primitive fields and scan padding.
	for( int offset = HL_WSIZE; offset < data->block; offset += HL_WSIZE )
		if( !(initialized & (1 << (offset / HL_WSIZE))) )
			emit_ld_st(ctx, false, M_PTR, XZR, dst, offset);
	load_immediate(ctx, (int64_t)(uintptr_t)data->type, ARM_TMP1, true);
	emit_ld_st(ctx, false, M_PTR, ARM_TMP1, dst, 0);
	int done = byte_count(ctx->code);
	encode_branch_uncond(ctx, 0);
	if( can_sample ) {
		patch_branch(ctx, sample_ref, byte_count(ctx->code), 1);
		// X16 still holds the guard's value: only the allocation callback blocking is counted here.
		hl_alloc_block_state sampling = {{0}};
		sampling.why[HL_ALLOC_BLOCKED_CALLBACK] = 1;
		load_immediate(ctx, (int64_t)sampling.any, ARM_TMP2, true);
		encode_add_sub_reg(ctx, 1, 1 /*SUB*/, 1 /*S*/, 0, ARM_TMP2, 0, ARM_TMP1, XZR); // CMP X16, X17
		slow[nslow++] = alloc_branch_cond(ctx, COND_NE);
		emit_alloc_slot(ctx, dst, data, slow, &nslow, true);
		// Count the allocation, then take the block as above.
		emit_alloc_countdown(ctx, true, data->sample_offset);
		encode_add_sub_imm(ctx, 1, 1 /*SUB*/, 0, 0, 1, ARM_TMP2, ARM_TMP2);
		emit_alloc_countdown(ctx, false, data->sample_offset);
		int back = byte_count(ctx->code);
		encode_branch_uncond(ctx, 0);
		patch_branch(ctx, back, take, 0);
	}
	for( int i = 0; i < nslow; i++ )
		patch_branch(ctx, slow[i], byte_count(ctx->code), 1);
	// The failed bump can leave an address in a free block; it is not a GC root, and the helper saves dst.
	load_immediate(ctx, 0, dst, true);
	load_immediate(ctx, (int64_t)(uintptr_t)data->type, ARM_TMP1, true);
	int call = ctx->jit->out_pos + byte_count(ctx->code);
	int helper = data->runtime ? ctx->alloc_slow_pos : ctx->box_slow_pos;
	if( ctx->jit->relocatable ) int_arr_add_impl(&ctx->jit->galloc, &ctx->near_refs, call);
	encode_branch_link(ctx, (helper - call) >> 2);
	emit_mov_gpr(ctx, dst, ARM_TMP1, 1);
	patch_branch(ctx, done, byte_count(ctx->code), 0);
	if( REG_KIND(out) != R_REG )
		emit_mov(ctx, out, R(ARM_TMP3), M_PTR);
}

static void emit_cmov_arm( code_ctx *ctx, ereg out_e, ereg a_e, emit_mode mode, ArmCondition cond ) {
	if( REG_KIND(out_e) != R_REG ) jit_error("aarch64 CMOV non-reg out");
	if( is_fp_mode(mode) ) {
		// Preserve the existing destination when the condition is false,
		// matching x86's branch-based floating CMOV.
		Arm64FpReg out = fpr_id(out_e);
		Arm64FpReg a = materialize_fpr(ctx, a_e, mode, (Arm64FpReg)31);
		int branch_pos = byte_count(ctx->code);
		encode_branch_cond(ctx, 0, (ArmCondition)(cond ^ 1));
		emit_mov_fpr(ctx, out, a, mode);
		patch_branch(ctx, branch_pos, byte_count(ctx->code), 1);
		return;
	}
	Arm64Reg out = gpr_id(out_e);
	Arm64Reg a = materialize_gpr(ctx, a_e, mode, ARM_TMP1);
	// CSEL out, a, out, cond (if cond: out=a; else out=out). The IR
	// mode matters for loading `a`: a spilled Bool/byte must use LDRB, not an 8-byte load.
	// The select itself is always 64-bit, as x86 uses a 64-bit CMOV: a 32-bit CSEL zeroes the upper half of `out`
	// even when the condition fails, and the allocator may keep a live pointer there on that path.
	encode_cond_select(ctx, 1, 0, out, cond, 0, a, out);
}

// Swaps two operands, at least one a register, through a backend-private temp as x86 does: V31 for floats, X15 otherwise
// (emit_mov may use X16 itself to reach a stack slot).
static void emit_swap( code_ctx *ctx, ereg a, ereg b, emit_mode mode ) {
	ereg tmp = is_fp_mode(mode) ? R(64 + 31) : R(ARM_TMP3);
	emit_mov(ctx, tmp, a, mode);
	emit_mov(ctx, a, b, mode);
	emit_mov(ctx, b, tmp, mode);
}

static void emit_xchg( code_ctx *ctx, einstr *e ) {
	if( REG_KIND(e->a) != R_REG && REG_KIND(e->b) != R_REG )
		jit_error("aarch64 XCHG without a register operand");
	emit_swap(ctx, e->a, e->b, e->mode);
}

// The register allocator's swap on the taken edge of a conditional jump: swaps only when the preceding compare's
// condition holds, leaving the flags for the jump that follows.
static void emit_cxchg( code_ctx *ctx, einstr *e, ArmCondition cond ) {
	if( REG_KIND(e->a) != R_REG || REG_KIND(e->b) != R_REG )
		jit_error("aarch64 CXCHG with non-reg operand");
	int skip = byte_count(ctx->code);
	encode_branch_cond(ctx, 0, (ArmCondition)(cond ^ 1));
	emit_swap(ctx, e->a, e->b, e->mode);
	patch_branch(ctx, skip, byte_count(ctx->code), 1);
}

static void emit_push_const( code_ctx *ctx, einstr *e ) {
	if( e->mode != M_PTR ) jit_error("aarch64 PUSH_CONST non-ptr mode");
	load_immediate(ctx, (int64_t)e->value, ARM_TMP1, true);
	emit_sp_offs(ctx, -16);
	encode_ldr_str_imm(ctx, 3, 0, 0, 0, SP_REG, ARM_TMP1);  // STR X16, [SP]: SP stays aligned
}

static int reserve_const_segment( code_ctx *ctx, int size, int align );

// The shared emitter uses PUSH_ADDR immediately before the null-access
// CALL_PTR. x86 pushes a synthetic return address and jumps to its helper;
// AArch64 keeps the same unwind-visible return address in LR and branches to
// the helper without linking. The target is filled from the per-function
// position map once the whole IR function has been emitted.
static void emit_push_addr( code_ctx *ctx, einstr *e ) {
	int target_op = ctx->cur_op + 1 + e->size_offs;
	int const_off = reserve_const_segment(ctx, 8, 8);
	*(uint64_t*)byte_addr(ctx->const_table, const_off) = 0;
	int adrp_pos = byte_count(ctx->code);
	encode_adrp(ctx, 0, 0, LR);
	encode_ldr_str_imm(ctx, 3, 0, 1, 0, LR, LR);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->const_refs, ctx->jit->out_pos + adrp_pos);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->const_refs, const_off);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->const_addr, const_off);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->const_addr, target_op);
	ctx->pending_push_addr = true;
}

// ----------------------------------------------------------------------------
// Phase 4: constant-pool helpers.
// ----------------------------------------------------------------------------

#define JIT_FUN_REF 3
static void near_ref_move( unsigned char *ref, int base ) {
	unsigned int *insn = (unsigned int*)ref; // B or BL: imm26
	*insn = (*insn & ~0x03FFFFFFu) | ((*insn - (unsigned)(base >> 2)) & 0x03FFFFFF);
}
#define JIT_ALLOC_STUBS // hl_codegen_share copies their positions too
#include "jit_join.h"

// Insert (or find) a 64-bit value in the constant table; record the current
// emission point as an ADRP+LDR (or ADRP+ADD) pair to be patched later.
// Returns the byte offset of the value inside ctx->const_table.
static int alloc_const( code_ctx *ctx, uint64_t value, int adrp_pos ) {
	int pos = const_value(ctx, value);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->const_refs, ctx->jit->out_pos + adrp_pos);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->const_refs, pos);
	return pos;
}

// Emit ADRP dst, page ; LDR dst, [dst, #lo12]  — load constant `value` from pool.
static void emit_const_load( code_ctx *ctx, Arm64Reg dst, uint64_t value ) {
	int adrp_pos = byte_count(ctx->code);
	encode_adrp(ctx, 0, 0, dst);                   // imm21 placeholder
	encode_ldr_str_imm(ctx, 3, 0, 1, 0, dst, dst); // LDR Xd, [Xd, #0]
	alloc_const(ctx, value, adrp_pos);
}

// Emit ADRP dst, page ; ADD dst, dst, #lo12  — load address of pool entry `value`.
static void emit_const_addr( code_ctx *ctx, Arm64Reg dst, uint64_t value ) {
	int adrp_pos = byte_count(ctx->code);
	encode_adrp(ctx, 0, 0, dst);                                // imm21 placeholder
	encode_add_sub_imm(ctx, 1, 0, 0, 0, 0, dst, dst);           // ADD Xd, Xd, #0
	alloc_const(ctx, value, adrp_pos);
}

// Emit ADRP+ADD pair targeting an offset INSIDE the const table (used for
// jump-table base addressing). The offset is recorded directly, not the value.
static void emit_pool_offset_addr( code_ctx *ctx, Arm64Reg dst, int const_offset ) {
	int adrp_pos = byte_count(ctx->code);
	encode_adrp(ctx, 0, 0, dst);
	encode_add_sub_imm(ctx, 1, 0, 0, 0, 0, dst, dst);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->const_refs, ctx->jit->out_pos + adrp_pos);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->const_refs, const_offset);
}

// ----------------------------------------------------------------------------
// Phase 4: call ops, LOAD_FUN, JUMP_TABLE.
// ----------------------------------------------------------------------------

// CALL_FUN: emit BL with a deferred imm26 patch (resolved in flush_consts once
// jit->mod->functions_ptrs[fid] holds the in-output offset).
static void emit_call_fun( code_ctx *ctx, einstr *e ) {
	int pos = byte_count(ctx->code);
	encode_branch_link(ctx, 0); // imm26 placeholder
	int_arr_add_impl(&ctx->jit->galloc, &ctx->funs, ctx->jit->out_pos + pos);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->funs, (int)e->a);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->funs, /*kind=BL*/0);
}

// LOAD_FUN: emit ADRP + ADD with a deferred imm21+imm12 patch — produces the
// absolute address of the JIT-compiled function in `out`.
static void emit_load_fun( code_ctx *ctx, ereg out_e, int fid ) {
	Arm64Reg out = (REG_KIND(out_e) == R_REG) ? gpr_id(out_e) : ARM_TMP1;
	int pos = byte_count(ctx->code);
	encode_adrp(ctx, 0, 0, out);
	encode_add_sub_imm(ctx, 1, 0, 0, 0, 0, out, out);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->funs, ctx->jit->out_pos + pos);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->funs, fid);
	int_arr_add_impl(&ctx->jit->galloc, &ctx->funs, /*kind=ADRP+ADD*/1);
	if( REG_KIND(out_e) != R_REG ) emit_mov(ctx, out_e, R(ARM_TMP1), M_PTR);
}

// CALL_PTR: indirect call via constant pool, with shortcuts for the two known
// near-call targets (hl_null_access, hl_jit_null_field_access).
static void emit_call_ptr( code_ctx *ctx, einstr *e ) {
	uint64_t target = (uint64_t)e->value;
	int near_pos = -1;
	if( target == (uint64_t)(uintptr_t)hl_null_access )
		near_pos = ctx->null_access_pos;
	else if( target == (uint64_t)(uintptr_t)hl_jit_null_field_access )
		near_pos = ctx->null_field_pos;

	if( near_pos >= 0 ) {
		// PUSH_ADDR has already installed the synthetic return address in LR;
		// branch without linking so the helper's RET returns to that address.
		// Otherwise use an ordinary BL for a normal direct helper call.
		int pos = ctx->jit->out_pos + byte_count(ctx->code);
		intptr_t delta = (intptr_t)near_pos - (intptr_t)pos;
		int imm26 = (int)(delta >> 2);
		if( ctx->jit->relocatable ) int_arr_add_impl(&ctx->jit->galloc, &ctx->near_refs, pos);
		if( ctx->pending_push_addr )
			encode_branch_uncond(ctx, imm26);
		else
			encode_branch_link(ctx, imm26);
		ctx->pending_push_addr = false;
	} else {
		if( ctx->pending_push_addr )
			jit_error("aarch64 PUSH_ADDR used with non-local CALL_PTR");
		emit_const_load(ctx, ARM_TMP1, target);
		encode_branch_reg(ctx, /*BLR*/1, ARM_TMP1);
	}
	// Sub-word return masking to match x86's MOVZX behavior.
	if( e->mode == M_UI8 )
		encode_logical_imm(ctx, 0, 0x00, 0, 0, 7, X0, X0);
	else if( e->mode == M_UI16 )
		encode_logical_imm(ctx, 0, 0x00, 0, 0, 15, X0, X0);
}

// CALL_REG: BLR <Xn>.
static void emit_call_reg( code_ctx *ctx, einstr *e ) {
	Arm64Reg target = materialize_gpr(ctx, e->a, M_PTR, ARM_TMP1);
	encode_branch_reg(ctx, /*BLR*/1, target);
	// Indirect targets can be native functions, which return narrow values in the low bits.
	if( e->mode == M_UI8 )
		encode_logical_imm(ctx, 0, 0x00, 0, 0, 7, X0, X0);
	else if( e->mode == M_UI16 )
		encode_logical_imm(ctx, 0, 0x00, 0, 0, 15, X0, X0);
}

// JUMP_TABLE: dispatch through a const_table-resident jump table whose entries
// are absolute target addresses (filled in hl_codegen_final).  Index value lives
// in e->a (32-bit int).  Falls through after BR — caller assumes no return.
static void emit_jump_table( code_ctx *ctx, einstr *e ) {
	int n = e->nargs;
	int start = reserve_const_segment(ctx, 8 * n, 16);

	// Materialize index as a zero-extended 64-bit value.  IR convention: e->a
	// holds an int (M_I32); MOV Wn, Wn zero-extends to X.
	Arm64Reg idx;
	if( REG_KIND(e->a) == R_REG ) {
		Arm64Reg src = gpr_id(e->a);
		// MOV W17, Wsrc — clears upper 32 bits.
		encode_logical_reg(ctx, 0, 0x01, 0, 0, src, 0, XZR, ARM_TMP2);
		idx = ARM_TMP2;
	} else {
		emit_mov(ctx, R(ARM_TMP2), e->a, M_I32);
		// Re-zero-extend to be safe.
		encode_logical_reg(ctx, 0, 0x01, 0, 0, ARM_TMP2, 0, XZR, ARM_TMP2);
		idx = ARM_TMP2;
	}

	emit_pool_offset_addr(ctx, ARM_TMP1, start);
	// LDR X16, [X16, idx, LSL #3]  size=3, V=0, opc=1, option=3 (LSL/UXTX), S=1
	encode_ldr_str_reg(ctx, 3, 0, 1, idx, /*option=*/3, /*S=*/1, ARM_TMP1, ARM_TMP1);
	encode_branch_reg(ctx, /*BR*/0, ARM_TMP1);

	ereg *args = hl_emit_get_args(ctx->jit->emit, e);
	for( int k = 0; k < n; k++ ) {
		int_arr_add_impl(&ctx->jit->galloc, &ctx->const_addr, start + k * 8);
		int_arr_add_impl(&ctx->jit->galloc, &ctx->const_addr, hl_jit_jump_destination(ctx->jit, ctx->cur_op + (int)args[k] + 1));
	}
}

static void emit_prefetch( code_ctx *ctx, einstr *e ) {
	int prfop;
	switch( e->size_offs ) {
	case 0: prfop = 0; break;   // PLDL1KEEP
	case 1: prfop = 2; break;   // PLDL2KEEP
	case 2: prfop = 4; break;   // PLDL3KEEP
	case 3: prfop = 1; break;   // PLDL1STRM
	case 4: prfop = 16; break;  // PSTL1KEEP
	default: jit_error("aarch64 PREFETCH: bad size_offs");
	}
	Arm64Reg base;
	if( REG_KIND(e->a) == R_REG ) {
		base = gpr_id(e->a);
	} else {
		emit_mov(ctx, R(ARM_TMP1), e->a, M_PTR);
		base = ARM_TMP1;
	}
	// PRFM: size=11, V=0, opc=10, imm12=0, Rn=base, Rt=prfop
	encode_ldr_str_imm(ctx, 3, 0, 2, 0, base, (Arm64Reg)prfop);
}

// ============================================================================
// hl_codegen_flush
// ============================================================================

void hl_codegen_flush( jit_ctx *jit ) {
	code_ctx *ctx = jit->code;
	if( ctx->flushed ) return;
	ctx->flushed = true;
	jit->code_size = ctx->code.cur;
	jit->code_instrs = ctx->code.values;
	jit->code_pos_map = ctx->pos_map;
	if( ctx->pos_map ) ctx->pos_map[ctx->cur_op + 1] = ctx->code.cur;
}

// ============================================================================
// hl_codegen_function — the main per-IR-op switch
// ============================================================================

static bool codegen_function_pass( jit_ctx *jit );

void hl_codegen_function( jit_ctx *jit ) {
	code_ctx *ctx = jit->code;
	int funs_start = int_arr_count(ctx->funs), const_refs_start = int_arr_count(ctx->const_refs),
		const_addr_start = int_arr_count(ctx->const_addr), near_refs_start = int_arr_count(ctx->near_refs);
	ctx->far_branches = false;
	if( codegen_function_pass(jit) ) return;
	// A conditional jump did not reach its target: emit the function again with far conditional jumps, dropping the
	// relocations the first pass recorded. Its constants stay pooled; the second pass finds the same ones.
	ctx->funs.cur = funs_start;
	ctx->const_refs.cur = const_refs_start;
	ctx->const_addr.cur = const_addr_start;
	ctx->near_refs.cur = near_refs_start;
	ctx->far_branches = true;
	if( !codegen_function_pass(jit) ) jit_error("aarch64 far conditional branch out of range");
}

/** Emits the current function; false when a conditional jump cannot reach its target and `far_branches` is off. */
static bool codegen_function_pass( jit_ctx *jit ) {
	code_ctx *ctx = jit->code;
	ctx->flushed = false;
	byte_free(&ctx->code);
	int_arr_free(&ctx->branch_fixups);
	int_arr_reset(&ctx->array_fail_refs);
	int_arr_reset(&ctx->array_fail_stubs);
	free(ctx->pos_map);
	ctx->pos_map = (int*)malloc((jit->reg_instr_count + 1) * sizeof(int));
	ctx->pos_map[0] = 0;
	ctx->pending_push_addr = false;
	ctx->value_uses = NULL;
	byte_reserve(ctx->code, 64);
	ctx->code.cur -= 64;

	int const_addr_prev = int_arr_count(ctx->const_addr);
	if( hl_jit_entry_pad(jit->mod) ) {
		// Callers of a patchable module reach this entry directly: the first patch of the function turns this NOP into a
		// B to its new code or stub with one aligned store (see hl_jit_patch_entry_jump).
		EMIT32(ctx, 0xD503201F);
		ctx->pos_map[0] = byte_count(ctx->code);
	}

	int dbg_op = 0;
	for( int cur_pos = 0; cur_pos < jit->reg_instr_count; cur_pos++ ) {
		einstr *e = jit->reg_instrs + cur_pos;
		ereg out = jit->reg_writes[cur_pos];
		int reserve = (e->op == ALLOC_OBJECT || e->op == ALLOC_BOXED) ? ALLOC_EXPANSION_BYTES : 64;
		byte_reserve(ctx->code, reserve);
		ctx->code.cur -= reserve;
		ctx->cur_op = cur_pos;
		if( cur_pos > 0 ) ctx->pos_map[cur_pos] = ctx->code.cur;
		if( jit->fun && jit->emit_pos_map && jit->reg_pos_map ) {
			while( dbg_op + 1 < jit->fun->nops && jit->reg_pos_map[jit->emit_pos_map[dbg_op + 1]] <= cur_pos )
				dbg_op++;
		}
		ctx->cur_bc_op = dbg_op;

		switch( e->op ) {
		case LOAD_ARG:
			// nop — argument lives in its allocated register already
			continue;
		case NOP:
			// HINT #0  (NOP)
			EMIT32(ctx, 0xD503201F);
			break;
		case MOV:
			emit_mov(ctx, out, e->a, e->mode);
			break;
		case LOAD_CONST:
			emit_load_const(ctx, out, e->value, e->mode);
			break;
		case RET:
			// Result placement was handled by upstream regs phase via a preceding
			// regs_emit_mov(out, e->a). Here we just emit the actual return.
			encode_branch_reg(ctx, /*opc=*/2 /*RET*/, LR);
			break;
		case PUSH:
			emit_push(ctx, e->a, e->mode);
			break;
		case POP:
			emit_pop(ctx, e->a, e->mode);
			break;
		case STACK_OFFS:
			emit_sp_offs(ctx, e->size_offs);
			break;
		case CMP:
			emit_cmp(ctx, e);
			break;
		case TEST:
			emit_test(ctx, e);
			break;
		case JCOND:
			emit_jump_cond(ctx, get_cond_jump(ctx), e->size_offs);
			break;
		case JUMP:
			emit_jump(ctx, e->size_offs);
			break;
		case DEBUG_BREAK:
			// BRK #0  — encoded as 0xD4200000
			EMIT32(ctx, 0xD4200000);
			break;
		case BINOP:
			if( e->size_offs >= OJitArrayGet && e->size_offs <= OJitArrayGetUnchecked )
				emit_array_or_span_op(ctx, e->size_offs, out, e->a, e->b, e->mode);
			else if( e->size_offs == OJitSelect ) {
				ArmCondition cond = get_cond_jump(ctx);
				if( is_fp_mode(e->mode) ) {
					int type = (e->mode == M_F64) ? 1 : 0;
					Arm64FpReg dst = (REG_KIND(out) == R_REG) ? fpr_id(out) : (Arm64FpReg)31;
					Arm64FpReg ta = materialize_fpr(ctx, e->a, e->mode, (Arm64FpReg)29);
					Arm64FpReg fb = materialize_fpr(ctx, e->b, e->mode, (Arm64FpReg)30);
					// FCSEL Dd/Sd, Dn/Sn, Dm/Sm, cond
					unsigned int insn = 0x1E200C00u | ((unsigned)type << 22) | ((unsigned)fb << 16) |
					                    ((unsigned)cond << 12) | ((unsigned)ta << 5) | (unsigned)dst;
					EMIT32(ctx, insn);
					if( REG_KIND(out) != R_REG )
						emit_ld_st(ctx, false, e->mode, dst, gpr_id(out), REG_VALUE(out));
				} else {
					int sf = sf_for(e->mode);
					Arm64Reg dst = (REG_KIND(out) == R_REG) ? gpr_id(out) : ARM_TMP3;
					Arm64Reg ta = materialize_gpr(ctx, e->a, e->mode, ARM_TMP1);
					Arm64Reg fb = materialize_gpr_ex(ctx, e->b, e->mode, ARM_TMP2, ta);
					encode_cond_select(ctx, sf, 0, fb, cond, 0, ta, dst);
					if( REG_KIND(out) != R_REG ) emit_mov(ctx, out, R(ARM_TMP3), e->mode);
				}
			}
#ifdef HL_JIT_FP_CONTRACT
			else if( emit_fused_mul_add(ctx, cur_pos) )
			{
				cur_pos++; // the add or subtract is emitted too
				ctx->pos_map[cur_pos] = ctx->pos_map[cur_pos - 1];
			}
#endif
			else if( is_fp_mode(e->mode) )
				emit_binop_fp(ctx, (hl_op)e->size_offs, out, e->a, e->b, e->mode);
			else
				emit_binop_int(ctx, (hl_op)e->size_offs, out, e->a, e->b, e->mode);
			break;
		case UNOP:
			// jit_emit.c lowers `not b` and similar boolean toggles as a UNOP
			// with two operands (a, b=immediate, op=OXor).  Dispatch the
			// two-operand form through the regular binop handler so OXor/OAnd/OOr
			// don't need a second copy of the encoding.
			if( !IS_NULL(e->b) ) {
				if( is_fp_mode(e->mode) )
					emit_binop_fp(ctx, (hl_op)e->size_offs, out, e->a, e->b, e->mode);
				else
					emit_binop_int(ctx, (hl_op)e->size_offs, out, e->a, e->b, e->mode);
			} else {
				emit_unop(ctx, (hl_op)e->size_offs, out, e->a, e->mode);
			}
			break;
		case CONV:
			emit_conv(ctx, e, out, /*unsign=*/false);
			break;
		case CONV_UNSIGNED:
			emit_conv(ctx, e, out, /*unsign=*/true);
			break;
		case STORE:
			emit_store(ctx, e);
			break;
		case LOAD_ADDR:
			emit_load_addr(ctx, e, out);
			break;
		case LEA:
			emit_lea(ctx, e, out);
			break;
		case CMOV:
			emit_cmov_arm(ctx, out, e->a, e->mode, get_cond_jump(ctx));
			break;
		case ALLOC_OBJECT:
		case ALLOC_BOXED:
			emit_small_alloc(ctx, out, (hl_jit_alloc_data*)(int_val)e->value, e->size_offs);
			break;
		case XCHG:
			emit_xchg(ctx, e);
			break;
		case CXCHG:
			emit_cxchg(ctx, e, get_cond_jump(ctx));
			break;
		case PUSH_CONST:
			emit_push_const(ctx, e);
			break;
		case PUSH_ADDR:
			emit_push_addr(ctx, e);
			break;
		case PREFETCH:
			emit_prefetch(ctx, e);
			break;
		case CALL_FUN:
			emit_call_fun(ctx, e);
			break;
		case CALL_PTR:
			emit_call_ptr(ctx, e);
			break;
		case CALL_REG:
			emit_call_reg(ctx, e);
			break;
		case LOAD_FUN:
			emit_load_fun(ctx, out, e->size_offs);
			break;
		case JUMP_TABLE:
			emit_jump_table(ctx, e);
			break;
		case ADDRESS:
			// Rewritten to LEA in the regs phase; should never reach here.
			jit_error("aarch64: ADDRESS reached backend (regs phase should rewrite)");
			break;
		case CATCH:
			// IR marker only (mirrors x86) — no code emitted.
			break;
		default:
			{
				static const char *op_names[] = {
					"LOAD_ADDR", "LOAD_CONST", "LOAD_ARG", "LOAD_FUN", "STORE",
					"LEA", "TEST", "CMP", "JCOND", "JUMP", "JUMP_TABLE",
					"BINOP", "UNOP", "CONV", "CONV_UNSIGNED", "RET",
					"CALL_PTR", "CALL_REG", "CALL_FUN", "MOV", "CMOV",
					"XCHG", "CXCHG", "PUSH_CONST", "PUSH_ADDR", "PUSH", "POP",
					"ALLOC_STACK", "PREFETCH", "DEBUG_BREAK", "BLOCK",
					"ENTER", "STACK_OFFS", "CATCH", "ADDRESS", "NOP"
				};
				static char errbuf[128];
				const char *name = (e->op < (int)(sizeof(op_names)/sizeof(*op_names)))
					? op_names[e->op] : "?";
				snprintf(errbuf, sizeof(errbuf), "aarch64: unhandled IR op %s (%d) at cur_op=%d",
					name, e->op, cur_pos);
				jit_error(errbuf);
			}
			break;
		}

		if( ctx->code.cur > ctx->code.max ) jit_error("aarch64 code buffer overrun");
	}

	// Record end-of-body position before emitting cold OOB stubs so branches targeting
	// the end of the function land before the stubs.
	if( ctx->pos_map ) ctx->pos_map[ctx->cur_op + 1] = ctx->code.cur;

	// Convert any jump-table / PUSH_ADDR target_op_index entries into absolute byte offsets
	// in the output buffer before cold OOB stubs can add direct byte-offset entries.
	for( int i = const_addr_prev; i < int_arr_count(ctx->const_addr); i += 2 ) {
		int target_op = int_arr_get(ctx->const_addr, i + 1);
		int offs = jit->out_pos + ctx->pos_map[target_op];
		ctx->const_addr.values[i + 1] = offs;
	}

	// Emit cold per-(file,line) OOB stubs for inline array/span bounds checks.
	if( int_arr_count(ctx->array_fail_refs) ) {
		hl_function *f = jit->fun;
		hl_code *code = jit->mod ? jit->mod->code : NULL;
		bool has_debug = code != NULL && code->hasdebug && f != NULL && f->debug != NULL;
		int count = int_arr_count(ctx->array_fail_refs);
		for( int i = 0; i < count; i += 2 ) {
			int pos = int_arr_get(ctx->array_fail_refs, i);
			int bc_op = int_arr_get(ctx->array_fail_refs, i + 1);
			int file = -1, line = -1;
			int stub = -1;
			if( has_debug && bc_op >= 0 && bc_op < f->nops && hl_function_position(code, f, bc_op, &file, &line) ) {
				for( int k = 0; k < int_arr_count(ctx->array_fail_stubs); k += 3 ) {
					if( int_arr_get(ctx->array_fail_stubs, k) == file && int_arr_get(ctx->array_fail_stubs, k + 1) == line ) {
						stub = int_arr_get(ctx->array_fail_stubs, k + 2);
						break;
					}
				}
			}
			if( stub < 0 ) {
				byte_reserve(ctx->code, 32);
				ctx->code.cur -= 32;
				stub = byte_count(ctx->code);
				int after_branch = pos + 4;
				int rel = after_branch - stub;
				if( rel >= -(1 << 20) && rel < (1 << 20) ) {
					encode_adr(ctx, (unsigned)rel & 3, ((unsigned)rel >> 2) & 0x7FFFF, LR);
				} else {
					int const_off = reserve_const_segment(ctx, 8, 8);
					*(uint64_t*)byte_addr(ctx->const_table, const_off) = 0;
					int adrp_pos = byte_count(ctx->code);
					encode_adrp(ctx, 0, 0, LR);
					encode_ldr_str_imm(ctx, 3, 0, 1, 0, LR, LR);
					int_arr_add_impl(&ctx->jit->galloc, &ctx->const_refs, jit->out_pos + adrp_pos);
					int_arr_add_impl(&ctx->jit->galloc, &ctx->const_refs, const_off);
					int_arr_add_impl(&ctx->jit->galloc, &ctx->const_addr, const_off);
					int_arr_add_impl(&ctx->jit->galloc, &ctx->const_addr, jit->out_pos + after_branch);
				}
				int b_pos = jit->out_pos + byte_count(ctx->code);
				intptr_t b_delta = (intptr_t)ctx->array_bounds_pos - (intptr_t)b_pos;
				if( jit->relocatable ) int_arr_add_impl(&ctx->jit->galloc, &ctx->near_refs, b_pos);
				encode_branch_uncond(ctx, (int)(b_delta >> 2));
				if( file >= 0 ) {
					int_arr_add_impl(&ctx->jit->galloc, &ctx->array_fail_stubs, file);
					int_arr_add_impl(&ctx->jit->galloc, &ctx->array_fail_stubs, line);
					int_arr_add_impl(&ctx->jit->galloc, &ctx->array_fail_stubs, stub);
				}
			}
			if( !branch_reaches(pos, stub, !ctx->far_branches) )
				return false;
			patch_branch(ctx, pos, stub, !ctx->far_branches);
		}
	}

	// Patch all in-function branches, once every one is known to reach.
	for( int i = 0; i < int_arr_count(ctx->branch_fixups); i += 3 ) {
		int pos = int_arr_get(ctx->branch_fixups, i);
		int target_byte_pos = ctx->pos_map[int_arr_get(ctx->branch_fixups, i + 1)];
		if( !branch_reaches(pos, target_byte_pos, int_arr_get(ctx->branch_fixups, i + 2)) )
			return false;
	}
	for( int i = 0; i < int_arr_count(ctx->branch_fixups); i += 3 ) {
		int pos = int_arr_get(ctx->branch_fixups, i);
		int target_op = int_arr_get(ctx->branch_fixups, i + 1);
		int is_cond = int_arr_get(ctx->branch_fixups, i + 2);
		int target_byte_pos = ctx->pos_map[target_op];
		patch_branch(ctx, pos, target_byte_pos, is_cond);
	}

	// Functions are 4-byte aligned naturally on ARM; flush final buffer including cold OOB stubs.
	ctx->flushed = true;
	jit->code_size = ctx->code.cur;
	jit->code_instrs = ctx->code.values;
	jit->code_pos_map = ctx->pos_map;
	return true;
}

// ============================================================================
// Phase 4: module-level emission.
// ============================================================================

// Helper: finalize a freshly-emitted helper stub (null-access stubs, c2hl,
// hl2c).  Mirrors x86's flush_function: reports the start/size to the unwind
// machinery and rounds the function buffer to 16 bytes.
static void flush_helper( code_ctx *ctx, int start ) {
	hl_jit_define_function(ctx->jit, start, ctx->jit->out_pos + byte_count(ctx->code) - start);
	while( byte_count(ctx->code) & 15 )
		EMIT32(ctx, 0xD503201F); // NOP
	if( byte_count(ctx->code) > ctx->code.max ) jit_error("aarch64 trampoline overrun");
}

// Patch a placeholder branch (B, BL, or B.cond) emitted at byte position `pos`
// to target byte position `target` in the same buffer.  Selects imm26 for
// unconditional and imm19 for conditional based on the opcode bits.
static void patch_helper_branch( code_ctx *ctx, int pos, int target ) {
	int delta = (target - pos) >> 2;
	unsigned int *insn = (unsigned int*)&ctx->code.values[pos];
	unsigned int op = (*insn >> 26) & 0x3F;
	if( op == 0x05 || op == 0x25 ) {
		// B / BL: imm26
		*insn = (*insn & ~0x03FFFFFFu) | ((unsigned)delta & 0x03FFFFFF);
	} else {
		// B.cond: imm19 in bits [23:5]
		*insn = (*insn & ~(0x7FFFFu << 5)) | ((unsigned)(delta & 0x7FFFF) << 5);
	}
}

// Emit a function prologue compatible with the Apple ARM64 + AAPCS64 ABI:
// STP X29, X30, [SP, #-16]! ; MOV X29, SP.
static void emit_helper_prologue( code_ctx *ctx ) {
	encode_ldp_stp(ctx, /*opc=*/2, /*V=*/0, /*mode=*/0x03, /*imm7=*/-2 & 0x7F, LR, SP_REG, FP);
	emit_mov_gpr(ctx, FP, SP_REG, 1);
}

// Emit the standard epilogue used by all helpers/trampolines:
// MOV SP, X29 ; LDP X29, X30, [SP], #16 ; RET.
static void emit_helper_epilogue( code_ctx *ctx ) {
	emit_mov_gpr(ctx, SP_REG, FP, 1);
	encode_ldp_stp(ctx, /*opc=*/2, /*V=*/0, /*mode=*/0x01, /*imm7=*/2, LR, SP_REG, FP);
	encode_branch_reg(ctx, /*RET*/2, LR);
}

// Emit hl_null_access stub: ADRP/LDR the C function pointer and BLR (it never
// returns; we still emit a BRK afterward to mirror x86).
static void emit_null_access_stub( code_ctx *ctx, void *target ) {
	emit_helper_prologue(ctx);
	// This helper is copied into the process-wide support image.  Do not use
	// the per-module constant pool here: its ADRP/LDR would still point into
	// the staging image after the helper is copied.
	load_immediate(ctx, (int64_t)(uintptr_t)target, ARM_TMP1, true);
	encode_branch_reg(ctx, /*BLR*/1, ARM_TMP1);
	EMIT32(ctx, 0xD4200000); // BRK #0
}

static void emit_array_bounds_stub( code_ctx *ctx, void *target ) {
	emit_helper_prologue(ctx);
	load_immediate(ctx, 0, X0, true);
	load_immediate(ctx, 0, X1, false);
	load_immediate(ctx, (int64_t)(uintptr_t)target, ARM_TMP1, true);
	encode_branch_reg(ctx, /*BLR*/1, ARM_TMP1);
	EMIT32(ctx, 0xD4200000); // BRK #0
}

// Emit hl_jit_null_field_access stub.  The caller passes the field hash in W0.
// The C function takes one int argument (the hash), so our trampoline doesn't
// need to marshal — just forward.
static void emit_null_field_stub( code_ctx *ctx, void *target ) {
	emit_helper_prologue(ctx);
	// PUSH_CONST leaves the field hash at the caller's SP. After the helper
	// prologue it is at [FP,#16], matching the x86 stub's [RBP+16] load.
	encode_ldr_str_imm(ctx, 2, 0, 1, 4, FP, X0);
	load_immediate(ctx, (int64_t)(uintptr_t)target, ARM_TMP1, true);
	encode_branch_reg(ctx, /*BLR*/1, ARM_TMP1);
	EMIT32(ctx, 0xD4200000); // BRK #0
}

// Emit the c2hl trampoline.
//
// Called from C with: X0 = JIT-compiled fn ptr, X1 = &vargs (struct{regs[16];
// stack[16]}), X2 = stack-arg count.
//
// The C side (jit.c:callback_c2hl) populates vargs.regs[0..7] with int reg
// args, vargs.regs[8..15] with FP reg args, and vargs.stack[0..N-1] with the
// N stack args. vargs.stack[15] carries the unpadded stack-argument count.
// We:
//   1. Load X0..X7 from [vargs+0..56] and D0..D7 from [vargs+64..120].
//   2. Copy the stack args so the leftmost ends up at SP+0.
//   3. BLR fn ; restore frame ; RET.
//
// X16/X17 hold the fn pointer and vargs through the call (they survive any
// data-load up to BLR; the dynamic linker only clobbers them at the BLR itself,
// at which point we're done with them).
static void emit_c2hl_trampoline( code_ctx *ctx ) {
	emit_helper_prologue(ctx);
	emit_mov_gpr(ctx, ARM_TMP1, X0, 1);  // X16 = fn
	emit_mov_gpr(ctx, ARM_TMP2, X1, 1);  // X17 = vargs
	// callback_c2hl keeps X2 ABI-compatible with the existing x86 helper, but
	// records the actual count in the reserved final stack slot.  This avoids
	// treating an alignment pad as a real argument on AArch64.
	encode_ldr_str_imm(ctx, 3, 0, 1, 248 / 8, ARM_TMP2, X9); // X9 = vargs.stack[15]

	// Load int arg regs from vargs.regs[0..7].
	encode_ldp_stp(ctx, 0x02, 0, 0x02, 0, X1, ARM_TMP2, X0); // LDP X0,X1, [X17, #0]
	encode_ldp_stp(ctx, 0x02, 0, 0x02, 2, X3, ARM_TMP2, X2); // LDP X2,X3, [X17, #16]
	encode_ldp_stp(ctx, 0x02, 0, 0x02, 4, X5, ARM_TMP2, X4); // LDP X4,X5, [X17, #32]
	encode_ldp_stp(ctx, 0x02, 0, 0x02, 6, X7, ARM_TMP2, X6); // LDP X6,X7, [X17, #48]
	// Load FP arg regs from vargs.regs[8..15] (= byte offsets 64..120).
	encode_ldp_stp(ctx, 0x01, 1, 0x02, 8,  (Arm64Reg)1, ARM_TMP2, (Arm64Reg)0);  // LDP D0,D1, [X17, #64]
	encode_ldp_stp(ctx, 0x01, 1, 0x02, 10, (Arm64Reg)3, ARM_TMP2, (Arm64Reg)2);  // LDP D2,D3, [X17, #80]
	encode_ldp_stp(ctx, 0x01, 1, 0x02, 12, (Arm64Reg)5, ARM_TMP2, (Arm64Reg)4);  // LDP D4,D5, [X17, #96]
	encode_ldp_stp(ctx, 0x01, 1, 0x02, 14, (Arm64Reg)7, ARM_TMP2, (Arm64Reg)6);  // LDP D6,D7, [X17, #112]

	// Push stack args. AAPCS64 requires [SP+0] = leftmost stack arg. We walk
	// the C array up while DEST walks up from SP. SP is pre-allocated rounded
	// up to a multiple of 16 (= N*8 + (N&1)*8 bytes).

	// CBZ X9, no_stack — skip everything if no stack args.
	int cbz_skip_pos = byte_count(ctx->code);
	encode_cbz_cbnz(ctx, /*sf=*/1, /*op=*/0, 0, X9);

	// X10 = X9 * 8 (size in bytes; LSL #3 via UBFM).
	emit_bitfield(ctx, /*sf=*/1, /*opc=UBFM*/0x02, /*immr=*/(64 - 3) & 0x3F, /*imms=*/63 - 3, X9, X10);

	// Pad: if X9 is odd, allocate +8 so SP stays 16-aligned.
	// AND X11, X9, #1 ; LSL X11, X11, #3 ; ADD X10, X10, X11.
	encode_logical_imm(ctx, 1, 0x00, 1, 0, 0, X9, X11);  // AND X11, X9, #1 (immr=0,imms=0,N=1 → 1)
	emit_bitfield(ctx, 1, 0x02, (64 - 3) & 0x3F, 63 - 3, X11, X11);
	encode_add_sub_reg(ctx, 1, 0, 0, 0, X11, 0, X10, X10);

	// SUB SP, SP, X10  — must use ADD/SUB (extended register); the shifted-reg
	// form treats register 31 as XZR, not SP, so this would silently NOP out.
	encode_add_sub_ext(ctx, 1, 1, 0, X10, /*UXTX*/3, 0, SP_REG, SP_REG);

	// X12 = &vargs.stack[0] = vargs + 128.
	encode_add_sub_imm(ctx, 1, 0, 0, 0, 128, ARM_TMP2, X12);

	// Destination pointer X13 = SP ([SP+0] = leftmost per AAPCS64).
	emit_mov_gpr(ctx, X13, SP_REG, 1);

	// Counter X14 = X9.
	emit_mov_gpr(ctx, X14, X9, 1);

	// Copy loop: walk SOURCE and DEST up, X14 times.
	//   *X13 = *X12 ; X12 += 8 ; X13 += 8 ; X14--.
	int loop_top = byte_count(ctx->code);
	encode_ldr_str_imm(ctx, 3, 0, 1, 0, X12, X15);                      // LDR X15, [X12, #0]
	encode_ldr_str_imm(ctx, 3, 0, 0, 0, X13, X15);                      // STR X15, [X13, #0]
	encode_add_sub_imm(ctx, 1, 0, 0, 0, 8, X12, X12);                   // ADD X12, X12, #8
	encode_add_sub_imm(ctx, 1, 0, 0, 0, 8, X13, X13);                   // ADD X13, X13, #8
	encode_add_sub_imm(ctx, 1, 1, 1, 0, 1, X14, X14);                   // SUBS X14, X14, #1
	int loop_branch_pos = byte_count(ctx->code);
	encode_branch_cond(ctx, 0, COND_NE);                                 // B.NE loop_top
	patch_helper_branch(ctx, loop_branch_pos, loop_top);

	// Patch the CBZ skip target = end of stack-push block.
	int after_stack = byte_count(ctx->code);
	patch_helper_branch(ctx, cbz_skip_pos, after_stack);
	// --- END STACK PUSH ---

	// BLR fn (X16).
	encode_branch_reg(ctx, /*BLR*/1, ARM_TMP1);

	emit_helper_epilogue(ctx);
}

// Emit the hl2c trampoline.  Called from JIT-compiled HL code; X0 holds the
// closure (vclosure_wrapper*), X1..X7,V0..V7 hold call args.  We:
//   1. Spill X0..X7 and V0..V7 into a 128-byte buffer beneath the saved frame.
//   2. Inspect cl->t->fun->ret->kind to decide between hl_jit_wrapper_ptr
//      (default) and hl_jit_wrapper_d (HF32/HF64 return).
//   3. Call wrapper(closure, &caller_stack_args, &spilled_regs).
static void emit_hl2c_trampoline( code_ctx *ctx ) {
	hl_type_fun *ft = NULL;

	emit_helper_prologue(ctx);
	emit_sp_offs(ctx, -128); // SUB SP, SP, #128

	// Spill X0..X7 → [SP+0..56].  mode 0x12 = signed-offset STORE.
	encode_ldp_stp(ctx, 0x02, 0, 0x12, 0, X1, SP_REG, X0); // STP X0,X1, [SP, #0]
	encode_ldp_stp(ctx, 0x02, 0, 0x12, 2, X3, SP_REG, X2); // STP X2,X3, [SP, #16]
	encode_ldp_stp(ctx, 0x02, 0, 0x12, 4, X5, SP_REG, X4); // STP X4,X5, [SP, #32]
	encode_ldp_stp(ctx, 0x02, 0, 0x12, 6, X7, SP_REG, X6); // STP X6,X7, [SP, #48]
	// Spill V0..V7 → [SP+64..120] (V0 at lowest, matching wrapper expectations).
	encode_ldp_stp(ctx, 0x01, 1, 0x12, 8,  (Arm64Reg)1, SP_REG, (Arm64Reg)0); // STP D0,D1, [SP, #64]
	encode_ldp_stp(ctx, 0x01, 1, 0x12, 10, (Arm64Reg)3, SP_REG, (Arm64Reg)2); // STP D2,D3, [SP, #80]
	encode_ldp_stp(ctx, 0x01, 1, 0x12, 12, (Arm64Reg)5, SP_REG, (Arm64Reg)4); // STP D4,D5, [SP, #96]
	encode_ldp_stp(ctx, 0x01, 1, 0x12, 14, (Arm64Reg)7, SP_REG, (Arm64Reg)6); // STP D6,D7, [SP, #112]

	// Preserve the wrapper closure while the incoming argument registers are
	// reloaded below. X0 is both the closure on entry and the first wrapper
	// argument, so it cannot remain live across the register reload sequence.
	// X8 is otherwise unused by this trampoline and is caller-saved by AAPCS64.
	emit_mov_gpr(ctx, X8, X0, 1);
	// X9 = closure -> type metadata.
	emit_mov_gpr(ctx, X9, X0, 1);
	// X9 = X9->t            ; LDR X9, [X9, #0]
	encode_ldr_str_imm(ctx, 3, 0, 1, 0, X9, X9);
	// X9 = X9->fun          ; LDR X9, [X9, #8]
	encode_ldr_str_imm(ctx, 3, 0, 1, 1, X9, X9);
	// X9 = X9->ret          ; LDR X9, [X9, #offsetof(hl_type_fun, ret)]
	int ret_offset = (int)(int_val)&ft->ret;
	if( (ret_offset & 7) == 0 && (unsigned)ret_offset < 0x8000 )
		encode_ldr_str_imm(ctx, 3, 0, 1, ret_offset / 8, X9, X9);
	else {
		load_immediate(ctx, ret_offset, X10, true);
		encode_ldr_str_reg(ctx, 3, 0, 1, X10, /*option=*/3, /*S=*/0, X9, X9);
	}
	// W9 = W9->kind         ; LDR W9, [X9, #0]
	encode_ldr_str_imm(ctx, 2, 0, 1, 0, X9, X9);

	// Branch on return-type kind.  HF64 / HF32 → wrapper_d; default → wrapper_ptr.
	encode_add_sub_imm(ctx, 0, 1, 1, 0, HF64, X9, XZR);   // CMP W9, #HF64
	int jeq_f64 = byte_count(ctx->code);
	encode_branch_cond(ctx, 0, COND_EQ);
	encode_add_sub_imm(ctx, 0, 1, 1, 0, HF32, X9, XZR);   // CMP W9, #HF32
	int jeq_f32 = byte_count(ctx->code);
	encode_branch_cond(ctx, 0, COND_EQ);

	// Default path: load wrapper_ptr. This trampoline is copied into the
	// process-wide support image, so embed the C target rather than referring
	// to the staging image's constant pool.
	load_immediate(ctx, (int64_t)(uintptr_t)hl_jit_wrapper_ptr, ARM_TMP1, true);
	int jdone_default = byte_count(ctx->code);
	encode_branch_uncond(ctx, 0);

	// Float path.
	int float_path = byte_count(ctx->code);
	patch_helper_branch(ctx, jeq_f64, float_path);
	patch_helper_branch(ctx, jeq_f32, float_path);
	load_immediate(ctx, (int64_t)(uintptr_t)hl_jit_wrapper_d, ARM_TMP1, true);

	int after_select = byte_count(ctx->code);
	patch_helper_branch(ctx, jdone_default, after_select);

	// Set up wrapper args:
	// X0 (closure)  — restore the value saved in X8 before the wrapper call.
	emit_mov_gpr(ctx, X0, X8, 1);
	// X1 = caller stack args = X29 + 16 (skip saved fp+lr).
	encode_add_sub_imm(ctx, 1, 0, 0, 0, 16, FP, X1);
	// X2 = &spilled regs = SP.
	emit_mov_gpr(ctx, X2, SP_REG, 1);

	// Call wrapper.
	encode_branch_reg(ctx, /*BLR*/1, ARM_TMP1);

	emit_helper_epilogue(ctx);
}

// The slow path of every inline allocation: X16 holds the type on entry and the object on return, and every other
// register the allocator may hold a value in is kept (X15 and X17 are private to one op). The saved registers are
// roots: a collection scans them as part of this thread's stack. The frame record keeps the FP chain to the caller.
static void emit_alloc_slow_stub( code_ctx *ctx, void *target ) {
	regs_config *cfg = &ctx->jit->cfg;
	int ngpr = cfg->regs.nscratchs, nfp = cfg->floats.nscratchs;
	int frame = ((ngpr + nfp) * HL_WSIZE + 15) & ~15; // SP stays 16-byte aligned
	emit_helper_prologue(ctx);
	emit_sp_offs(ctx, -frame);
	for( int i = 0; i < ngpr; i++ )
		emit_ld_st(ctx, false, M_PTR, gpr_id(cfg->regs.scratch[i]), SP_REG, i * HL_WSIZE);
	for( int i = 0; i < nfp; i++ )
		emit_ld_st(ctx, false, M_F64, fpr_id(cfg->floats.scratch[i]), SP_REG, (ngpr + i) * HL_WSIZE);
	emit_mov_gpr(ctx, X0, ARM_TMP1, 1);
	load_immediate(ctx, (int64_t)(uintptr_t)target, ARM_TMP1, true);
	encode_branch_reg(ctx, /*BLR*/1, ARM_TMP1);
	emit_mov_gpr(ctx, ARM_TMP1, X0, 1);
	for( int i = 0; i < nfp; i++ )
		emit_ld_st(ctx, true, M_F64, fpr_id(cfg->floats.scratch[i]), SP_REG, (ngpr + i) * HL_WSIZE);
	for( int i = 0; i < ngpr; i++ )
		emit_ld_st(ctx, true, M_PTR, gpr_id(cfg->regs.scratch[i]), SP_REG, i * HL_WSIZE);
	emit_helper_epilogue(ctx);
}

void hl_codegen_init( jit_ctx *jit ) {
	code_ctx *ctx = jit->code;
	byte_reserve(ctx->code, 8192);
	ctx->code.cur -= 8192;

	// hl_null_access stub.
	ctx->null_access_pos = jit->out_pos + byte_count(ctx->code);
	emit_null_access_stub(ctx, (void*)hl_null_access);
	flush_helper(ctx, ctx->null_access_pos);

	// hl_jit_null_field_access stub.
	ctx->null_field_pos = jit->out_pos + byte_count(ctx->code);
	emit_null_field_stub(ctx, (void*)hl_jit_null_field_access);
	flush_helper(ctx, ctx->null_field_pos);

	// hl_array_out_of_bounds stub (reached from per-site cold OOB stubs).
	ctx->array_bounds_pos = jit->out_pos + byte_count(ctx->code);
	emit_array_bounds_stub(ctx, (void*)hl_array_out_of_bounds);
	flush_helper(ctx, ctx->array_bounds_pos);

	// Allocation slow paths (called from each inline allocation site).
	ctx->alloc_slow_pos = jit->out_pos + byte_count(ctx->code);
	emit_alloc_slow_stub(ctx, (void*)hl_jit_alloc_slow);
	flush_helper(ctx, ctx->alloc_slow_pos);
	ctx->box_slow_pos = jit->out_pos + byte_count(ctx->code);
	emit_alloc_slow_stub(ctx, (void*)hl_jit_box_slow);
	flush_helper(ctx, ctx->box_slow_pos);

	// c2hl + hl2c trampolines.
	jit->code_funs.c2hl = jit->out_pos + byte_count(ctx->code);
	emit_c2hl_trampoline(ctx);
	flush_helper(ctx, jit->code_funs.c2hl);

	jit->code_funs.hl2c = jit->out_pos + byte_count(ctx->code);
	emit_hl2c_trampoline(ctx);
	flush_helper(ctx, jit->code_funs.hl2c);

	hl_codegen_flush(jit);
}

// ---------------------------------------------------------------------------
// hl_codegen_flush_consts: patch BL/ADRP/LDR/ADD references against absolute
// positions, then append the constant table to the output stream.
// ---------------------------------------------------------------------------

// Patch ADRP imm21 split (immlo at bits 30:29, immhi at bits 23:5) given a
// target byte address `target_abs` and the address `pc_abs` of the ADRP insn.
// Both are absolute byte offsets within `jit->output` (page-aligned arithmetic
// is preserved when the buffer is later mmap'd to a page-aligned VA).
static void patch_adrp_imm21( unsigned char *out, int pc_abs, int target_abs ) {
	int imm21 = (target_abs >> 12) - (pc_abs >> 12);
	unsigned int *insn = (unsigned int*)(out + pc_abs);
	unsigned int immlo = (unsigned)(imm21 & 0x3);
	unsigned int immhi = (unsigned)((imm21 >> 2) & 0x7FFFF);
	*insn = (*insn & ~((0x3u << 29) | (0x7FFFFu << 5)))
	      | (immlo << 29) | (immhi << 5);
}

// Patch ADD/LDR imm12 (bits 21:10).  `scale` is the instruction's natural
// immediate scale (1 for ADD, 8 for 64-bit LDR, etc.).  Caller guarantees the
// low bits of the target are aligned to `scale`.
static void patch_imm12( unsigned char *out, int pos, int target_lo12, int scale ) {
	unsigned int *insn = (unsigned int*)(out + pos);
	unsigned int imm12 = (unsigned)((target_lo12 / scale) & 0xFFF);
	*insn = (*insn & ~(0xFFFu << 10)) | (imm12 << 10);
}

void hl_codegen_flush_consts( jit_ctx *jit ) {
	code_ctx *ctx = jit->code;

	// Patch cross-function call sites recorded in `funs`.
	for( int i = 0; i < int_arr_count(ctx->funs); i += 3 ) {
		int pos = int_arr_get(ctx->funs, i);
		int fid = int_arr_get(ctx->funs, i + 1);
		int kind = int_arr_get(ctx->funs, i + 2);
		intptr_t target_offs = (intptr_t)jit->mod->functions_ptrs[fid];
		if( kind == 0 ) {
			// BL imm26. AArch64 BL has a ±128 MB direct-call range; if the JIT
			// buffer ever grows beyond that, we'd silently truncate and call
			// the wrong address. Fail fast instead.
			intptr_t delta = target_offs - (intptr_t)pos;
			if( delta < -(intptr_t)(1<<27) || delta >= (intptr_t)(1<<27) )
				jit_error("aarch64 BL target out of imm26 range");
			int imm26 = (int)(delta >> 2);
			unsigned int *insn = (unsigned int*)(jit->output + pos);
			*insn = (*insn & ~0x03FFFFFFu) | ((unsigned)imm26 & 0x03FFFFFF);
		} else {
			// ADRP+ADD pair: pos = ADRP, pos+4 = ADD.
			patch_adrp_imm21(jit->output, pos, (int)target_offs);
			int lo12 = (int)target_offs & 0xFFF;
			patch_imm12(jit->output, pos + 4, lo12, /*scale=*/1);
		}
	}
	int_arr_reset(&ctx->funs);

	// Pad jit->out_pos to an 8-byte boundary so that constants at offset 0
	// (and every multiple of 8) within the table are reachable through LDR's
	// 8-byte-scaled imm12 field with no precision loss.
	while( jit->out_pos & 7 ) {
		if( jit->out_pos < jit->out_max ) jit->output[jit->out_pos] = 0;
		jit->out_pos++;
	}

	// Append the constant table to the output stream.
	jit->code_size = byte_count(ctx->const_table);
	jit->code_instrs = ctx->const_table.values;
	ctx->const_table_pos = jit->out_pos;

	// Patch ADRP+(LDR|ADD) const-pool refs.
	for( int i = 0; i < int_arr_count(ctx->const_refs); i += 2 ) {
		int adrp_pos = int_arr_get(ctx->const_refs, i);
		int coffs = int_arr_get(ctx->const_refs, i + 1);
		int target = ctx->const_table_pos + coffs;
		patch_adrp_imm21(jit->output, adrp_pos, target);
		// Detect whether the second insn is LDR (Xt|Dt|St) or ADD by inspecting
		// the top 10 bits (31:22). LDR (unsigned-imm) encoding is
		// `size 111 V 01 01 imm12 Rn Rt`; the 8-byte-scaled imm12 lives in
		// bits 21:10. ADD-imm leaves the imm12 unscaled.
		// Top10 bits (>>22) of canonical encodings:
		//   LDR Xt (size=11,V=0,opc=01): 0b1111100101 = 0x3E5  (scale=8)
		//   LDR Dt (size=11,V=1,opc=01): 0b1111110101 = 0x3F5  (scale=8)
		//   LDR St (size=10,V=1,opc=01): 0b1011110101 = 0x2F5  (scale=4)
		// ADD-imm always falls into the else.
		unsigned int second = *(unsigned int*)(jit->output + adrp_pos + 4);
		int lo12 = target & 0xFFF;
		switch( (second >> 22) & 0x3FF ) {
		case 0x3E5: // LDR Xt
		case 0x3F5: // LDR Dt
			patch_imm12(jit->output, adrp_pos + 4, lo12, /*scale=*/8);
			break;
		case 0x2F5: // LDR St
			patch_imm12(jit->output, adrp_pos + 4, lo12, /*scale=*/4);
			break;
		default:
			// ADD (imm), unscaled.
			patch_imm12(jit->output, adrp_pos + 4, lo12, /*scale=*/1);
			break;
		}
	}
	int_arr_reset(&ctx->const_refs);

	byte_free(&ctx->const_table);
	value_map_free(&ctx->const_table_lookup);
}

void hl_codegen_final( jit_ctx *jit ) {
	code_ctx *ctx = jit->code;
	// Fill jump-table entries with absolute addresses inside final_code.
	for( int i = 0; i < int_arr_count(ctx->const_addr); i += 2 ) {
		int table_offs = int_arr_get(ctx->const_addr, i);
		int target_offs = int_arr_get(ctx->const_addr, i + 1);
		*(void**)(jit->final_code + ctx->const_table_pos + table_offs) =
			jit->final_code + target_offs;
	}
	int_arr_free(&ctx->const_addr);
}

/* Stable Haxeon patch entry. Existing closures, prototypes, and staged IR
   code point at this entry rather than at a temporary code image. The literal
   contains the address of the module's target slot; the second load follows
   that slot to the current implementation. Keep this sequence within the
   AArch64-specific entry stride declared in hlmodule.h. */
void hl_jit_patch_method( void *old_fun, void **new_fun_table ) {
	unsigned char *code = (unsigned char*)old_fun;
	static const uint32_t ins[] = {
		0x58000070u, /* LDR X16, #12 */
		0xF9400210u, /* LDR X16, [X16] */
		0xD61F0200u, /* BR X16 */
	};
	hl_jit_write_begin_range(code,20);
	memcpy(code,ins,sizeof(ins));
	memcpy(code + sizeof(ins),&new_fun_table,sizeof(new_fun_table));
	hl_jit_write_end_range(code,20);
}
