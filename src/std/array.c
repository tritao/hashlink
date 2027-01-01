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
#define HL_GC_WRITE_FAMILY "std/array"
#include <hl.h>
#include <string.h>

static vbyte *hl_array_alloc_storage( hl_type *at, int capacity, void *owner ) {
	int esize = hl_type_size(at);
	/* Keep a type word in the backing allocation so the precise GC can treat
	 * it like a dynamic array block.  The public data pointer skips that word. */
	hl_type **storage = (hl_type**)hl_gc_alloc_gen_owner(&hlt_array_storage,
		sizeof(hl_type*) + (size_t)esize * capacity,
		(hl_is_ptr(at) ? MEM_KIND_DYNAMIC : MEM_KIND_NOPTR) | MEM_ZERO, owner);
	*storage = &hlt_array_storage;
	return (vbyte*)storage;
}

// Keep hl_aptr valid even for zero-length copies. Only this type word is shared, never an element.
// The first reserve replaces it with private storage before any write.
static hl_type *empty_storage = &hlt_array_storage;

HL_PRIM varray *hl_alloc_array( hl_type *at, int size ) {
	int capacity;
	varray *a;
	if( size < 0 ) hl_error_kind(HL_ERROR_INVALID_LENGTH, "Invalid array size");
	// Keep the usual minimum allocation for nonempty arrays. Empty ones may never grow.
	capacity = size > 0 && size < 4 ? 4 : size;
	a = (varray*)hl_gc_alloc_gen(&hlt_array, sizeof(varray), MEM_KIND_DYNAMIC | MEM_ZERO);
	a->t = &hlt_array;
	a->at = at;
	a->size = size;
	a->capacity = capacity;
	hl_gc_store_ref(&a->data, capacity == 0 ? (vbyte*)&empty_storage :
		hl_array_alloc_storage(at, capacity, at->gc_owner), &hlt_bytes);
	return a;
}

HL_PRIM void hl_array_reserve( varray *a, int capacity ) {
	if( capacity <= a->capacity ) return;
	int next = a->capacity < 4 ? 4 : a->capacity;
	while( next < capacity ) {
		int grown = next + next / 2;
		if( grown <= next ) {
			next = capacity;
			break;
		}
		next = grown;
	}
	// The storage goes where the array is.
	vbyte *old = a->data;
	vbyte *data = hl_array_alloc_storage(a->at, next, hl_gc_owner_of(a));
	int stride = hl_type_size(a->at);
	if( a->size > 0 )
		hl_gc_copy_values(data + HL_WSIZE, a->data + HL_WSIZE, (size_t)a->size * stride,a->at);
	hl_gc_store_ref(&a->data,data,&hlt_bytes);
	a->capacity = next;
	// Only the empty type word is shared. Return private storage immediately.
	if( old != (vbyte*)&empty_storage ) hl_gc_free_block(old);
}

HL_PRIM void hl_array_check( varray *a, int index ) {
	if( index < 0 || index >= a->size )
		hl_error_kind(HL_ERROR_INDEX_OUT_OF_BOUNDS, "Array index out of bounds");
}

// Always raises. DEFINE_PRIM_NORETURN declares this callee property to the JIT,
// including calls from external HDLLs; it does not depend on a call-site bounds test.
HL_PRIM void hl_array_out_of_bounds( varray *a, int index ) {
	hl_error_kind(HL_ERROR_INDEX_OUT_OF_BOUNDS, "Array index out of bounds");
}

// Element `index` of a span (hl.h vspan), raising as an array read does when it is out of range. The x86-64 JIT reads
// 32-bit and double elements inline (OSpanGet in jit_emit.c); the other widths, and other architectures, call these.
static void span_check( vspan *s, int index ) {
	if( (unsigned)index >= (unsigned)s->length ) hl_array_out_of_bounds(NULL, index);
}
HL_PRIM int hl_span_get_i8( vspan *s, int index ) { span_check(s, index); return ((signed char*)s->base)[index]; }
HL_PRIM int hl_span_get_u8( vspan *s, int index ) { span_check(s, index); return ((unsigned char*)s->base)[index]; }
HL_PRIM int hl_span_get_i16( vspan *s, int index ) { span_check(s, index); return ((short*)s->base)[index]; }
HL_PRIM int hl_span_get_u16( vspan *s, int index ) { span_check(s, index); return ((unsigned short*)s->base)[index]; }
HL_PRIM int hl_span_get_i32( vspan *s, int index ) { span_check(s, index); return ((int*)s->base)[index]; }
HL_PRIM int64 hl_span_get_i64( vspan *s, int index ) { span_check(s, index); return ((int64*)s->base)[index]; }
HL_PRIM float hl_span_get_f32( vspan *s, int index ) { span_check(s, index); return ((float*)s->base)[index]; }
HL_PRIM double hl_span_get_f64( vspan *s, int index ) { span_check(s, index); return ((double*)s->base)[index]; }

HL_PRIM void hl_array_ensure( varray *a, int index ) {
	if( index < 0 ) hl_error_kind(HL_ERROR_INDEX_OUT_OF_BOUNDS, "Array index out of bounds");
	if( index < a->size ) return;
	hl_array_reserve(a, index + 1);
	a->size = index + 1;
}

HL_PRIM void hl_array_blit( varray *dst, int dpos, varray *src, int spos, int len ) {
	int size = hl_type_size(dst->at);
	hl_gc_move_values( hl_aptr(dst,vbyte) + dpos * size, hl_aptr(src,vbyte) + spos * size, len * size,dst->at);
}

HL_PRIM hl_type *hl_array_type( varray *a ) {
	return a->at;
}

HL_PRIM vbyte *hl_array_bytes( varray *a ) {
	return hl_aptr(a,vbyte);
}

DEFINE_PRIM(_ARR,alloc_array,_TYPE _I32);
DEFINE_PRIM(_VOID,array_check,_ARR _I32);
DEFINE_PRIM(_VOID,array_ensure,_ARR _I32);
DEFINE_PRIM_NORETURN(_VOID,array_out_of_bounds,_ARR _I32);
DEFINE_PRIM(_I32,span_get_i8,_BYTES _I32);
DEFINE_PRIM(_I32,span_get_u8,_BYTES _I32);
DEFINE_PRIM(_I32,span_get_i16,_BYTES _I32);
DEFINE_PRIM(_I32,span_get_u16,_BYTES _I32);
DEFINE_PRIM(_I32,span_get_i32,_BYTES _I32);
DEFINE_PRIM(_I64,span_get_i64,_BYTES _I32);
DEFINE_PRIM(_F32,span_get_f32,_BYTES _I32);
DEFINE_PRIM(_F64,span_get_f64,_BYTES _I32);
DEFINE_PRIM(_VOID,array_blit,_ARR _I32 _ARR _I32 _I32);
DEFINE_PRIM(_TYPE,array_type,_ARR);
DEFINE_PRIM(_BYTES,array_bytes,_ARR);

HL_PRIM void *hl_alloc_carray( hl_type *at, int size ) {
	if( at->kind != HOBJ && at->kind != HSTRUCT )
		hl_error("Invalid array type");
	if( size < 0 )
		hl_error_kind(HL_ERROR_INVALID_LENGTH, "Invalid array size");

	hl_runtime_obj *rt = at->obj->rt;
	if( rt == NULL || rt->methods == NULL ) rt = hl_get_obj_proto(at);
	char *arr = hl_gc_alloc_gen(at, size * rt->size, (rt->hasPtr ? MEM_KIND_RAW : MEM_KIND_NOPTR) | MEM_ZERO);
	if( at->kind == HOBJ || rt->nbindings ) {
		int i,k;
		for(k=0;k<size;k++) {
			char *o = arr + rt->size * k;
			if( at->kind == HOBJ )
				((vobj*)o)->t = at;
			for(i=0;i<rt->nbindings;i++) {
				hl_runtime_binding *b = rt->bindings + i;
				hl_gc_store_ref(o + rt->fields_indexes[b->fid],b->closure ? hl_alloc_closure_ptr(b->closure,b->ptr,o) : b->ptr,hl_obj_field_fetch(at,b->fid)->t);
			}
		}
	}
	return arr;
}

HL_PRIM void hl_carray_blit( void *dst, hl_type *at, int dpos, void *src, int spos, int len ) {
	if( at->kind != HOBJ && at->kind != HSTRUCT )
		hl_error("Invalid array type");
	if( dpos < 0 || spos < 0 || len < 0 )
		hl_error_kind(HL_ERROR_INVALID_LENGTH, "Invalid array pos or length");
	hl_runtime_obj *rt = at->obj->rt;
	if( rt == NULL || rt->methods == NULL ) rt = hl_get_obj_proto(at);
	int size = rt->size;
	hl_gc_move_packed( (vbyte*)dst + dpos * size, (vbyte*)src + spos * size, len * size,at);
}

#define _CARRAY _ABSTRACT(hl_carray)
DEFINE_PRIM(_CARRAY,alloc_carray,_TYPE _I32);
DEFINE_PRIM(_VOID,carray_blit,_CARRAY _TYPE _I32 _CARRAY _I32 _I32);
