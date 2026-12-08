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
#define HL_GC_WRITE_FAMILY "std/fun"
#include <hl.h>
#include "hlsystem.h"

static void fun_var_args() {
	hl_error("Variable fun args was not cast to typed function");
}

HL_PRIM vclosure *hl_alloc_closure_void( hl_type *t, void *fvalue ) {
	vclosure *c = (vclosure*)hl_gc_alloc_gen_owner(&hlt_bytes,sizeof(vclosure),MEM_KIND_NOPTR,t->gc_owner);
	c->t = t;
	c->fun = fvalue;
	c->hasValue = 0;
	c->value = NULL;
	return c;
}

static hl_type *hl_get_closure_type( hl_type *t ) {
	hl_type_fun *ft = t->fun;
	if( ft->closure_type.kind != HFUN ) {
		if( ft->nargs == 0 ) hl_fatal("assert");
		ft->closure_type.kind = HFUN;
		ft->closure_type.p = &ft->closure;
		ft->closure.nargs = ft->nargs - 1;
		ft->closure.args = ft->closure.nargs ? ft->args + 1 : NULL;
		ft->closure.ret = ft->ret;
		ft->closure.parent = t;
	}
	return (hl_type*)&ft->closure_type;
}

HL_PRIM vclosure *hl_alloc_closure_ptr( hl_type *fullt, void *fvalue, void *v ) {
	hl_type *t = hl_get_closure_type(fullt);
	vclosure *c = (vclosure*)hl_gc_alloc_gen_owner(t,sizeof(vclosure) + sizeof(void*) * hl_setup.closure_stack_capture,MEM_KIND_DYNAMIC,fullt->gc_owner);
	c->t = t;
	c->fun = fvalue;
	c->hasValue = 1;
#	ifdef HL_64
	int stack = 0;
	if( hl_setup.closure_stack_capture ) stack = hl_setup.capture_stack((void**)(c + 1), hl_setup.closure_stack_capture);
	c->stackCount = stack;
#	endif
	// Varargs wrappers capture a closure without a declared argument layout.
	hl_gc_store_ref(&c->value,v,fullt->fun->nargs > 0 ? fullt->fun->args[0] : &hlt_dyn);
	return c;
}

HL_PRIM vdynamic *hl_no_closure( vdynamic *c ) {
	vclosure *cl = (vclosure*)c;
	if( !cl->hasValue ) return c;
	if( cl->hasValue == 2 )
		return hl_no_closure((vdynamic*)((vclosure_wrapper*)c)->wrappedFun);
	return (vdynamic*)hl_alloc_closure_void(cl->t->fun->parent,cl->fun);
}

HL_PRIM vdynamic *hl_make_closure( vdynamic *c, vdynamic *v ) {
	vclosure *cl = (vclosure*)c;
	hl_type *t = cl->hasValue ? cl->t->fun->parent : cl->t;
	if( cl->hasValue == 2 )
		return hl_make_closure((vdynamic*)((vclosure_wrapper*)c)->wrappedFun, v);
	if( t->fun->nargs == 0 || !v || !hl_safe_cast(v->t,t->fun->args[0]) )
		return NULL;
	return (vdynamic*)hl_alloc_closure_ptr( t, cl->fun, v );
}

HL_PRIM vdynamic* hl_get_closure_value( vdynamic *c ) {
	vclosure *cl = (vclosure*)c;
	if( !cl->hasValue )
		return NULL;
	if( cl->hasValue == 2 )
		return hl_get_closure_value((vdynamic*)((vclosure_wrapper*)c)->wrappedFun);
	if( cl->fun == fun_var_args )
		return NULL;
	return hl_make_dyn(&cl->value, cl->t->fun->parent->fun->args[0]);
}

HL_PRIM bool hl_fun_compare( vdynamic *a, vdynamic *b ) {
	vclosure *ca, *cb;
	if( a == b )
		return true;
	if( !a || !b )
		return false;
	if( a->t->kind != b->t->kind || a->t->kind != HFUN )
		return false;
	ca = (vclosure*)a;
	cb = (vclosure*)b;
	if( ca->fun != cb->fun )
		return false;
	if( ca->hasValue && ca->value != cb->value )
		return false;
	return true;
}


// ------------ DYNAMIC CALLS

// The most arguments a dynamic call passes: the JIT's limit (MAX_ARGS in jit.h), which its static call checks too.
#define HL_MAX_ARGS 16

HL_PRIM vdynamic* hl_call_method( vdynamic *c, varray *args ) {
	vclosure *cl = (vclosure*)c;
	vdynamic **vargs = hl_aptr(args,vdynamic*);
	void *pargs[HL_MAX_ARGS];
	void *ret;
	union { double d; int i; float f; int64 i64; } tmp[HL_MAX_ARGS];
	hl_type *tret;
	vdynamic *dret;
	vdynamic out;
	int i;
	if( args->size > HL_MAX_ARGS )
		hl_error("Too many arguments");
	if( cl->hasValue ) {
		if( cl->hasValue == 2 ) {
			cl = ((vclosure_wrapper*)cl)->wrappedFun;
		}
		if( cl->fun == fun_var_args ) {
			cl = (vclosure*)cl->value;
			return cl->hasValue ? ((vdynamic* (*)(vdynamic*, varray*))cl->fun)(cl->value, args) : ((vdynamic* (*)(varray*))cl->fun)(args);
		}
		hl_error("Can't call closure with value");
	}
	if( args->size < cl->t->fun->nargs )
		hl_error("Missing arguments : %d expected but %d passed",cl->t->fun->nargs, args->size);
	for(i=0;i<cl->t->fun->nargs;i++) {
		vdynamic *v = vargs[i];
		hl_type *t = cl->t->fun->args[i];
		void *p;
		if( v == NULL ) {
			if( hl_is_ptr(t) )
				p = NULL;
			else {
				tmp[i].d = 0;
				p = &tmp[i].d;
			}
		} else switch( t->kind ) {
		case HBOOL:
		case HUI8:
		case HUI16:
		case HENUMTAG:
		case HI32:
			tmp[i].i = hl_dyn_casti(vargs + i, &hlt_dyn,t);
			p = &tmp[i].i;
			break;
		case HI64:
		case HGUID:
			tmp[i].i64 = hl_dyn_casti64(vargs + i, &hlt_dyn);
			p = &tmp[i].i64;
			break;
		case HF32:
			tmp[i].f = hl_dyn_castf(vargs + i, &hlt_dyn);
			p = &tmp[i].f;
			break;
		case HF64:
			tmp[i].d = hl_dyn_castd(vargs + i, &hlt_dyn);
			p = &tmp[i].d;
			break;
		default:
			p = hl_dyn_castp(vargs + i,&hlt_dyn,t);
			break;
		}
		pargs[i] = p;
	}
	ret = hl_setup.static_call(hl_setup.static_call_ref ? &cl->fun : cl->fun,cl->t,pargs,&out);
	tret = cl->t->fun->ret;
	if( !hl_is_ptr(tret) ) {
		switch( tret->kind ) {
		case HVOID:
			return NULL;
		case HENUMTAG:
			return (vdynamic*)hl_enum_tag_box(tret,out.v.i);
		case HBOOL:
			return hl_alloc_dynbool(out.v.b);
		default:
			// hl_make_dyn boxes a flavored result as the value its bits hold.
			return hl_make_dyn(&out.v,tret);
		}
	}
	if( ret == NULL || hl_is_dynamic(tret) )
		return (vdynamic*)ret;
	dret = hl_alloc_dynamic(tret);
	hl_gc_store_ref(&dret->v.ptr,ret,tret);
	return dret;
}

HL_PRIM vdynamic *hl_dyn_call( vclosure *c, vdynamic **args, int nargs ) {
	struct {
		varray a;
		vdynamic *args[HL_MAX_ARGS+1];
	} tmp;
	vclosure ctmp;
	int i = 0;
	if( nargs > HL_MAX_ARGS ) hl_error("Too many arguments");
	// A closure of variable arguments gets the arguments' array itself, to keep or grow: one of the collector's, not this
	// frame's.
	vclosure *target = c->hasValue == 2 ? ((vclosure_wrapper*)c)->wrappedFun : c;
	if( target->hasValue && target->fun == fun_var_args ) {
		varray *a = hl_alloc_array(&hlt_dyn,nargs);
		for(i=0;i<nargs;i++)
			hl_gc_store_ref(&hl_aptr(a,vdynamic*)[i],args[i],&hlt_dyn);
		return hl_call_method((vdynamic*)c,a);
	}
	tmp.a.t = &hlt_array;
	tmp.a.at = &hlt_dyn;
	tmp.a.size = nargs;
	tmp.a.capacity = nargs;
	tmp.a.data = (vbyte*)&tmp.a.data;
	if( c->hasValue && c->t->fun->nargs >= 0 && c->t->fun->parent != NULL ) {
		ctmp.t = c->t->fun->parent;
		ctmp.hasValue = 0;
		ctmp.fun = c->fun;
		hl_type *receiver_type = ctmp.t->fun->args[0];
		if( receiver_type->kind == HSTRUCT && c->value != NULL ) {
			vdynamic *receiver = hl_alloc_dynamic(receiver_type);
			hl_gc_store_ref(&receiver->v.ptr,c->value,receiver_type);
			tmp.args[0] = receiver;
		} else
			tmp.args[0] = hl_make_dyn(&c->value,receiver_type);
		tmp.a.size++;
		for(i=0;i<nargs;i++)
			tmp.args[i+1] = args[i];
		c = &ctmp;
	} else {
		for(i=0;i<nargs;i++)
			tmp.args[i] = args[i];
	}
	return hl_call_method((vdynamic*)c,&tmp.a);
}

HL_PRIM void *hl_wrapper_call( void *_c, void **args, vdynamic *ret ) {
	vclosure_wrapper *c = (vclosure_wrapper*)_c;
	hl_type_fun *tfun = c->cl.t->fun;
	union { double d; int i; float f; int64 i64; } tmp[HL_MAX_ARGS];
	void *vargs[HL_MAX_ARGS+1];
	vdynamic out;
	vclosure *w = c->wrappedFun;
	int i;
	int p = 0;
	void *pret, *aret;
	if( ret == NULL )
		ret = &out;
	// The arguments go through tmp and vargs, which hold HL_MAX_ARGS (and the closure's value).
	if( tfun->nargs > HL_MAX_ARGS || (w->fun != fun_var_args && w->t->fun->nargs > HL_MAX_ARGS) )
		hl_error("Too many arguments for wrapped call");
	if( w->fun == fun_var_args ) {
		varray *a;
		w = (vclosure*)w->value; // the real callback
		a = hl_alloc_array(&hlt_dyn,tfun->nargs);
		for(i=0;i<tfun->nargs;i++) {
			hl_type *t = tfun->args[i];
			void *v = hl_is_ptr(t) ? args + i : args[i];
			vdynamic *value = hl_make_dyn(v,t); // can collect: the store needs the barrier
			hl_gc_store_ref(&hl_aptr(a,void*)[i],value,&hlt_dyn);
		}
		if( w->hasValue )
			vargs[p++] = (vdynamic*)w->value;
		vargs[p++] = (vdynamic*)a;
	} else {
		if( w->hasValue )
			vargs[p++] = (vdynamic*)w->value;
		for(i=0;i<w->t->fun->nargs;i++) {
			hl_type *t = tfun->args[i];
			hl_type *to = w->t->fun->args[i];
			void *v = hl_is_ptr(t) ? args + i : args[i];
			switch( to->kind ) {
			case HUI8:
			case HUI16:
			case HENUMTAG:
			case HI32:
			case HBOOL:
				tmp[i].i = hl_dyn_casti(v,t,to);
				v = &tmp[i].i;
				break;
			case HI64:
			case HGUID:
				tmp[i].i64 = hl_dyn_casti64(v,t);
				v = &tmp[i].i64;
				break;
			case HF32:
				tmp[i].f = hl_dyn_castf(v,t);
				v = &tmp[i].f;
				break;
			case HF64:
				tmp[i].d = hl_dyn_castd(v,t);
				v = &tmp[i].d;
				break;
			default:
				v = hl_dyn_castp(v,t,to);
				break;
			}
			vargs[p++] = v;
		}
	}
	pret = hl_setup.static_call(hl_setup.static_call_ref ? &w->fun : w->fun,w->hasValue ? w->t->fun->parent : w->t,vargs,ret);
	aret = hl_is_ptr(w->t->fun->ret) ? &pret : pret;
	if( aret == NULL ) aret = &pret;
	switch( tfun->ret->kind ) {
	case HVOID:
		return NULL;
	case HUI8:
	case HUI16:
	case HENUMTAG:
	case HI32:
	case HBOOL:
		ret->v.i = hl_dyn_casti(aret,w->t->fun->ret,tfun->ret);
		break;
	case HI64:
	case HGUID:
		ret->v.i64 = hl_dyn_casti64(aret,w->t->fun->ret);
		break;
	case HF32:
		ret->v.f = hl_dyn_castf(aret,w->t->fun->ret);
		break;
	case HF64:
		ret->v.d = hl_dyn_castd(aret,w->t->fun->ret);
		break;
	default:
		pret = hl_dyn_castp(aret,w->t->fun->ret,tfun->ret);
		if( tfun->ret->kind == HSTRUCT && pret != NULL ) {
			void *copy = hl_alloc_obj(tfun->ret);
			hl_gc_copy_packed(copy,pret,hl_get_obj_rt(tfun->ret)->size,tfun->ret);
			pret = copy;
		}
		break;
	}
	return pret;
}

HL_PRIM void *hl_dyn_call_obj( vdynamic *o, hl_type *ft, int hfield, void **args, vdynamic *ret ) {
	switch( o->t->kind ) {
	case HDYNOBJ:
		{
			vdynobj *d = (vdynobj*)o;
			hl_field_lookup *l = hl_lookup_find(d->lookup,d->nfields, hfield);
			if( l != NULL && l->t->kind != HFUN )
				hl_error("Field %s is of type %s and cannot be called", hl_field_name(hfield), hl_type_str(l->t));
			vclosure *tmp = (vclosure*)d->values[l->field_index&HL_DYNOBJ_INDEX_MASK];
			if( tmp ) {
				vclosure_wrapper w;
				w.cl.t = ft;
				w.cl.fun = hl_setup.get_wrapper(ft);
				w.cl.hasValue = 2;
#				ifdef HL_64
				w.cl.stackCount = 0;
#				endif
				w.cl.value = &w;
				w.wrappedFun = tmp;
				return hl_wrapper_call(&w,args,ret);
			}
			hl_error("%s has no method %s",hl_type_str(o->t),hl_field_name(hfield));
		}
		break;
	case HOBJ:
		{
			hl_runtime_obj *rt = o->t->obj->rt;
			while( true ) {
				hl_field_lookup *l = hl_lookup_find(rt->lookup,rt->nlookup, hfield);
				if( l != NULL && l->t->kind != HFUN )
					hl_error("Field %s is of type %s and cannot be called", hl_field_name(hfield), hl_type_str(l->t));
				if( l != NULL ) {
					vclosure_wrapper w;
					vclosure tmp;
					w.cl.t = ft;
					w.cl.fun = hl_setup.get_wrapper(ft);
					w.cl.hasValue = 2;
#					ifdef HL_64
					w.cl.stackCount = 0;
#					endif
					w.cl.value = &w;
					if( l->field_index < 0 ) {
						tmp.t = hl_get_closure_type(l->t);
						tmp.fun = o->t->obj->rt->methods[-l->field_index-1];
						tmp.hasValue = 1;
#						ifdef HL_64
						tmp.stackCount = 0;
#						endif
						tmp.value = o;
						w.wrappedFun = &tmp;
					} else {
						vclosure *tmp = *(vclosure**)((char*)o + l->field_index);
						if( !tmp ) break;
						w.wrappedFun = tmp;
					}
					return hl_wrapper_call(&w,args,ret);
				}
				rt = rt->parent;
				if( rt == NULL ) break;
			}
			hl_error("%s has no method %s",o->t->obj->name,hl_field_name(hfield));
		}
		break;
	default:
		hl_error("Invalid field access");
		break;
	}
	return NULL;
}


HL_PRIM vclosure *hl_make_fun_wrapper( vclosure *v, hl_type *to ) {
	vclosure_wrapper *c;
	void *wrap = hl_setup.get_wrapper(to);
	if( wrap == NULL ) return NULL;
	if( v->fun != fun_var_args && v->t->fun->nargs != to->fun->nargs )
		return NULL;
	c = (vclosure_wrapper*)hl_gc_alloc(to, sizeof(vclosure_wrapper));
	c->cl.t = to;
	c->cl.fun = wrap;
	c->cl.hasValue = 2;
#	ifdef HL_64
	c->cl.stackCount = 0;
#	endif
	hl_gc_store_ref(&c->cl.value,c,&hlt_dyn);
	hl_gc_store_ref(&c->wrappedFun,v,v->t);
	return (vclosure*)c;
}

static hl_type hlt_var_args = { HFUN };
static hl_type_fun hlt_var_fun = { NULL, &hlt_void, -1, &hlt_var_args, { HFUN, NULL }, { NULL, &hlt_void, -1, &hlt_var_args} };

HL_PRIM vdynamic *hl_make_var_args( vclosure *c ) {
	hlt_var_args.fun = &hlt_var_fun;
	hlt_var_fun.closure_type.p = &hlt_var_fun;
	return (vdynamic*)hl_alloc_closure_ptr(&hlt_var_args,fun_var_args,c);
}

HL_PRIM void hl_prim_not_loaded() {
	hl_error("Primitive or library is missing");
}

HL_PRIM bool hl_is_prim_loaded( vdynamic *f ) {
	return f && f->t->kind == HFUN && ((vclosure*)f)->fun != hl_prim_not_loaded;
}

DEFINE_PRIM(_DYN, no_closure, _DYN);
DEFINE_PRIM(_DYN, make_closure, _DYN _DYN);
DEFINE_PRIM(_DYN, get_closure_value, _DYN);
DEFINE_PRIM(_BOOL, fun_compare, _DYN _DYN);
DEFINE_PRIM(_DYN, make_var_args, _FUN(_DYN,_ARR));
DEFINE_PRIM(_DYN HL_CALLB, call_method, _DYN _ARR);
DEFINE_PRIM(_BOOL, is_prim_loaded, _DYN);

#if defined(HL_WIN_DESKTOP) || defined(HL_XBS)
#include <malloc.h>

HL_NO_RETURN( void hl_throw_stack_overflow( void ) );

// Set when this thread's stack overflowed and the overflow became a Haxe exception: the guard page is gone until
// hl_stack_overflow_recover puts it back, and a second overflow before then ends the process.
HL_THREAD_STATIC_VAR bool stack_overflowed = false;

static LONG CALLBACK global_handler( PEXCEPTION_POINTERS inf ) {
	if( hl_get_thread() == NULL ) return EXCEPTION_CONTINUE_SEARCH;
	switch( inf->ExceptionRecord->ExceptionCode ) {
	case EXCEPTION_ACCESS_VIOLATION: hl_error("Access violation");
	case EXCEPTION_STACK_OVERFLOW: stack_overflowed = true; hl_throw_stack_overflow();
	default: break;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

/*
	Puts back the guard page of the calling thread's stack after a stack overflow that a Haxe catch handled. Windows
	removes the guard page when the overflow is raised; without it the next overflow on the thread is an access violation
	outside the stack, which no handler can run on, and the process ends (0xC0000005). Call it where the stack is shallow,
	such as a worker's loop between tasks. Returns true when it restored a guard page.
*/
HL_PRIM bool hl_stack_overflow_recover() {
	if( !stack_overflowed || !_resetstkoflw() ) return false;
	stack_overflowed = false;
	return true;
}
#else
HL_PRIM bool hl_stack_overflow_recover() {
	return false;
}
#endif

HL_PRIM vdynamic *hl_dyn_call_safe( vclosure *c, vdynamic **args, int nargs, bool *isException ) {
	hl_trap_ctx trap;
	vdynamic *ret, *exc;
	*isException = false;
	hl_trap(trap, exc, on_exception);
#	if defined(HL_WIN_DESKTOP) || defined(HL_XBS)
	ULONG size = 32<<10;
	SetThreadStackGuarantee(&size);
	static bool first = true;
	if( first && !hl_detect_debugger() ) {
		first = false;
		AddVectoredExceptionHandler(1,global_handler);
	}
#	endif
	ret = hl_dyn_call(c,args,nargs);
	hl_endtrap(trap);
	return ret;
on_exception:
	hl_endtrap(trap);
	*isException = true;
	return exc;
}
