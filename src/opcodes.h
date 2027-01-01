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

#ifndef OP_BEGIN
#	define		OP_BEGIN	typedef enum {
#	define		OP_END		} hl_op;
#endif

#define X 0			// unused
#define R 1			// register (written if first arg)
#define R_NW 2		// register but not written
#define C 3			// constant
#define G 4			// global table index
#define J 6			// jump index
#define AR 5		// constant number of arguments
#define VAR_ARGS -1 // represents the variable constant

#ifndef OP
#	define OP(o,_a,_b,_c) o,
#endif

OP_BEGIN
	OP(OMov,R,R,X)
	OP(OInt,R,G,X)
	OP(OFloat,R,G,X)
	OP(OBool,R,C,X)
	OP(OBytes,R,G,X)
	OP(OString,R,G,X)
	OP(ONull,R,X,X)

	OP(OAdd,R,R,R)
	OP(OSub,R,R,R)
	OP(OMul,R,R,R)
	OP(OSDiv,R,R,R)
	OP(OUDiv,R,R,R)
	OP(OSMod,R,R,R)
	OP(OUMod,R,R,R)
	OP(OShl,R,R,R)
	OP(OSShr,R,R,R)
	OP(OUShr,R,R,R)
	OP(OAnd,R,R,R)
	OP(OOr,R,R,R)
	OP(OXor,R,R,R)

	OP(ONeg,R,R,X)
	OP(ONot,R,R,X)

	OP(OIncr,R,X,X)
	OP(ODecr,R,X,X)

	OP(OCall0,R,C,X)
	OP(OCall1,R,C,R)
	OP(OCall2,R,AR,4)
	OP(OCall3,R,AR,5)
	OP(OCall4,R,AR,6)
	OP(OCallN,R,AR,VAR_ARGS)
	OP(OCallMethod,R,AR,VAR_ARGS)
	OP(OCallThis,R,AR,VAR_ARGS)
	OP(OCallClosure,R,AR,VAR_ARGS)

	OP(OStaticClosure,R,G,X)
	OP(OInstanceClosure,R,C,R)
	OP(OVirtualClosure,R,R,G)

	OP(OGetGlobal,R,G,X)
	OP(OSetGlobal,G,R,X)
	OP(OField,R,R,G)
	OP(OSetField,R_NW,G,R)
	OP(OGetThis,R,G,X)
	OP(OSetThis,G,R,X)
	OP(ODynGet,R,R,C)
	OP(ODynSet,R_NW,C,R)

	OP(OJTrue,R_NW,J,X)
	OP(OJFalse,R_NW,J,X)
	OP(OJNull,R_NW,J,X)
	OP(OJNotNull,R_NW,J,X)
	OP(OJSLt,R_NW,R,J)
	OP(OJSGte,R_NW,R,J)
	OP(OJSGt,R_NW,R,J)
	OP(OJSLte,R_NW,R,J)
	OP(OJULt,R_NW,R,J)
	OP(OJUGte,R_NW,R,J)
	OP(OJNotLt,R_NW,R,J)
	OP(OJNotGte,R_NW,R,J)
	OP(OJEq,R_NW,R,J)
	OP(OJNotEq,R_NW,R,J)
	OP(OJAlways,J,X,X)

	OP(OToDyn,R,R,X)
	OP(OToSFloat,R,R,X)
	OP(OToUFloat,R,R,X)
	OP(OToInt,R,R,X)
	OP(OSafeCast,R,R,X)
	OP(OUnsafeCast,R,R,X)
	OP(OToVirtual,R,R,X)

	OP(OLabel,X,X,X)
	OP(ORet,R_NW,X,X)
	OP(OThrow,R_NW,X,X)
	OP(ORethrow,R_NW,X,X)
	OP(OSwitch,R_NW,AR,VAR_ARGS)
	OP(ONullCheck,R_NW,X,X)
	OP(OTrap,R_NW,J,X)
	OP(OEndTrap,R,X,X)

	OP(OGetI8,R,R,R)
	OP(OGetI16,R,R,R)
	OP(OGetMem,R,R,R)
	OP(OGetArray,R,R,R)
	OP(OSetI8,R,R,R)
	OP(OSetI16,R,R,R)
	OP(OSetMem,R,R,R)
	OP(OSetArray,R,R,R)

	OP(ONew,R,X,X)
	OP(OArraySize,R,R,X)
	OP(OType,R,G,X)
	OP(OGetType,R,R,X)
	OP(OGetTID,R,R,X)

	OP(ORef,R,R,X)
	OP(OUnref,R,R,X)
	OP(OSetref,R_NW,R,X)

	OP(OMakeEnum,R,AR,VAR_ARGS)
	OP(OEnumAlloc,R,R,X)
	OP(OEnumIndex,R,R,X)
	OP(OEnumField,R,AR,4)
	OP(OSetEnumField,R_NW,R,C)

	OP(OAssert,X,X,X)
	OP(ORefData,R,R,X)
	OP(ORefOffset,R,R,C)
	OP(ONop,X,X,X)
	OP(OPrefetch,R_NW,C,C)
	OP(OAsm,C,C,C)
	OP(OCatch,J,X,X)
	OP(OCleanupTrap,R_NW,J,X)
	OP(OEndCleanupTrap,R,X,X)
	// p1 = an area of p2 bytes in the function's own frame, as bytes. Each op has its own area, the same each time it runs, live
	// until the function returns: a call's results come back through one. The stack is scanned conservatively, so it may hold
	// references, which OSetMem and OGetMem store and load.
	OP(OStackArea,R,C,X)
	// A field of a Haxeon structure value: in place when the object is exactly the record type extra[0], as its field
	// extra[1]; any other object, null included, through the function p3 called with the object and the field's name,
	// the global extra[2] (and for a set, the value). Get: p1 dst, p2 object; set: p1 object, p2 value.
	OP(OStructGet,R,AR,6)
	OP(OStructSet,R_NW,AR,6)
	// Unchecked array element read/write: same operand layout as OGetArray/OSetArray, skipping bounds check.
	OP(OGetArrayUnchecked,R,R,R)
	OP(OSetArrayUnchecked,R_NW,R,R)
	// Conditional value select: p1 = cond ? p3 : extra (p2 = cond).
	OP(OSelect,R,AR,4)
	// Unary float op: p1 = op(p2), p3 = 0 Sqrt, 1 Abs, 2 Floor, 3 Ceil, 4 Trunc, 5 Nearest.
	OP(OFloatUnary,R,R,C)
	// Checked span element load: p1 = span[idx], p2 = span, p3 = idx, extra = kind (0 elem, 1 u8, 2 i8, 3 u16, 4 i16).
	OP(OSpanGet,R,AR,4)
	// Bit-level reinterpretation: p1 = bitcast(p2), supporting F64 <-> I64 and F32 <-> I32.
	OP(OBitCast,R,R,X)
	// Typed array allocation: p1 = hl_alloc_array(&code->types[p2], p3).
	OP(OAllocArray,R,G,R)
	// --
	OP(OLast,X,X,X)
OP_END

#undef OP_BEGIN
#undef OP_END
#undef OP

#undef X
#undef R
#undef R_NW
#undef C
#undef G
#undef J
#undef AR
#undef VAR_ARGS
