/* Native intrinsics are exact (library, name, signature) matches, never pointer
 * guesses. Add a table row, a JIT-only tag in jit.h and a branch-free x86-64
 * emitter, then test native parity and mutate that emitter. Other architectures
 * use the native ABI call. Feature-dependent entries must check the host CPU.
 *
 * span_get_i32/f64 read a span element as an inline array read does: a compare against
 * the length whose failing jump goes to the function's shared out-of-range stub, then
 * one scaled load. The other widths stay native calls.
 *
 * min/max stay native: MINSD/MAXSD do not implement Haxe's NaN/signed-zero
 * rules. addChar stays native: it needs allocation branches.
 * __string_char_code_at is inlined as a null/bounds check plus a 16-bit UTF-16 load
 * (returning -1 for null or out-of-range indices).
 */
#ifndef JIT_INTRINSICS_H
#define JIT_INTRINSICS_H

#if defined(__x86_64__) || defined(_M_X64)
typedef enum {
	INTR_SQRT, INTR_ABS, INTR_FLOOR, INTR_CEIL,
	INTR_SPAN_GET, INTR_SPAN_GET_U8, INTR_SPAN_GET_I8, INTR_SPAN_GET_U16, INTR_SPAN_GET_I16,
	INTR_STRING_CHAR_CODE_AT, INTR_STRING_LENGTH
} jit_intrinsic;
typedef struct {
	const char *library;
	const char *name;
	jit_intrinsic intrinsic;
	int nargs;
	emit_mode arguments[2];
	emit_mode result;
	bool sse41;
} jit_intrinsic_entry;

static const jit_intrinsic_entry jit_intrinsics[] = {
	{ "haxeon_runtime", "__math_sqrt", INTR_SQRT, 1, { M_F64 }, M_F64, false },
	{ "haxeon_runtime", "__math_abs", INTR_ABS, 1, { M_F64 }, M_F64, false },
	{ "haxeon_runtime", "__math_floor", INTR_FLOOR, 1, { M_F64 }, M_I32, true },
	{ "haxeon_runtime", "__math_ceil", INTR_CEIL, 1, { M_F64 }, M_I32, true },
	{ "haxeon_runtime", "__string_char_code_at", INTR_STRING_CHAR_CODE_AT, 2, { M_PTR, M_I32 }, M_I32, false },
	{ "haxeon_runtime", "__string_length", INTR_STRING_LENGTH, 1, { M_PTR }, M_I32, false },
	{ "std", "span_get_u8", INTR_SPAN_GET_U8, 2, { M_PTR, M_I32 }, M_I32, false },
	{ "std", "span_get_i8", INTR_SPAN_GET_I8, 2, { M_PTR, M_I32 }, M_I32, false },
	{ "std", "span_get_u16", INTR_SPAN_GET_U16, 2, { M_PTR, M_I32 }, M_I32, false },
	{ "std", "span_get_i16", INTR_SPAN_GET_I16, 2, { M_PTR, M_I32 }, M_I32, false },
	{ "std", "span_get_i32", INTR_SPAN_GET, 2, { M_PTR, M_I32 }, M_I32, false },
	{ "std", "span_get_i64", INTR_SPAN_GET, 2, { M_PTR, M_I32 }, M_PTR, false },
	{ "std", "span_get_f32", INTR_SPAN_GET, 2, { M_PTR, M_I32 }, M_F32, false },
	{ "std", "span_get_f64", INTR_SPAN_GET, 2, { M_PTR, M_I32 }, M_F64, false },
};

bool hl_jit_has_sse41(void);

static const jit_intrinsic_entry *jit_intrinsic_lookup(hl_native *native) {
	if( native->lib == NULL ) return NULL;
	for(unsigned int i = 0; i < sizeof(jit_intrinsics)/sizeof(*jit_intrinsics); i++) {
		const jit_intrinsic_entry *entry = jit_intrinsics + i;
		if( strcmp(native->lib,entry->library) || strcmp(native->name,entry->name) ) continue;
		hl_type_fun *signature = native->t->fun;
		if( signature->nargs != entry->nargs || hl_type_mode(signature->ret) != entry->result ) return NULL;
		for(int a = 0; a < entry->nargs; a++)
			if( hl_type_mode(signature->args[a]) != entry->arguments[a] ) return NULL;
		return entry->sse41 && !hl_jit_has_sse41() ? NULL : entry;
	}
	return NULL;
}
#endif
#endif
