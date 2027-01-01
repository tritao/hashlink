/*
 * Copyright (C)2015-2016 Haxe Foundation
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
#include <hlmodule.h>
#include <jit.h>
#include <setjmp.h>
#include "data_struct.h"

// Whether an opcode writes its first operand: catch slots track the registers a try region writes.
#define OP(_,_a,_b,_c) (_a == R),
#define OP_BEGIN static const bool op_writes_first[] = {
#define OP_END };
#include "opcodes.h"
#define OP(_,_a,_b,_c) ((_a) | (((_b)&0xFF) << 8) | (((_c)&0xFF) << 16)),
#define OP_BEGIN static const int op_operand_fmt[] = {
#define OP_END };
#include "opcodes.h"

//#define EMIT_DEBUG

#ifdef EMIT_DEBUG
#	define emit_debug	jit_debug
#else
#	define emit_debug(...)
#endif

int hl_emit_mode_sizes[] = {0,1,2,4,HL_WSIZE,8,4,0,0};

#define SCOPE_NONE	-2

typedef struct {
	hl_type *t;
	int id;
	int write_pos;
	struct _reg_write *writes; // the blocks that assign it, unless referenced
	int scope_end;
	// Passed by reference somewhere in the function (ORef): a callee can change it through the address, so the constant it
	// was last assigned does not describe what a later read sees.
	bool referenced;
	// A referenced register is a memory variable: one stack word for its whole life, which every write stores to, every
	// read loads from and ORef takes the address of, so a write through the reference is seen by every later read,
	// including a catch's.
	ereg home;
} vreg;

#define MAX_TMP_ARGS	256
#define MAX_TRAPS		32
#define EMIT_DENSE_REGS	256

typedef struct {
	int reg_id;
	ereg val;
} block_var_entry;

typedef struct _linked_inf linked_inf;
typedef struct _emit_block emit_block;
typedef struct _tmp_phi tmp_phi;

#define S_TYPE			blocks
#define S_NAME(name)	blocks_##name
#define S_VALUE			emit_block*
#include "data_struct.c"
#define blocks_add(set,v)		blocks_add_impl(DEF_ALLOC,&(set),v)

#define S_TYPE			phi_arr
#define S_NAME(name)	phi_##name
#define S_VALUE			tmp_phi*
#include "data_struct.c"
#define phi_add(set,v)		phi_add_impl(DEF_ALLOC,&(set),v)

// One operand of a phi: the value it takes when control comes from the block.
typedef struct {
	ereg value;
	emit_block *from;
} phi_val;

struct _linked_inf {
	int id;
	void *ptr;
	linked_inf *next;
};

struct _emit_block {
	int id;
	int start_pos;
	int end_pos;
	int wait_nexts;
	bool sealed;
	bool resolving;
	bool has_inline_alloc;
	blocks nexts;
	blocks preds;
	// The value of each register at the block's end so far, by register id (UNUSED when unknown).
	// Functions with nregs <= EMIT_DENSE_REGS use a direct array; larger functions use a sparse
	// open-addressed hash table so JIT memory scales with writes per block instead of nregs * nblocks.
	ereg *written_vars;
	block_var_entry *written_table;
	int written_cap;
	int written_count;
	phi_arr phis;
	emit_block *wait_seal_next;
	// The innermost loop the block was emitted in, by the block it starts with (itself when it starts one).
	emit_block *loop;
	// The nearest block every path here goes through, NULL when there is none, and a further one of those to skip to.
	emit_block *idom;
	emit_block *dom_skip;
	int dom_depth;
	bool dom_known;
};

// The blocks that assign a register, the last one emitted first.
typedef struct _reg_write reg_write;
struct _reg_write {
	emit_block *b;
	reg_write *older;
};

struct _tmp_phi {
	ereg value;
	vreg *r;
	ereg target;
	int final_id;
	bool locked;
	bool opt;
	emit_mode mode;
	emit_block *b;
	// The operands, unordered and without duplicate pairs: a phi has one per predecessor, so a scan beats a sorted map.
	phi_val *vals;
	int nvals;
	int max_vals;
	phi_arr ref_phis;
	linked_inf *ref_blocks;
};

typedef struct {
	ereg stack;
	int target;
	int start;
	emit_block *block;
	// The catch slots: one stack word per register the region writes (not counting referenced ones, which live in their home), holding
	// its latest value, which the catch path reloads. slot_of[r] is the register's slot index, -1 when it has none.
	ereg slots;
	int *slot_of;
} trap_inf;

struct _emit_ctx {
	hl_module *mod;
	hl_function *fun;
	jit_ctx *jit;

	einstr *instrs;
	vreg *vregs;
	tmp_phi **phis;
	int max_instrs;
	int max_regs;
	int max_phis;
	int emit_pos;
	int op_pos;
	int phi_count;
	int phi_depth;
	bool flushed;

	ereg tmp_args[MAX_TMP_ARGS];
	trap_inf traps[MAX_TRAPS];
	int *pos_map;
	int pos_map_size;
	int trap_count;

	int_arr args_data;
	int_arr jump_regs;
	int_arr values;
	int_arr null_checks;
	int_arr values_track;
	int_arr live_ends;
	int_arr debug_live;
	int current_assign;
	bool in_args;

	blocks blocks;
	emit_block *current_block;
	emit_block *wait_seal;
	linked_inf *arrival_points;
	vclosure *closure_list;
	vclosure *next_closure; // the function's next one of jit_shared.closures
};

#define R(i)	(ctx->vregs + (i))

#define LOAD(r) emit_load_reg(ctx, r)
#define STORE(r, v) emit_store_reg(ctx, r, v)
#define LOAD_CONST(v, t) emit_load_const(ctx, (uint64)(v), t)
#define LOAD_CONST_PTR(v) LOAD_CONST(v,&hlt_bytes)
#define LOAD_MEM(v, offs, t) emit_load_mem(ctx, v, offs, t, t)
#define LOAD_MEM_PTR(v, offs) LOAD_MEM(v, offs, &hlt_bytes)
#define STORE_MEM(to, offs, v) emit_store_mem(ctx, to, offs, v)
#define LOAD_OBJ_METHOD(obj,id) LOAD_MEM_PTR(LOAD_MEM_PTR(LOAD_MEM_PTR(obj,0),HL_WSIZE*2),HL_WSIZE*(id))
#define OFFSET(base,index,mult,offset) emit_gen_ext(ctx, LEA, base, index, M_PTR, (mult) | ((offset) << 8))
#define BREAK() emit_gen(ctx, DEBUG_BREAK, UNUSED, UNUSED, 0)
#define GET_MODE(r) emit_get_mode(ctx,r)
#define GET_PHI(r) ctx->phis[-(r)-1]
#define HDYN_VALUE 8

static hl_type hlt_ui8 = { HUI8, 0 };
static hl_type hlt_ui16 = { HUI16, 0 };

static vdynamic jit_dyn_bool_values[2];
vdynamic * const hl_emit_dyn_bools[2] = { &jit_dyn_bool_values[0], &jit_dyn_bool_values[1] };

static linked_inf *link_add( emit_ctx *ctx, int id, void *ptr, linked_inf *head ) {
	linked_inf *l = hl_malloc(&ctx->jit->falloc,sizeof(linked_inf));
	l->id = id;
	l->ptr = ptr;
	l->next = head;
	return l;
}

static linked_inf *link_add_sort_unique( emit_ctx *ctx, int id, void *ptr, linked_inf *head ) {
	linked_inf *prev = NULL;
	linked_inf *cur = head;
	while( cur && cur->id < id ) {
		prev = cur;
		cur = cur->next;
	}
	// check duplicate
	while( cur && cur->id == id ) {
		if( cur->ptr == ptr )
			return head;
		cur = cur->next;
	}
	// insert
	linked_inf *l = hl_malloc(&ctx->jit->falloc,sizeof(linked_inf));
	l->id = id;
	l->ptr = ptr;
	if( !prev ) {
		l->next = head;
		return l;
	} else {
		l->next = prev->next;
		prev->next = l;
		return head;
	}
}

static linked_inf *link_add_sort_replace( emit_ctx *ctx, int id, void *ptr, linked_inf *head ) {
	linked_inf *prev = NULL;
	linked_inf *cur = head;
	while( cur && cur->id < id ) {
		prev = cur;
		cur = cur->next;
	}
	// replace duplicate
	if( cur && cur->id == id ) {
		cur->ptr = ptr;
		return head;
	}
	// insert
	linked_inf *l = hl_malloc(&ctx->jit->falloc,sizeof(linked_inf));
	l->id = id;
	l->ptr = ptr;
	if( !prev ) {
		l->next = head;
		return l;
	} else {
		l->next = prev->next;
		prev->next = l;
		return head;
	}
}

static void *link_sort_lookup( linked_inf *head, int id ) {
	while( head && head->id < id )
		head = head->next;
	if( head && head->id == id )
		return head->ptr;
	return NULL;
}

static linked_inf *link_sort_remove( linked_inf *head, int id ) {
	linked_inf *prev = NULL;
	linked_inf *cur = head;
	while( cur && cur->id < id ) {
		prev = cur;
		cur = cur->next;
	}
	if( cur && cur->id == id ) {
		if( !prev )
			return cur->next;
		prev->next = cur->next;
		return head;
	}
	return head;
}

static emit_mode hl_type_mode( hl_type *t ) {
	static emit_mode CONV[] = {
		M_VOID,
		M_UI8,
		M_UI16,
		M_I32,
		M_PTR,
		M_F32,
		M_F64,
		sizeof(bool) == 1 ? M_UI8 : M_I32,
	};
	if( t->kind == HENUMTAG ) return M_I32;
	if( t->kind <= HBOOL )
		return CONV[t->kind];
	return M_PTR;
}

static ereg new_value( emit_ctx *ctx ) {
	ereg r = int_arr_count(ctx->values);
	int_arr_add(ctx->values, ctx->emit_pos-1);
	return r;
}

static ereg *get_tmp_args( emit_ctx *ctx, int count ) {
	if( count > MAX_TMP_ARGS ) jit_error("Too many arguments");
	return ctx->tmp_args;
}

static emit_mode emit_get_mode( emit_ctx *ctx, ereg v ) {
	if( IS_NULL(v) ) jit_assert();
	if( v < 0 )
		return GET_PHI(v)->mode;
	return ctx->instrs[int_arr_get(ctx->values,v)].mode;
}

static bool emit_get_const( emit_ctx *ctx, ereg v, uint64 *out ) {
	einstr *e;
	if( IS_NULL(v) || v < 0 )
		return false; // phis are not resolved here
	if( REG_KIND(v) == R_CONST ) {
		*out = (uint64)(int64)REG_VALUE(v);
		return true;
	}
	if( REG_KIND(v) != R_VALUE )
		return false;
	e = ctx->instrs + int_arr_get(ctx->values,v);
	if( e->op != LOAD_CONST )
		return false;
	*out = e->value;
	return true;
}

/** The constant `r` holds, read as `v`, unless the function passes `r` by reference (see vreg.referenced). */
static bool emit_get_reg_const( emit_ctx *ctx, vreg *r, ereg v, uint64 *out ) {
	return !r->referenced && emit_get_const(ctx, v, out);
}

static const char *phi_prefix( emit_ctx *ctx ) {
	static char tmp[20];
	int sp = 3 + ctx->phi_depth * 2;
	if( sp > 19 ) sp = 19;
	memset(tmp,0x20,sp);
	tmp[sp] = 0;
	return tmp;
}

static einstr *emit_instr( emit_ctx *ctx, emit_op op ) {
	if( ctx->emit_pos == ctx->max_instrs ) {
		int pos = ctx->emit_pos;
		int next_size = ctx->max_instrs ? (ctx->max_instrs << 1) : 256;
		einstr *instrs = (einstr*)malloc(sizeof(einstr) * next_size);
		if( instrs == NULL ) jit_error("Out of memory");
		memcpy(instrs, ctx->instrs, pos * sizeof(einstr));
		memset(instrs + pos, 0, (next_size - pos) * sizeof(einstr));
		free(ctx->instrs);
		ctx->instrs = instrs;
		ctx->max_instrs = next_size;
	} else if( (ctx->emit_pos & 0xFF) == 0 )
		memset(ctx->instrs + ctx->emit_pos, 0, 256 * sizeof(einstr));
	einstr *e = ctx->instrs + ctx->emit_pos++;
	e->op = op;
	return e;
}

static void emit_store_mem( emit_ctx *ctx, ereg to, int offs, ereg from ) {
	einstr *e = emit_instr(ctx, STORE);
	e->mode = GET_MODE(from);
	e->size_offs = offs;
	e->a = to;
	e->b = from;
}

#define store_args hl_emit_store_args
static void store_entries( emit_ctx *ctx, einstr *e, ereg *args, int count ) {
	e->nargs = (unsigned short)count;
	if( count == 0 ) return;
	if( count == 1 ) {
		e->size_offs = args[0];
		return;
	}
	int *args_data = int_arr_reserve(ctx->args_data, count);
	e->size_offs = (int)(args_data - ctx->args_data.values);
	memcpy(args_data, args, sizeof(int) * count);
}

/* A call's arguments: the register pass indexes fixed 256-entry buffers by argument. */
void hl_emit_store_args( emit_ctx *ctx, einstr *e, ereg *args, int count ) {
	if( count < 0 ) jit_assert();
	if( count > 256 ) jit_error("Too many arguments");
	store_entries(ctx, e, args, count);
}

/* A jump table's targets: any number its count field holds, since OSwitch has no smaller limit. */
void hl_emit_store_table( emit_ctx *ctx, einstr *e, ereg *targets, int count ) {
	if( count < 0 ) jit_assert();
	if( count > 0xFFFF ) jit_error("Jump table too large");
	store_entries(ctx, e, targets, count);
}

ereg *hl_emit_get_args( emit_ctx *ctx, einstr *e ) {
	if( e->nargs == 0 )
		return NULL;
	if( e->nargs == 1 )
		return (ereg*)&e->size_offs;
	return (ereg*)(ctx->args_data.values + e->size_offs);
}

static ereg emit_gen_ext( emit_ctx *ctx, emit_op op, ereg a, ereg b, int mode, int size_offs ) {
	einstr *e = emit_instr(ctx, op);
	if( (unsigned char)mode != mode ) jit_assert();
	e->mode = (unsigned char)mode;
	e->size_offs = size_offs;
	e->a = a;
	e->b = b;
	return mode == 0 || mode == M_NORET ? UNUSED : new_value(ctx);
}

static ereg emit_gen( emit_ctx *ctx, emit_op op, ereg a, ereg b, int mode ) {
	return emit_gen_ext(ctx,op,a,b,mode,0);
}

static ereg emit_gen_size( emit_ctx *ctx, emit_op op, int size_offs ) {
	return emit_gen_ext(ctx,op,UNUSED,UNUSED,op==ALLOC_STACK ? M_PTR : 0,size_offs);
}

static void patch_instr_mode( emit_ctx *ctx, int mode ) {
	ctx->instrs[ctx->emit_pos-1].mode = (unsigned char)mode;
}

static tmp_phi *alloc_phi( emit_ctx *ctx, emit_block *b, vreg *r ) {
	if( ctx->phi_count == ctx->max_phis ) {
		int new_size = ctx->max_phis ? ctx->max_phis << 1 : 64;
		tmp_phi **phis = (tmp_phi**)malloc(sizeof(tmp_phi*) * new_size);
		if( phis == NULL ) jit_error("Out of memory");
		memcpy(phis, ctx->phis, sizeof(tmp_phi*) * ctx->phi_count);
		free(ctx->phis);
		ctx->phis = phis;
		ctx->max_phis = new_size;
	}
	tmp_phi *p = (tmp_phi*)hl_zalloc(&ctx->jit->falloc, sizeof(tmp_phi));
	p->b = b;
	p->r = r;
	if( r ) p->mode = hl_type_mode(r->t);
	p->value = -(++ctx->phi_count);
	phi_add(b->phis,p);
	GET_PHI(p->value) = p;
	return p;
}

static emit_block *alloc_block( emit_ctx *ctx ) {
	emit_block *b = hl_zalloc(&ctx->jit->falloc, sizeof(emit_block));
	b->id = blocks_count(ctx->blocks);
	b->start_pos = ctx->emit_pos;
	b->loop = ctx->wait_seal;
	blocks_add(ctx->blocks, b);
	if( b->id > 0 ) emit_gen_size(ctx, BLOCK, b->id);
	return b;
}

static ereg get_block_var( emit_ctx *ctx, emit_block *b, int reg_id ) {
	if( ctx->fun->nregs <= EMIT_DENSE_REGS )
		return b->written_vars ? b->written_vars[reg_id] : UNUSED;
	if( !b->written_table )
		return UNUSED;
	unsigned int mask = (unsigned int)(b->written_cap - 1);
	unsigned int idx = ((unsigned int)reg_id * 2654435761u) & mask;
	while( true ) {
		block_var_entry *e = &b->written_table[idx];
		if( IS_NULL(e->val) )
			return UNUSED;
		if( e->reg_id == reg_id )
			return e->val;
		idx = (idx + 1) & mask;
	}
}

static bool set_block_var( emit_ctx *ctx, emit_block *b, int reg_id, ereg v ) {
	if( ctx->fun->nregs <= EMIT_DENSE_REGS ) {
		if( !b->written_vars )
			b->written_vars = (ereg*)hl_zalloc(&ctx->jit->falloc, sizeof(ereg) * ctx->fun->nregs);
		if( b->written_vars[reg_id] == v )
			return false;
		b->written_vars[reg_id] = v;
		return true;
	}
	if( !b->written_table ) {
		b->written_cap = 8;
		b->written_table = (block_var_entry*)hl_zalloc(&ctx->jit->falloc, sizeof(block_var_entry) * b->written_cap);
	}
	unsigned int mask = (unsigned int)(b->written_cap - 1);
	unsigned int idx = ((unsigned int)reg_id * 2654435761u) & mask;
	while( true ) {
		block_var_entry *e = &b->written_table[idx];
		if( IS_NULL(e->val) )
			break;
		if( e->reg_id == reg_id ) {
			if( e->val == v )
				return false;
			e->val = v;
			return true;
		}
		idx = (idx + 1) & mask;
	}
	if( (b->written_count + 1) * 4 >= b->written_cap * 3 ) {
		int old_cap = b->written_cap;
		block_var_entry *old_table = b->written_table;
		int new_cap = old_cap * 2;
		block_var_entry *new_table = (block_var_entry*)hl_zalloc(&ctx->jit->falloc, sizeof(block_var_entry) * new_cap);
		unsigned int new_mask = (unsigned int)(new_cap - 1);
		for(int i = 0; i < old_cap; i++) {
			if( IS_NULL(old_table[i].val) )
				continue;
			unsigned int nidx = ((unsigned int)old_table[i].reg_id * 2654435761u) & new_mask;
			while( !IS_NULL(new_table[nidx].val) )
				nidx = (nidx + 1) & new_mask;
			new_table[nidx] = old_table[i];
		}
		b->written_table = new_table;
		b->written_cap = new_cap;
		idx = ((unsigned int)reg_id * 2654435761u) & new_mask;
		while( !IS_NULL(new_table[idx].val) )
			idx = (idx + 1) & new_mask;
	}
	b->written_table[idx].reg_id = reg_id;
	b->written_table[idx].val = v;
	b->written_count++;
	return true;
}

static void block_add_pred( emit_ctx *ctx, emit_block *b, emit_block *p ) {
	for_iter(blocks,p2,b->preds)
		if( p2 == p )
			return;
	blocks_add(b->preds,p);
	blocks_add(p->nexts,b);
	// A jump back does not change what every path to the block goes through.
	if( p->id < b->id ) b->dom_known = false;
	emit_debug("  PRED #%d\n",p->id);
}

// The nearest block that every path to either goes through.
static emit_block *dom_common( emit_block *a, emit_block *b ) {
	while( a && b && a != b ) {
		if( a->dom_depth < b->dom_depth ) {
			emit_block *t = a;
			a = b;
			b = t;
		}
		if( a->dom_depth > b->dom_depth )
			a = a->dom_skip && a->dom_skip->dom_depth >= b->dom_depth ? a->dom_skip : a->idom;
		else if( a->dom_skip != b->dom_skip ) {
			// equal depths skip to equal depths
			a = a->dom_skip;
			b = b->dom_skip;
		} else {
			a = a->idom;
			b = b->idom;
		}
	}
	return a && b ? a : NULL;
}

// Blocks are emitted after those that jump forward to them, whose own answers are therefore known.
static void block_dominators( emit_block *b ) {
	emit_block *d = NULL;
	bool first = true;
	for_iter(blocks,p,b->preds) {
		if( p->id >= b->id ) continue;
		d = first ? p : dom_common(d,p);
		first = false;
	}
	b->idom = d;
	b->dom_depth = d ? d->dom_depth + 1 : 0;
	// Skips double up like the digits of a skew binary number, so any ancestor is a logarithmic number of steps away.
	emit_block *s = d ? d->dom_skip : NULL;
	b->dom_skip = s && s->dom_skip && d->dom_depth - s->dom_depth == s->dom_depth - s->dom_skip->dom_depth ? s->dom_skip : d;
	b->dom_known = true;
}

static bool block_dominates( emit_block *a, emit_block *b ) {
	if( !b->dom_known ) block_dominators(b);
	while( b && b->dom_depth > a->dom_depth )
		b = b->dom_skip && b->dom_skip->dom_depth >= a->dom_depth ? b->dom_skip : b->idom;
	return a == b;
}

/*
	An earlier block where the register has the value it has at the end of b, NULL when only the paths to b can tell.
	Blocks between the last one that assigns the register and b leave it alone, so when every path goes through that
	one, its value arrives, however many branches there are on the way. A loop around b is the exception: a later part
	of it may assign the register and come back, so its start decides.
*/
static emit_block *block_var_source( emit_block *b, vreg *r ) {
	reg_write *w = r->writes;
	while( w && w->b->id > b->id )
		w = w->older;
	emit_block *from = w ? w->b : NULL;
	if( b->loop && (!from || b->loop->id > from->id) )
		from = b->loop;
	return from && from != b && block_dominates(from,b) ? from : NULL;
}

static void store_block_var( emit_ctx *ctx, emit_block *b, vreg *r, ereg v ) {
	if( IS_NULL(v) ) jit_assert();
	if( !set_block_var(ctx, b, r->id, v) ) return;
	if( v < 0 ) {
		tmp_phi *p = GET_PHI(v);
		p->ref_blocks = link_add(ctx,b->id,b,p->ref_blocks);
	}
}

static bool split_block( emit_ctx *ctx ) {
	if( ctx->current_block->start_pos == ctx->emit_pos-1 )
		return false;
	if( !ctx->current_block->dom_known ) block_dominators(ctx->current_block);
	emit_block *b = alloc_block(ctx);
	b->sealed = true;
	emit_debug("BLOCK #%d@%X[%X]\n",b->id,b->start_pos,ctx->op_pos);
	while( ctx->arrival_points && ctx->arrival_points->id == ctx->op_pos ) {
		block_add_pred(ctx, b, (emit_block*)ctx->arrival_points->ptr);
		ctx->arrival_points = ctx->arrival_points->next;
	}
	einstr *eprev = &ctx->instrs[b->start_pos-1];
	if( eprev->op == JCOND || (eprev->op != JUMP && eprev->op != JUMP_TABLE && eprev->op != RET && eprev->mode != M_NORET) )
		block_add_pred(ctx, b, ctx->current_block);
	ctx->current_block->end_pos = b->start_pos;
	ctx->current_block = b;
	return true;
}

static void add_jump_target( emit_ctx *ctx, int offs ) {
	if( offs == 0 && ctx->current_block->start_pos == ctx->emit_pos-1 )
		return;
	int target = offs + ctx->op_pos + 1;
	ctx->arrival_points = link_add_sort_unique(ctx, target, ctx->current_block, ctx->arrival_points);
}

static int emit_jump( emit_ctx *ctx, bool cond ) {
	int p = ctx->emit_pos;
	emit_gen(ctx, cond ? JCOND : JUMP, UNUSED, UNUSED, 0);
	if( !cond ) add_jump_target(ctx, 0);
	split_block(ctx);
	return p;
}

static emit_block *find_block_at( emit_ctx *ctx, int pos ) {
	int min = 0;
	int max = blocks_count(ctx->blocks);
	while( min < max ) {
		int mid = (min + max) >> 1;
		if( blocks_get(ctx->blocks,mid)->start_pos <= pos ) min = mid + 1; else max = mid;
	}
	return min == 0 ? NULL : blocks_get(ctx->blocks,min-1);
}

static void patch_jump( emit_ctx *ctx, int jpos ) {
	// find the block our initial jump was
	emit_block *b = find_block_at(ctx, jpos);
	if( !b || b == ctx->current_block ) jit_assert();
	// patch opcode
	bool after_block = ctx->current_block->start_pos == ctx->emit_pos-1;
	ctx->instrs[jpos].size_offs = ctx->emit_pos - (after_block?1:0) - (jpos + 1);
	if( after_block ) {
		block_add_pred(ctx, ctx->current_block, b);
	} else {
		// The jump lands on the block this split starts, so its block is one of that block's predecessors: without it,
		// the moves on the edge into the next block were placed where the jump skipped them.
		if( !split_block(ctx) ) jit_assert();
		block_add_pred(ctx, ctx->current_block, b);
	}
}

static void register_jump( emit_ctx *ctx, int jpos, int offs ) {
	int target = offs + ctx->op_pos + 1;
	int_arr_add(ctx->jump_regs, jpos);
	int_arr_add(ctx->jump_regs, target);
	if( offs > 0 ) add_jump_target(ctx, offs);
}

static ereg emit_load_const( emit_ctx *ctx, uint64 value, hl_type *size_t ) {
	einstr *e = emit_instr(ctx, LOAD_CONST);
	e->mode = hl_type_mode(size_t);
	e->value = value;
	return new_value(ctx);
}

static ereg emit_load_mem( emit_ctx *ctx, ereg v, int offset, hl_type *size_t, hl_type *to_t ) {
	einstr *e = emit_instr(ctx, LOAD_ADDR);
	e->mode = hl_type_mode(to_t);
	e->a = v;
	e->nargs = hl_type_mode(size_t);
	// A signed byte or short read into a wider register reads as its value.
	if( (size_t->kind == HUI8 || size_t->kind == HUI16) && size_t->value_kind == HL_VALUE_SIGNED && e->nargs != e->mode )
		e->nargs |= LOAD_SIGNED;
	e->size_offs = offset;
	return new_value(ctx);
}

// A field reads at its own width: a byte or short field widens to its destination's register.
static ereg emit_load_field( emit_ctx *ctx, ereg obj, int offset, hl_type *field_t, hl_type *to_t ) {
	return emit_load_mem(ctx, obj, offset, field_t->kind == HUI8 || field_t->kind == HUI16 ? field_t : to_t, to_t);
}

static ereg emit_load_reg_block( emit_ctx *ctx, emit_block *b, vreg *r );

static void emit_store_reg( emit_ctx *ctx, vreg *to, ereg v ) {
	if( to->t->kind == HVOID ) return;
	if( IS_NULL(v) ) jit_assert();
	if( to->referenced )
		STORE_MEM(to->home, 0, v);
	else {
		store_block_var(ctx,ctx->current_block,to,v);
		if( !to->writes || to->writes->b != ctx->current_block ) {
			reg_write *w = (reg_write*)hl_malloc(&ctx->jit->falloc, sizeof(reg_write));
			w->b = ctx->current_block;
			w->older = to->writes;
			to->writes = w;
		}
	}
	if( ctx->trap_count > 0 ) {
		for(int i=0;i<ctx->trap_count;i++) {
			trap_inf *t = &ctx->traps[i];
			int slot = t->slot_of[to->id];
			if( slot >= 0 )
				STORE_MEM(t->slots, slot * HL_WSIZE, v);
		}
	} else {
		// arguments are tracked by index by the caller, they have no op position
		if( !ctx->in_args && ctx->current_assign < ctx->fun->nassigns && ASSIGN_POS(ctx->fun,ctx->current_assign) == ctx->op_pos ) {
			int_arr_add(ctx->values_track,ctx->current_assign);
			int_arr_add(ctx->values_track,v);
			if( ctx->mod->debug ) {
				int scope_end = ASSIGN_SCOPE_END(ctx->fun,ctx->current_assign);
				int_arr_add(ctx->live_ends,v);
				int_arr_add(ctx->live_ends,scope_end);
				if( scope_end >= 0 ) {
					if( to->scope_end == SCOPE_NONE )
						int_arr_add(ctx->debug_live,to->id);
					to->scope_end = scope_end;
				}
			}
			ctx->current_assign++;
		}
	}
	if( to->write_pos < 0 ) to->write_pos = ctx->emit_pos;
}

static ereg emit_native_call( emit_ctx *ctx, void *native_ptr, ereg args[], int nargs, hl_type *ret ) {
	if( native_ptr == NULL ) {
		jit_error("unresolved native function");
	}
	einstr *e = emit_instr(ctx, CALL_PTR);
	e->mode = (unsigned char)(ret ? hl_type_mode(ret) : M_NORET);
	e->value = (int_val)native_ptr;
	store_args(ctx, e, args, nargs);
	return ret == NULL || e->mode == M_VOID ? UNUSED : new_value(ctx);
}

static ereg emit_dyn_call( emit_ctx *ctx, ereg f, ereg args[], int nargs, hl_type *ret ) {
	einstr *e = emit_instr(ctx, CALL_REG);
	e->mode = hl_type_mode(ret);
	e->a = f;
	store_args(ctx, e, args, nargs);
	return e->mode == M_VOID ? UNUSED : new_value(ctx);
}

static void emit_test( emit_ctx *ctx, ereg v, hl_op o ) {
	emit_gen_ext(ctx, TEST, v, UNUSED, 0, o);
	patch_instr_mode(ctx, GET_MODE(v));
}

static void emit_cmp( emit_ctx *ctx, ereg a, ereg b, hl_op o ) {
	emit_gen_ext(ctx, CMP, a, b, 0, o);
	patch_instr_mode(ctx, GET_MODE(a));
}

// Removes one operand of value v; returns the block it came from, NULL if there was none.
static emit_block *phi_remove_val( emit_ctx *ctx, tmp_phi *p, ereg v ) {
	for(int i=0;i<p->nvals;i++)
		if( p->vals[i].value == v ) {
			emit_block *from = p->vals[i].from;
			p->vals[i] = p->vals[--p->nvals];
			emit_debug("%sPHI-REM-DEP %s = %s\n", phi_prefix(ctx), val_str(p->value,p->mode), val_str(v,p->mode));
			return from;
		}
	return NULL;
}

static void phi_add_val( emit_ctx *ctx, tmp_phi *p, ereg v, emit_block *from ) {
	if( !p->b ) jit_assert();
	if( IS_NULL(v) ) jit_assert();
	if( p->value == v )
		return;
	for(int i=0;i<p->nvals;i++)
		if( p->vals[i].value == v && p->vals[i].from == from )
			return;
	if( p->nvals == p->max_vals ) {
		int size = p->max_vals ? p->max_vals << 1 : 4;
		phi_val *vals = (phi_val*)hl_malloc(&ctx->jit->falloc, sizeof(phi_val) * size);
		memcpy(vals, p->vals, sizeof(phi_val) * p->nvals);
		p->vals = vals;
		p->max_vals = size;
	}
	p->vals[p->nvals].value = v;
	p->vals[p->nvals].from = from;
	p->nvals++;
	emit_debug("%sPHI-DEP %s:#%d = %s\n", phi_prefix(ctx), val_str(p->value,p->mode), from->id, val_str(v,p->mode));
	if( v < 0 ) {
		tmp_phi *p2 = GET_PHI(v);
		phi_add(p2->ref_phis,p);
	}
}

static ereg optimize_phi_rec( emit_ctx *ctx, tmp_phi *p ) {

	if( p->locked ) jit_assert();
	ereg same = UNUSED;
	for(int i=0;i<p->nvals;i++) {
		ereg v = p->vals[i].value;
		if( v == same || v == p->value )
			continue;
		if( !IS_NULL(same) )
			return p->value;
		same = v;
	}
	if( IS_NULL(same) )
		return p->value; // sealed (no dep yet)

	if( !phi_count(p->ref_phis) && !p->ref_blocks )
		return same;

	if( p->locked || p->opt ) jit_assert();

	emit_debug("%sPHI-OPT %s = %s\n", phi_prefix(ctx), val_str(p->value,p->mode), val_str(same,p->mode));
	p->opt = true;
	ctx->phi_depth++;
	linked_inf *l = p->ref_blocks;
	while( l ) {
		emit_block *b = (emit_block*)l->ptr;
		if( get_block_var(ctx, b, p->r->id) == p->value )
			store_block_var(ctx,b,p->r,same);
		l = l->next;
	}
	for_iter(phi,p2,p->ref_phis) {
		emit_block *bsame = phi_remove_val(ctx,p2,p->value);
		phi_add_val(ctx,p2,same,bsame);
	}
	p->ref_blocks = NULL;
	int count = phi_count(p->ref_phis);
	tmp_phi **phis = phi_free(&p->ref_phis);
	for(int i=0;i<count;i++)
		optimize_phi_rec(ctx, phis[i]);
	ctx->phi_depth--;
	emit_debug("%sPHI-OPT-DONE %s = %s\n", phi_prefix(ctx), val_str(p->value,p->mode), val_str(same,p->mode));
	return optimize_phi_rec(ctx,p);
}

static ereg emit_load_reg_block( emit_ctx *ctx, emit_block *b, vreg *r );

static ereg gather_phis( emit_ctx *ctx, tmp_phi *p ) {
	p->locked = true;
	for_iter(blocks,b,p->b->preds) {
		ereg r = p->r ? emit_load_reg_block(ctx, b, p->r) : p->value;
		phi_add_val(ctx, p, r, b);
	}
	p->locked = false;
	return optimize_phi_rec(ctx, p);
}

static ereg emit_load_reg_block( emit_ctx *ctx, emit_block *b, vreg *r ) {
	ereg v = get_block_var(ctx, b, r->id);
	if( !IS_NULL(v) )
		return v;
	emit_block *from = block_var_source(b, r);
	if( from )
		return emit_load_reg_block(ctx, from, r);
	if( !b->sealed || b->resolving ) {
		tmp_phi *p = alloc_phi(ctx,b,r);
		emit_debug("%sPHI-SEALED %s = R%d\n",phi_prefix(ctx),val_str(p->value,p->mode),r->id);
		v = p->value;
	} else if( blocks_count(b->preds) == 1 )
		v = emit_load_reg_block(ctx, blocks_get(b->preds,0), r);
	else {
		// If every predecessor carries the same value, no phi is needed. The recursive
		// lookup follows just this register. A back edge to this block creates a pending
		// phi above, as for an unsealed block, and we fill it in when the walk returns.
		b->resolving = true;
		for_iter(blocks,pred,b->preds) {
			ereg incoming = emit_load_reg_block(ctx,pred,r);
			if( !IS_NULL(v) && incoming != v ) {
				v = UNUSED;
				break;
			}
			v = incoming;
		}
		b->resolving = false;
		ereg pending = get_block_var(ctx, b, r->id);
		if( !IS_NULL(pending) )
			v = gather_phis(ctx, GET_PHI(pending));
		else if( IS_NULL(v) ) {
			tmp_phi *p = alloc_phi(ctx,b,r);
			store_block_var(ctx,b,r,p->value);
			v = gather_phis(ctx, p);
		}
	}
	store_block_var(ctx,b,r,v);
	return v;
}

static ereg emit_load_reg( emit_ctx *ctx, vreg *r ) {
	if( r->referenced )
		return LOAD_MEM(r->home, 0, r->t);
	return emit_load_reg_block(ctx, ctx->current_block, r);
}

static void emit_debug_scope_phis( emit_ctx *ctx ) {
	int count = int_arr_count(ctx->debug_live);
	int nops = ctx->fun->nops;
	int w = 0;
	for(int i=0;i<count;i++) {
		int id = int_arr_get(ctx->debug_live,i);
		vreg *r = R(id);
		int scope_end = r->scope_end;
		if( scope_end >= 0 && scope_end < nops && scope_end <= ctx->op_pos ) {
			r->scope_end = SCOPE_NONE;
			continue;
		}
		*int_arr_addr(ctx->debug_live,w++) = id;
		// A referenced register has no SSA value to carry: it lives in its home.
		if( !r->referenced )
			emit_load_reg_block(ctx, ctx->current_block, r);
	}
	ctx->debug_live.cur = w;
}

static void seal_block( emit_ctx *ctx, emit_block *b ) {
	emit_debug("  SEAL #%d\n",b->id);
	for_iter(phi,p,b->phis)
		gather_phis(ctx, p);
	b->sealed = true;
}

static ereg emit_call_fid( emit_ctx *ctx, int findex, ereg *args, int nargs, emit_mode mode ) {
	einstr *e;
#	ifdef HL_JIT_DIRECT_PATCHABLE_CALLS
	if( ctx->mod->staging_patch ) {
#	else
	if( ctx->mod->patchable || ctx->mod->staging_patch ) {
#	endif
		/* Patch generations go through the module table: it holds the stable stubs, and added functions have no other
		   entry. The base module of a patchable module calls its own functions directly (see HL_JIT_DIRECT_PATCHABLE_CALLS):
		   the first patch of a function rewrites its original entry, so callers that never went through the table follow. */
		ereg target = LOAD_MEM_PTR(LOAD_CONST_PTR(ctx->mod->functions_ptrs), findex * HL_WSIZE);
		e = emit_instr(ctx, CALL_REG);
		e->a = target;
	} else {
		e = emit_instr(ctx, CALL_FUN);
		e->a = findex;
	}
	e->mode = mode;
	store_args(ctx, e, args, nargs);
	return mode == M_VOID ? UNUSED : new_value(ctx);
}

#include "jit_intrinsics.h"
#include "hlprof.h"

/* The probes an instrumented build calls (see IrInstrumentation in Haxeon): void natives that record only while a
   session records. prof_call_depth and prof_call_unwind are not: a catch restores the depth whether or not anything records. */
static bool is_guarded_probe( hl_native *native ) {
	if( native->lib == NULL || strcmp(native->lib,"std") ) return false;
	if( strcmp(native->name,"prof_call_enter") && strcmp(native->name,"prof_call_exit") ) return false;
	return native->t->fun->ret->kind == HVOID;
}

/* `std.class_id(object)`, the compiler's interface dispatch key: two loads, the object's type and its class id, inlined on every
   architecture since both are plain loads of the generic emitter. Matched by library, name and signature, never by pointer. */
static bool is_class_id( hl_native *native ) {
	hl_type_fun *signature = native->t->fun;
	return native->lib != NULL && !strcmp(native->lib,"std") && !strcmp(native->name,"class_id") && signature->nargs == 1
		&& signature->args[0]->kind == HDYN && signature->ret->kind == HI32;
}

static void emit_call_fun( emit_ctx *ctx, vreg *dst, int findex, int count, int *args_regs ) {
	hl_module *m = ctx->mod;
	int fid = m->functions_indexes[findex];
	bool isNative = fid >= m->code->nfunctions;
	ereg *args = get_tmp_args(ctx, count);
	for(int i=0;i<count;i++)
		args[i] = LOAD(R(args_regs[i]));
	if( isNative ) {
		if( m->native_noreturn[fid - m->code->nfunctions] ) {
			// Never returns: leaving it a plain call would force every float live across it into memory.
			emit_native_call(ctx, m->functions_ptrs[findex], args, count, NULL);
			return;
		}
		if( m->functions_ptrs[findex] == NULL ) {
			int native_index = fid - m->code->nfunctions;
			if( native_index >= 0 && native_index < m->code->nnatives ) {
				hl_native *native = m->code->natives + native_index;
				hl_fatal3("HashLink: unresolved native %s.%s (findex %d)", native->lib, native->name, findex);
			} else {
				hl_fatal1("HashLink: unresolved native findex %d", findex);
			}
		}
		if( is_guarded_probe(m->code->natives + fid - m->code->nfunctions) ) {
			/* Instrumentation probes do nothing while no session records: test the recording flag here and skip the call,
			   so an instrumented build that is not recording pays a load and a branch per probe. */
			emit_test(ctx,LOAD_MEM(LOAD_CONST_PTR(&hl_prof_on),0,&hlt_i32),OJFalse);
			int skip = emit_jump(ctx,true);
			emit_native_call(ctx,m->functions_ptrs[findex],args,count,&hlt_void);
			split_block(ctx);
			patch_jump(ctx,skip);
			return;
		}
		if( count == 1 && is_class_id(m->code->natives + fid - m->code->nfunctions) ) {
			ereg type = LOAD_MEM_PTR(args[0], (int)offsetof(vdynamic,t));
			STORE(dst, LOAD_MEM(type, (int)offsetof(hl_type,class_id), &hlt_i32));
			return;
		}
		if( ctx->jit->cfg.fp_intrinsics ) {
		const jit_intrinsic_entry *intrinsic = jit_intrinsic_lookup(m->code->natives + fid - m->code->nfunctions);
		if( intrinsic && count == intrinsic->nargs && hl_type_mode(dst->t) == intrinsic->result ) {
			ereg value;
			switch( intrinsic->intrinsic ) {
			case INTR_SQRT:
				value = emit_gen_ext(ctx, UNOP, args[0], UNUSED, M_F64, OJitSqrt);
				break;
			case INTR_ABS:
				value = emit_gen_ext(ctx, UNOP, args[0], UNUSED, M_F64, OJitAbs);
				break;
			case INTR_SPAN_GET:
				value = emit_gen_ext(ctx, BINOP, args[0], args[1], intrinsic->result, OJitSpanGet);
				break;
			case INTR_SPAN_GET_U8:
				value = emit_gen_ext(ctx, BINOP, args[0], args[1], M_I32, OJitSpanGetU8);
				break;
			case INTR_SPAN_GET_I8:
				value = emit_gen_ext(ctx, BINOP, args[0], args[1], M_I32, OJitSpanGetI8);
				break;
			case INTR_SPAN_GET_U16:
				value = emit_gen_ext(ctx, BINOP, args[0], args[1], M_I32, OJitSpanGetU16);
				break;
			case INTR_SPAN_GET_I16:
				value = emit_gen_ext(ctx, BINOP, args[0], args[1], M_I32, OJitSpanGetI16);
				break;
			case INTR_FLOOR: case INTR_CEIL:
				value = emit_gen_ext(ctx, UNOP, args[0], UNUSED, M_F64, intrinsic->intrinsic == INTR_FLOOR ? OJitFloor : OJitCeil);
				value = emit_gen_ext(ctx, CONV, value, UNUSED, M_I32, M_F64);
				break;
			default: jit_assert(); value = UNUSED; break;
			}
			STORE(dst,value);
			return;
		}
		}
		STORE(dst, emit_native_call(ctx, m->functions_ptrs[findex], args, count, dst->t));
	} else {
		ereg out = emit_call_fid(ctx,findex,args,count,hl_type_mode(dst->t));
		if( out ) STORE(dst, out);
	}
}

static vclosure *alloc_static_closure( emit_ctx *ctx, int fid ) {
	hl_module *m = ctx->mod;
	vclosure *c = ctx->jit->shared ? ctx->next_closure++ : (vclosure*)hl_malloc(&m->ctx.alloc,sizeof(vclosure));
	int fidx = m->functions_indexes[fid];
	c->hasValue = 0;
	if( fidx >= m->code->nfunctions ) {
		// native
		c->t = m->code->natives[fidx - m->code->nfunctions].t;
		c->fun = m->functions_ptrs[fid];
		c->value = NULL;
	} else {
		c->t = m->code->functions[fidx].type;
		c->fun = (void*)(int_val)fid;
		c->value = ctx->closure_list;
		ctx->closure_list = c;
	}
	return c;
}

static void *get_dynget( hl_type *t ) {
	switch( t->kind ) {
	case HF32:
		return hl_dyn_getf;
	case HF64:
		return hl_dyn_getd;
	case HI64:
	case HGUID:
		return hl_dyn_geti64;
	case HENUMTAG:
	case HI32:
	case HUI16:
	case HUI8:
	case HBOOL:
		return hl_dyn_geti;
	default:
		return hl_dyn_getp;
	}
}

static void *get_dynset( hl_type *t ) {
	switch( t->kind ) {
	case HF32:
		return hl_dyn_setf;
	case HF64:
		return hl_dyn_setd;
	case HI64:
	case HGUID:
		return hl_dyn_seti64;
	case HENUMTAG:
	case HI32:
	case HUI16:
	case HUI8:
	case HBOOL:
		return hl_dyn_seti;
	default:
		return hl_dyn_setp;
	}
}

static void *get_dyncast( hl_type *t ) {
	switch( t->kind ) {
	case HF32:
		return hl_dyn_castf;
	case HF64:
		return hl_dyn_castd;
	case HI64:
	case HGUID:
		return hl_dyn_casti64;
	case HENUMTAG:
	case HI32:
	case HUI16:
	case HUI8:
	case HBOOL:
		return hl_dyn_casti;
	default:
		return hl_dyn_castp;
	}
}

static void emit_store_size( emit_ctx *ctx, ereg dst, int dst_offset, ereg src, int src_offset, int total_size ) {
	int offset = 0;
	while( offset < total_size) {
		int remain = total_size - offset;
		hl_type *ct = remain >= HL_WSIZE ? &hlt_bytes : (remain >= 4 ? &hlt_i32 : &hlt_ui8);
		STORE_MEM(dst, dst_offset+offset, LOAD_MEM(src,src_offset+offset,ct));
		offset += hl_type_size(ct);
	}
}


// Makes the card of the byte at dst + offset dirty if it holds an old block, given the card table (gc_young.c). Returns the
// jump taken when it does not, for the caller to patch.
static int emit_card_mark( emit_ctx *ctx, ereg table, ereg dst, int offset ) {
	hl_type *word = HL_WSIZE == 8 ? &hlt_i64 : &hlt_i32;
	ereg address = OFFSET(dst,UNUSED,0,offset);
	ereg index = emit_gen_ext(ctx,BINOP,address,LOAD_CONST(HL_GC_CARD_BITS,word),hl_type_mode(word),OUShr);
	index = emit_gen_ext(ctx,BINOP,index,LOAD_CONST(HL_GC_CARD_MASK,word),hl_type_mode(word),OAnd);
	ereg entry = OFFSET(table,index,1,0);
	emit_cmp(ctx,LOAD_MEM(entry,0,&hlt_ui8),LOAD_CONST(HL_GC_CARD_OLD,&hlt_ui8),OJNotEq);
	int clean = emit_jump(ctx,true);
	STORE_MEM(entry,0,LOAD_CONST(HL_GC_CARD_DIRTY,&hlt_ui8));
	return clean;
}

/* The guard avoids native calls while no barrier is on (gc.c's hl_gc_write_barrier). This hook does not
 * allocate or introduce a GC safepoint; globals/stack destinations are ignored. `family` is the opcode, which
 * HL_GC_CARDS_TEST_DROP can name to leave its barrier out (gc_write.h). */
static void emit_managed_barrier(emit_ctx *ctx, ereg dst, int offset, int bytes, const char *family) {
	if( hl_gc_write_barrier_dropped(family) ) return;
	if( hl_gc_card_table ) {
		// Young collections (gc_young.c): the card of the first byte stored becomes dirty if it holds an old block. One
		// card is enough, as a young collection follows the whole of an old block on a dirty card.
		int clean = emit_card_mark(ctx,LOAD_CONST_PTR(hl_gc_card_table),dst,offset);
		split_block(ctx);
		patch_jump(ctx,clean);
		return;
	}
	emit_test(ctx,LOAD_MEM(LOAD_CONST_PTR(&hl_gc_write_barrier_active),0,&hlt_i32),OJFalse);
	int skip = emit_jump(ctx,true);
	ereg args[2] = { OFFSET(dst,UNUSED,0,offset), LOAD_CONST(bytes,HL_WSIZE == 8 ? &hlt_i64 : &hlt_i32) };
	emit_native_call(ctx,hl_gc_write_barrier,args,2,&hlt_void);
	split_block(ctx); // Join both the skipped and called paths before reading variables.
	patch_jump(ctx,skip);
}
/* Concurrent marking (gc_concurrent.c): while a mark runs, the value a pointer store overwrites is shaded, so what
 * the mark's snapshot reached stays marked. Only read the overwritten value during a mark.
 * A mark starts and ends with the world stopped. Neither path has a safepoint between the test and store.
 * Young collections turned on at run time (gc_young.c) set the same flag, and a card table: the store's card is marked
 * instead, before the store, which the lack of a safepoint also allows. */
static void emit_young_barrier( emit_ctx *ctx, ereg dst, int offset, int done[2] ) {
	ereg table = LOAD_MEM_PTR(LOAD_CONST_PTR(&hl_gc_card_table),0);
	emit_test(ctx,table,OJNull);
	int concurrent = emit_jump(ctx,true);
	done[0] = emit_card_mark(ctx,table,dst,offset); // most stores: into a new block, or a card dirty already
	// Always taken. An unconditional emit_jump makes this block a predecessor of the next opcode's, but the jump lands
	// within this one, before the store: the values' moves on that edge would be placed where nothing passes.
	emit_test(ctx,table,OJNotNull);
	done[1] = emit_jump(ctx,true);
	patch_jump(ctx,concurrent);
}
static void emit_managed_store(emit_ctx *ctx, ereg dst, int offset, ereg value, hl_type *type, const char *family) {
	if( hl_is_ptr(type) && hl_gc_satb_enabled() ) {
		bool young = hl_gc_young_jit_code();
		emit_test(ctx,LOAD_MEM(LOAD_CONST_PTR(young ? &hl_gc_write_barrier_active : &hl_gc_satb_active),0,&hlt_i32),OJFalse);
		int inactive = emit_jump(ctx,true);
		int marked[2];
		if( young ) emit_young_barrier(ctx,dst,offset,marked);
		ereg old = LOAD_MEM_PTR(dst,offset);
		emit_native_call(ctx,hl_gc_satb_shade,&old,1,&hlt_void);
		split_block(ctx);
		patch_jump(ctx,inactive);
		if( young ) {
			patch_jump(ctx,marked[0]);
			patch_jump(ctx,marked[1]);
		}
		STORE_MEM(dst,offset,value);
		return;
	}
	STORE_MEM(dst,offset,value);
	if( hl_is_ptr(type) ) emit_managed_barrier(ctx,dst,offset,hl_type_size(type),family);
}
static void emit_managed_copy(emit_ctx *ctx, ereg dst, int dst_offset, ereg src, int src_offset, int bytes, hl_type *layout, bool packed, const char *family) {
	(void)layout; (void)packed;
	if( hl_gc_satb_enabled() ) {
		// several words: the call shades them in place before the copy
		bool young = hl_gc_young_jit_code();
		emit_test(ctx,LOAD_MEM(LOAD_CONST_PTR(young ? &hl_gc_write_barrier_active : &hl_gc_satb_active),0,&hlt_i32),OJFalse);
		int skip = emit_jump(ctx,true);
		int marked[2];
		if( young ) emit_young_barrier(ctx,dst,dst_offset,marked);
		ereg args[2] = { OFFSET(dst,UNUSED,0,dst_offset), LOAD_CONST(bytes,HL_WSIZE == 8 ? &hlt_i64 : &hlt_i32) };
		emit_native_call(ctx,hl_gc_write_barrier_pre,args,2,&hlt_void);
		split_block(ctx);
		patch_jump(ctx,skip);
		if( young ) {
			patch_jump(ctx,marked[0]);
			patch_jump(ctx,marked[1]);
		}
		emit_store_size(ctx,dst,dst_offset,src,src_offset,bytes);
		return;
	}
	emit_store_size(ctx,dst,dst_offset,src,src_offset,bytes);
	emit_managed_barrier(ctx,dst,dst_offset,bytes,family);
}

static ereg emit_conv( emit_ctx *ctx, ereg v, emit_mode from, emit_mode to, bool _unsigned ) {
	if( from == to && !_unsigned )
		return emit_gen(ctx,MOV,v,UNUSED,to);
	if( IS_FLOAT(from) != IS_FLOAT(to) )
		return emit_gen_ext(ctx, _unsigned ? CONV_UNSIGNED : CONV, v, UNUSED, to, from);
	return emit_gen_ext(ctx, CONV, v, UNUSED, to, from);
}

static bool dyn_need_type( hl_type *t ) {
	return !(t->kind == HF32 || t->kind == HF64 || t->kind == HI64 || t->kind == HGUID);
}

static void emit_dyn_cast( emit_ctx *ctx, ereg v, hl_type *t, vreg *dst ) {
	hl_type *dt = dst->t;
	if( t->kind == HNULL && t->tparam->kind == dt->kind ) {
		emit_test(ctx, v, OJNotNull);
		int jnot = emit_jump(ctx, true);
		ereg v1 = LOAD_CONST(0,dt);
		STORE(dst, v1);
		int jend = emit_jump(ctx, false);
		patch_jump(ctx, jnot);
		ereg v2 = LOAD_MEM(v,HDYN_VALUE,dt);
		STORE(dst, v2);
		patch_jump(ctx, jend);
		return;
	}
	if( t->kind == HDYN && (dt->kind == HOBJ || dt->kind == HENUM || dt->kind == HARRAY) ) {
		// Fast path: null or exact runtime type match avoids stack spill and C call to hl_dyn_castp.
		STORE(dst, v);
		emit_test(ctx, v, OJNull);
		int jnull = emit_jump(ctx, true);
		emit_cmp(ctx, LOAD_MEM_PTR(v, 0), LOAD_CONST_PTR(dt), OJEq);
		int jmatch = emit_jump(ctx, true);
		ereg st = emit_gen_size(ctx, ALLOC_STACK, HL_WSIZE);
		STORE_MEM(st, 0, v);
		ereg args[3] = { st, LOAD_CONST_PTR(t), LOAD_CONST_PTR(dt) };
		ereg r = emit_native_call(ctx, hl_dyn_castp, args, 3, dt);
		STORE(dst, r);
		patch_jump(ctx, jnull);
		patch_jump(ctx, jmatch);
		return;
	}
	bool need_dyn = dyn_need_type(dt);
	ereg st = emit_gen_size(ctx, ALLOC_STACK, HL_WSIZE);
	STORE_MEM(st, 0, v);
	ereg args[3];
	args[0] = st;
	args[1] = LOAD_CONST_PTR(t);
	if( need_dyn ) args[2] = LOAD_CONST_PTR(dt);
	ereg r = emit_native_call(ctx, get_dyncast(dt), args, need_dyn ? 3 : 2, dt);
	STORE(dst, r);
}

static void emit_opcode( emit_ctx *ctx, hl_opcode *o );

// sizeof(vdynamic) is 16 (checked in hl_emit_alloc): a box in the small Int table is at index << 4.
#define VDYNAMIC_SHIFT 4

// The runtime's small Int boxes (hl_static_ints), read once when the JIT starts.
static vdynamic *jit_static_ints = NULL;

/* Stores in `dst` a new box holding the value of `ra` (null for a null pointer-like value). */
static void emit_box_alloc( emit_ctx *ctx, vreg *ra, vreg *dst ) {
	hl_module *m = ctx->mod;
	hl_jit_alloc_data data;
	if(ctx->jit->cfg.alloc_box && !m->debug && hl_jit_box_prepare(ra->t,&data)) {
		hl_jit_alloc_data *saved = (hl_jit_alloc_data*)hl_malloc(&ctx->jit->galloc,sizeof(data));
		*saved = data;
		einstr *e = emit_instr(ctx,ALLOC_BOXED);
		e->mode = M_PTR; e->value = (uint64)(int_val)saved;
		ereg ret = new_value(ctx);
		STORE_MEM(ret,HDYN_VALUE,LOAD(ra));
		STORE(dst,ret);
		return;
	}
	/* Preserve null pointer-like values as null dynamics instead of typed null payloads. */
	int jnull = -1;
	if( hl_is_ptr(ra->t) ) {
		emit_test(ctx, LOAD(ra), OJNull);
		jnull = emit_jump(ctx, true);
	}
	ereg arg = LOAD_CONST_PTR(ra->t);
	ereg ret = emit_native_call(ctx,hl_alloc_dynamic,&arg,1,&hlt_dyn);
	STORE_MEM(ret,HDYN_VALUE,LOAD(ra));
	STORE(dst, ret);
	if( jnull >= 0 ) {
		int jend = emit_jump(ctx, false);
		patch_jump(ctx, jnull);
		STORE(dst, LOAD_CONST_PTR(NULL));
		patch_jump(ctx, jend);
	}
}

static void remap_phi_reg( emit_ctx *ctx, ereg *r ) {
	if( *r >= 0 || IS_NULL(*r) )
		return;
	tmp_phi *p = GET_PHI(*r);
	while( p->final_id < 0 ) {
		if( p->target >= 0 ) {
			*r = p->target;
			return;
		}
		p = GET_PHI(p->target);
	}
	if( p->final_id == 0 )
		return;
	*r = -p->final_id; // new phis
}

// ALLOC_OBJECT.size_offs records whole words written before the new object can
// be observed. Stay in one block and follow only constants, non-trapping integer
// arithmetic and stores into this exact SSA value. In particular a pre-write
// barrier reads the old field (LOAD_ADDR), which ends the proof.
static void find_initial_stores( emit_ctx *ctx, int start, int end ) {
	int alloc = -1;
	for(int i=start;i<end;i++) {
		einstr *e = ctx->instrs + i;
		if( e->op == ALLOC_OBJECT ) {
			alloc = i;
			continue;
		}
		if( alloc < 0 ) continue;
		if( e->op == LOAD_CONST || (e->op == CONV && e->size_offs == M_I32 && e->mode == M_F64) ) continue;
		if( e->op == BINOP && e->mode == M_I32 ) {
			switch( e->size_offs ) {
			case OAdd: case OSub: case OMul: case OAnd: case OOr: case OXor:
				continue;
			}
		}
		if( e->op == STORE && e->a > 0 && REG_KIND(e->a) == R_VALUE && int_arr_get(ctx->values,e->a) == alloc ) {
			int offset = e->size_offs;
			hl_jit_alloc_data *data = (hl_jit_alloc_data*)(int_val)ctx->instrs[alloc].value;
			if( offset >= HL_WSIZE && offset < data->block && offset % HL_WSIZE == 0
				&& hl_emit_mode_sizes[e->mode] == HL_WSIZE )
				ctx->instrs[alloc].size_offs |= 1 << (offset / HL_WSIZE);
			continue;
		}
		alloc = -1;
	}
}

static void emit_write_block( emit_ctx *ctx, emit_block *b ) {
	jit_ctx *jit = ctx->jit;
	eblock *bl = jit->blocks + b->id;
	bl->start_pos = b->id == 0 ? 0 : b->start_pos;
	bl->end_pos = b->end_pos;
	if( b->has_inline_alloc ) find_initial_stores(ctx,bl->start_pos,bl->end_pos);
	bl->pred_count = blocks_count(b->preds);
	bl->next_count = blocks_count(b->nexts);
	bl->preds = (int*)hl_malloc(&jit->falloc,sizeof(int)*bl->pred_count);
	bl->nexts = (int*)hl_malloc(&jit->falloc,sizeof(int)*bl->next_count);
	for(int i=0;i<bl->pred_count;i++)
		bl->preds[i] = blocks_get(b->preds,i)->id;
	for(int i=0;i<bl->next_count;i++)
		bl->nexts[i] = blocks_get(b->nexts,i)->id;
	// write phis
	{
		for_iter(phi,p,b->phis)
			if( p->final_id >= 0 )
				bl->phi_count++;
	}
	bl->phis = (ephi*)hl_zalloc(&jit->falloc,sizeof(ephi)*bl->phi_count);
	jit->phi_count += bl->phi_count;
	int i = 0;
	for_iter(phi,p,b->phis) {
		if( p->final_id < 0 )
			continue;
		ephi *p2 = bl->phis + i++;
		if( p->final_id == 0 )
			p2->value = p->value;
		else
			p2->value = -p->final_id;
		p2->mode = p->mode;
		p2->nvalues = p->nvals;
		p2->values = (ereg*)hl_malloc(&jit->falloc,sizeof(ereg)*p2->nvalues);
		p2->blocks = (ereg*)hl_malloc(&jit->falloc,sizeof(int)*p2->nvalues);
		// The operands in a stable order, by value then block, whatever order the construction left them in.
		for(int k=1;k<p->nvals;k++) {
			phi_val cur = p->vals[k];
			int j = k;
			while( j > 0 && (p->vals[j-1].value > cur.value || (p->vals[j-1].value == cur.value && p->vals[j-1].from->id > cur.from->id)) ) {
				p->vals[j] = p->vals[j-1];
				j--;
			}
			p->vals[j] = cur;
		}
		for(int k=0;k<p->nvals;k++) {
			ereg v = p->vals[k].value;
			remap_phi_reg(ctx, &v);
			p2->values[k] = v;
			p2->blocks[k] = p->vals[k].from->id;
		}
	}
}

void hl_emit_remap_jumps( emit_ctx *ctx, void *_jumps, einstr *instrs, int *pos_map ) {
	int_arr jumps = *(int_arr*)_jumps;
	int i = 0;
	while( i < int_arr_count(jumps) ) {
		int pos = int_arr_get(jumps,i++);
		int target = int_arr_get(jumps,i++);
		einstr *e = instrs + pos;
		if( e->op == JUMP_TABLE ) {
			int *args = (int*)hl_emit_get_args(ctx, e);
			for(int k=0;k<e->nargs;k++)
				args[k] = pos_map[target + args[k]] - (pos + 1);
		} else
			e->size_offs = pos_map[target] - (pos + 1);
	}
	int_arr_reset((int_arr*)_jumps);
}

// An integer operation whose right operand is a small non-negative constant takes it as an immediate, which saves the
// register and the load; a 32-bit division or remainder by one becomes a multiply (see emit_div_const in the backend).
// 64-bit operations take it for shifts and masks, which the write barrier's card lookup needs: a variable shift has to
// go through CL on x86-64. Done once the function is complete so that a value whose address is taken can be left alone:
// it lives in memory, and a callee may change it through the address, so its original constant no longer describes what a
// later read sees. Negative constants stay in registers because an immediate with the top bit set would look like a phi
// at this stage.
static bool takes_immediate( einstr *e ) {
	bool wide = e->mode == M_PTR; // 64-bit integers too
	if( e->op == CMP )
		return wide || e->mode == M_I32;
	if( e->op != BINOP )
		return false;
	switch( e->size_offs ) {
	case OShl: case OSShr: case OUShr: case OAnd:
		return wide || e->mode == M_I32;
	case OAdd: case OSub: case OMul: case OSDiv: case OSMod: case OOr: case OXor:
		return e->mode == M_I32;
	default:
		return false;
	}
}

static void fold_immediates( emit_ctx *ctx ) {
	int count = ctx->emit_pos;
	unsigned char *address_taken = (unsigned char*)calloc(count, 1);
	if( address_taken == NULL ) return;
	for(int i=0;i<count;i++) {
		einstr *e = ctx->instrs + i;
		if( e->op == ADDRESS && !IS_NULL(e->a) && e->a > 0 && REG_KIND(e->a) == R_VALUE )
			address_taken[int_arr_get(ctx->values,e->a)] = 1;
	}
	for(int i=0;i<count;i++) {
		einstr *e = ctx->instrs + i;
		if( !takes_immediate(e) || IS_NULL(e->b) || e->b <= 0 || REG_KIND(e->b) != R_VALUE )
			continue;
		int def = int_arr_get(ctx->values,e->b);
		einstr *c = ctx->instrs + def;
		if( c->op == LOAD_CONST && !address_taken[def] && c->value < (1<<20) )
			e->b = MK_CONST((int)c->value);
	}
	free(address_taken);
}
void hl_emit_flush( jit_ctx *jit ) {
	emit_ctx *ctx = jit->emit;
	if( ctx->flushed ) return;
	ctx->flushed = true;
	ctx->pos_map[ctx->fun->nops] = ctx->emit_pos;
	ctx->current_block->end_pos = ctx->emit_pos;
	if( jit->cfg.imm_folding )
		fold_immediates(ctx);
	hl_emit_remap_jumps(ctx,&ctx->jump_regs, ctx->instrs, ctx->pos_map);
	jit->instrs = ctx->instrs;
	jit->instr_count = ctx->emit_pos;
	jit->emit_pos_map = ctx->pos_map;
	jit->phi_count = 0;
	jit->block_count = ctx->current_block->id + 1;
	jit->blocks = hl_zalloc(&jit->falloc,sizeof(eblock) * jit->block_count);
	jit->value_count = int_arr_count(ctx->values);
	jit->values_writes = ctx->values.values;
	jit->track_count = int_arr_count(ctx->values_track) >> 1;
	jit->values_track = ctx->values_track.values;
	jit->live_ends_count = int_arr_count(ctx->live_ends) >> 1;
	jit->live_ends = ctx->live_ends.values;
	for_iter(blocks,b,ctx->blocks)
		emit_write_block(ctx,b);
	{
		eblock *cur_loop = NULL;
		int *mark = (int*)hl_zalloc(&jit->falloc,sizeof(int) * jit->block_count);
		int *stack = (int*)hl_malloc(&jit->falloc,sizeof(int) * jit->block_count);
		for(int b=0;b<jit->block_count;b++) {
			eblock *bl = jit->blocks + b;
			while( cur_loop != NULL && bl->start_pos > cur_loop->loop_end )
				cur_loop = cur_loop->loop_parent;
			int new_loop_end = -1;
			for(int k=0;k<bl->pred_count;k++) {
				eblock *pred = jit->blocks + bl->preds[k];
				if( pred->start_pos < bl->start_pos )
					continue;
				// A back edge, from a later block or from the header itself (a loop of one block, which a conditional jump
				// back to its own start makes). The loop is every block that reaches its source without passing the header,
				// and blocks can be laid out past the source (the body of an inner loop, say), so take the furthest end.
				int stamp = b * jit->block_count + k + 1, top = 0;
				mark[bl->preds[k]] = stamp;
				stack[top++] = bl->preds[k];
				while( top > 0 ) {
					eblock *member = jit->blocks + stack[--top];
					if( member->end_pos - 1 > new_loop_end )
						new_loop_end = member->end_pos - 1;
					if( member == bl )
						continue;
					for(int j=0;j<member->pred_count;j++) {
						int from = member->preds[j];
						if( from == b || mark[from] == stamp )
							continue;
						mark[from] = stamp;
						stack[top++] = from;
					}
				}
			}
			if( new_loop_end > 0 ) {
				bl->loop_end = new_loop_end;
				bl->loop_parent = cur_loop;
				cur_loop = bl;
			} else {
				bl->loop_end = 0;
				bl->loop_parent = cur_loop;
			}
		}
	}
}

void hl_emit_reg_iter( jit_ctx *jit, einstr *e, void *ctx, void (*iter_reg)( void *, ereg * ) ) {
	switch( e->op ) {
	case CALL_REG:
		iter_reg(ctx,&e->a);
	case CALL_FUN:
	case CALL_PTR:
		{
			int i;
			ereg *args = hl_emit_get_args(jit->emit, e);
			for(i=0;i<e->nargs;i++)
				iter_reg(ctx, args + i);
		}
		break;
	case LOAD_CONST:
	case ALLOC_OBJECT:
	case ALLOC_BOXED:
	case PUSH_CONST:
	case PUSH_ADDR:
		// skip
		break;
	default:
		if( !IS_NULL(e->a) ) {
			iter_reg(ctx,&e->a);
			if( !IS_NULL(e->b) )
				iter_reg(ctx,&e->b);
		}
		break;
	}
}

/** The registers an instruction other than a call reads, and how many. */
int hl_emit_get_regs( einstr *e, ereg *regs[2] ) {
	int k = 0;
	switch( e->op ) {
	case CALL_REG:
	case CALL_FUN:
	case CALL_PTR:
		jit_assert();
		break;
	case LOAD_CONST:
	case ALLOC_OBJECT:
	case ALLOC_BOXED:
	case PUSH_CONST:
	case PUSH_ADDR:
		// skip
		break;
	default:
		if( !IS_NULL(e->a) ) {
			regs[k++] = &e->a;
			if( !IS_NULL(e->b) )
				regs[k++] = &e->b;
		}
		break;
	}
	return k;
}

static void hl_emit_clean_phis( emit_ctx *ctx ) {
	for(int i=0;i<ctx->phi_count;i++) {
		tmp_phi *p = ctx->phis[i];
		tmp_phi *cur = p;
		ereg r;
		while( true ) {
			cur->opt = false;
			r = optimize_phi_rec(ctx,cur);
			if( r >= 0 || r == cur->value ) break;
			cur = GET_PHI(r);
		}
		p->target = r;
	}
	int new_phis = 0;
	for(int i=0;i<ctx->phi_count;i++) {
		tmp_phi *p = ctx->phis[i];
		if( p->target == p->value )
			p->final_id = ++new_phis;
		else
			p->final_id = -1;
	}
	for(int i=0;i<ctx->emit_pos;i++)
		hl_emit_reg_iter(ctx->jit, ctx->instrs + i, ctx, (void*)remap_phi_reg);
	// The tracked values and the debug live ends name values too: a phi there must be renamed as in the instructions, or it
	// indexes past the phis that remain.
	for(int i=1;i<int_arr_count(ctx->values_track);i+=2)
		remap_phi_reg(ctx, ctx->values_track.values + i);
	for(int i=0;i<int_arr_count(ctx->live_ends);i+=2)
		remap_phi_reg(ctx, ctx->live_ends.values + i);
}

static int function_name_hash( hl_module *m, int fid, jit_shared *shared, bool prepare ) {
	if( shared && shared->name_hashes[fid] ) return shared->name_hashes[fid];
	const uchar *name = fun_field_name(m->code->functions + fid);
	int hash = name == NULL ? 0 : hl_hash_gen(name, true);
	if( prepare ) shared->name_hashes[fid] = hash;
	return hash;
}

/*
	The hashed name a failed null check reports: the field, method or length the code goes on to read from the register it
	checks, 0 when it is not known. With `prepare`, before the functions are compiled, it fills `shared` with the hashes.
*/
static int null_check_name( hl_module *m, hl_function *fun, int op_pos, jit_shared *shared, bool prepare ) {
	hl_opcode *o = fun->ops + op_pos;
	hl_opcode *next = o + 1;
	hl_type *t = fun->regs[o->p1];
	// skip const and operation between nullcheck and access
	while( (next < fun->ops + fun->nops - 1) && (next->op >= OInt && next->op <= ODecr) ) {
		next++;
	}
	if( (next->op == OField && next->p2 == o->p1) || (next->op == OSetField && next->p1 == o->p1) ) {
		int fid = next->op == OField ? next->p3 : next->p2;
		hl_obj_field *f = NULL;
		if( t->kind == HOBJ || t->kind == HSTRUCT )
			f = hl_obj_field_fetch(t, fid);
		else if( t->kind == HVIRTUAL )
			f = t->virt->fields + fid;
		if( f == NULL ) jit_assert();
		return f->hashed_name;
	}
	if( (next->op >= OCall1 && next->op <= OCallN) && next->p3 == o->p1 ) {
		int fid = next->p2 < 0 ? -1 : m->functions_indexes[next->p2];
		return fid >= 0 && fid < m->code->nfunctions ? function_name_hash(m, fid, shared, prepare) : 0;
	}
	if( next->op == OArraySize && next->p2 == o->p1 ) {
		// An array's size is its `length` field in Haxe, which a null access names.
		if( shared && shared->length_hash ) return shared->length_hash;
		int hash = hl_hash_gen(USTR("length"), true);
		if( prepare ) shared->length_hash = hash;
		return hash;
	}
	return 0;
}

static void emit_null_checks( emit_ctx *ctx ) {
	int count = int_arr_count(ctx->null_checks);
	for(int i=0;i<count;i+=2) {
		int jthrow = int_arr_get(ctx->null_checks,i);
		int hashed_name = int_arr_get(ctx->null_checks,i+1);
		// like patch_jump, but the block was not split at the jump so it may still be the current one
		emit_block *from = find_block_at(ctx, jthrow);
		if( !from ) jit_assert();
		bool after_block = ctx->current_block->start_pos == ctx->emit_pos-1;
		ctx->instrs[jthrow].size_offs = ctx->emit_pos - (after_block?1:0) - (jthrow + 1);
		if( !after_block && !split_block(ctx) ) jit_assert();
		block_add_pred(ctx, ctx->current_block, from);
		if( hashed_name ) {
			einstr *e = emit_instr(ctx, PUSH_CONST);
			e->mode = M_PTR;
			e->value = hashed_name;
		}
		einstr *e = emit_instr(ctx, PUSH_ADDR);
		e->mode = M_PTR;
		e->size_offs = jthrow - (ctx->emit_pos - 1);
		emit_native_call(ctx, hashed_name ? (void*)hl_jit_null_field_access : (void*)hl_null_access, NULL, 0, NULL);
	}
}


static void mark_reg_if_valid( unsigned char *slot_bad, int nregs, int r ) {
	if( r >= 0 && r < nregs ) slot_bad[r] = 1;
}

static void mark_op_regs_bad( hl_opcode *o, unsigned char *slot_bad, int nregs ) {
	int fmt = op_operand_fmt[o->op];
	int a = fmt & 0xFF, b = (fmt >> 8) & 0xFF, c = (fmt >> 16) & 0xFF;
	if( a == 1 || a == 2 ) mark_reg_if_valid(slot_bad, nregs, o->p1);
	if( b == 1 || b == 2 ) mark_reg_if_valid(slot_bad, nregs, o->p2);
	if( c == 1 || c == 2 ) mark_reg_if_valid(slot_bad, nregs, o->p3);
	switch( o->op ) {
	case ORefOffset:
		mark_reg_if_valid(slot_bad, nregs, o->p3);
		break;
	case OStructGet:
	case OStructSet:
	case OEnumField:
		mark_reg_if_valid(slot_bad, nregs, o->p2);
		break;
	case OCall2:
		mark_reg_if_valid(slot_bad, nregs, o->p3);
		mark_reg_if_valid(slot_bad, nregs, (int)(int_val)o->extra);
		break;
	case OSelect:
		mark_reg_if_valid(slot_bad, nregs, o->p2);
		mark_reg_if_valid(slot_bad, nregs, o->p3);
		mark_reg_if_valid(slot_bad, nregs, (int)(int_val)o->extra);
		break;
	case OCall3:
		mark_reg_if_valid(slot_bad, nregs, o->p3);
		mark_reg_if_valid(slot_bad, nregs, o->extra[0]);
		mark_reg_if_valid(slot_bad, nregs, o->extra[1]);
		break;
	case OCall4:
		mark_reg_if_valid(slot_bad, nregs, o->p3);
		mark_reg_if_valid(slot_bad, nregs, o->extra[0]);
		mark_reg_if_valid(slot_bad, nregs, o->extra[1]);
		mark_reg_if_valid(slot_bad, nregs, o->extra[2]);
		break;
	case OCallClosure:
		mark_reg_if_valid(slot_bad, nregs, o->p2);
		// fallthrough
	case OCallN:
	case OCallMethod:
	case OCallThis:
	case OMakeEnum:
		for(int k=0;k<o->p3;k++)
			mark_reg_if_valid(slot_bad, nregs, o->extra[k]);
		break;
	default:
		break;
	}
}

/*
 * Detect straight-line unchecked array element accesses emitted as:
 *   ORefData slot, arr ; ORefOffset slot, slot, idx ; OUnref dst, slot  (kind 1)
 *   ORefData slot, arr ; ORefOffset slot, slot, idx ; OSetref slot, val (kind 2)
 * Only fuses when neither interior op is a jump target and `slot` has no reads
 * or writes outside its matched triples, so eliding the intermediate HREF vreg
 * is observationally identical across arbitrary CFGs.
 */
static unsigned char *scan_fused_array_refs( emit_ctx *ctx, hl_function *f, int nargs ) {
	if( ctx->mod->debug || f->nops < 3 ) return NULL;
	bool has_refdata = false;
	for(int i=0;i<f->nops;i++) {
		if( f->ops[i].op == ORefData ) { has_refdata = true; break; }
	}
	if( !has_refdata ) return NULL;

	unsigned char *jump_target = (unsigned char*)hl_zalloc(&ctx->jit->falloc, f->nops);
	unsigned char *triple_head = (unsigned char*)hl_zalloc(&ctx->jit->falloc, f->nops);
	unsigned char *slot_bad = (unsigned char*)hl_zalloc(&ctx->jit->falloc, f->nregs);

	for(int r=0;r<f->nregs;r++) {
		if( r < nargs || R(r)->referenced || f->regs[r]->kind != HREF || f->regs[r]->tparam == NULL )
			slot_bad[r] = 1;
	}
	for(int i=0;i<f->nops;i++) {
		hl_opcode *o = f->ops + i;
		int t = -1;
		switch( o->op ) {
		case OLabel:
			jump_target[i] = 1;
			break;
		case OJTrue: case OJFalse: case OJNull: case OJNotNull:
		case OTrap: case OCleanupTrap:
			t = i + 1 + o->p2;
			if( t >= 0 && t < f->nops ) jump_target[t] = 1;
			break;
		case OJSLt: case OJSGte: case OJSGt: case OJSLte:
		case OJULt: case OJUGte: case OJNotLt: case OJNotGte:
		case OJEq: case OJNotEq:
			t = i + 1 + o->p3;
			if( t >= 0 && t < f->nops ) jump_target[t] = 1;
			break;
		case OJAlways:
			t = i + 1 + o->p1;
			if( t >= 0 && t < f->nops ) jump_target[t] = 1;
			break;
		case OSwitch:
			for(int k=0;k<o->p2;k++) {
				t = i + 1 + o->extra[k];
				if( t >= 0 && t < f->nops ) jump_target[t] = 1;
			}
			break;
		default:
			break;
		}
	}

	bool any = false;
	for(int i=0;i+2<f->nops;i++) {
		hl_opcode *o0 = f->ops + i;
		if( o0->op != ORefData ) continue;
		int slot = o0->p1, arr = o0->p2;
		if( slot < 0 || slot >= f->nregs || slot_bad[slot] || arr == slot ) continue;
		if( f->regs[arr]->kind != HARRAY ) continue;
		if( jump_target[i + 1] || jump_target[i + 2] ) continue;
		hl_opcode *o1 = f->ops + i + 1;
		if( o1->op != ORefOffset || o1->p1 != slot || o1->p2 != slot || o1->p3 == slot ) continue;
		hl_type *elem_t = f->regs[slot]->tparam;
		int scale = hl_type_size(elem_t);
		if( scale != 1 && scale != 2 && scale != 4 && scale != 8 ) continue;
		hl_opcode *o2 = f->ops + i + 2;
		if( o2->op == OUnref && o2->p2 == slot && o2->p1 != slot &&
			hl_type_size(f->regs[o2->p1]) == scale &&
			hl_type_mode(f->regs[o2->p1]) == hl_type_mode(elem_t) ) {
			triple_head[i] = 1;
			any = true;
			i += 2;
		} else if( o2->op == OSetref && o2->p1 == slot && o2->p2 != slot ) {
			triple_head[i] = 2;
			any = true;
			i += 2;
		}
	}
	if( !any ) return NULL;

	for(int i=0;i<f->nops;i++) {
		if( triple_head[i] ) {
			hl_opcode *o2 = f->ops + i + 2;
			mark_reg_if_valid(slot_bad, f->nregs, triple_head[i] == 1 ? o2->p1 : o2->p2);
			i += 2;
			continue;
		}
		mark_op_regs_bad(f->ops + i, slot_bad, f->nregs);
	}

	bool kept = false;
	for(int i=0;i<f->nops;i++) {
		if( triple_head[i] ) {
			if( slot_bad[f->ops[i].p1] ) triple_head[i] = 0;
			else kept = true;
		}
	}
	return kept ? triple_head : NULL;
}

static void emit_fused_array_ref( emit_ctx *ctx, hl_opcode *o0, bool is_set ) {
	hl_opcode *o1 = o0 + 1;
	hl_opcode *o2 = o0 + 2;
	vreg *slot = R(o0->p1);
	vreg *arr = R(o0->p2);
	vreg *idx = R(o1->p3);
	hl_type *elem_t = slot->t->tparam;
	if( !is_set ) {
		vreg *dst = R(o2->p1);
		if( ctx->jit->cfg.inline_arrays && (dst->t->kind == HI32 || dst->t->kind == HF32 || dst->t->kind == HF64 || hl_is_ptr(dst->t)) ) {
			STORE(dst, emit_gen_ext(ctx, BINOP, LOAD(arr), LOAD(idx), hl_type_mode(dst->t), OJitArrayGetUnchecked));
			return;
		}
		ereg data = LOAD_MEM_PTR(LOAD(arr), offsetof(varray, data));
		ereg pos = OFFSET(data, LOAD(idx), hl_type_size(dst->t), 0);
		STORE(dst, LOAD_MEM(pos, HL_WSIZE, dst->t));
	} else {
		vreg *val = R(o2->p2);
		ereg data = LOAD_MEM_PTR(LOAD(arr), offsetof(varray, data));
		ereg pos = OFFSET(data, LOAD(idx), hl_type_size(elem_t), 0);
		emit_managed_store(ctx, pos, HL_WSIZE, LOAD(val), elem_t, "OSetRef");
	}
}

void hl_emit_function( jit_ctx *jit ) {
	emit_ctx *ctx = jit->emit;
	hl_function *f = jit->fun;
	int i;
	ctx->mod = jit->mod;
	ctx->fun = f;
	if( jit->shared ) ctx->next_closure = jit->shared->closures + jit->shared->first_closure[f - jit->mod->code->functions];
	ctx->emit_pos = 0;
	ctx->trap_count = 0;
	ctx->phi_count = 0;
	ctx->current_assign = 0;
	ctx->in_args = false;
	ctx->flushed = false;
	int_arr_free(&ctx->args_data);
	int_arr_free(&ctx->jump_regs);
	int_arr_free(&ctx->values);
	int_arr_free(&ctx->null_checks);
	int_arr_free(&ctx->values_track);
	int_arr_free(&ctx->live_ends);
	int_arr_free(&ctx->debug_live);
	blocks_free(&ctx->blocks);
	int_arr_add(ctx->values,-1);
	ctx->current_block = alloc_block(ctx);
	ctx->current_block->sealed = true;
	ctx->arrival_points = NULL;
	emit_debug("---- begin [%X] ----\n",f->findex);
	if( f->nregs > ctx->max_regs ) {
		free(ctx->vregs);
		ctx->vregs = (vreg*)malloc(sizeof(vreg) * (f->nregs + 1));
		if( ctx->vregs == NULL ) jit_assert();
		for(i=0;i<f->nregs;i++)
			R(i)->id = i;
		ctx->max_regs = f->nregs;
	}

	if( f->nops >= ctx->pos_map_size ) {
		free(ctx->pos_map);
		ctx->pos_map = (int*)malloc(sizeof(int) * (f->nops+1));
		if( ctx->pos_map == NULL ) jit_assert();
		ctx->pos_map_size = f->nops + 1;
	}

	for(i=0;i<f->nregs;i++) {
		vreg *r = R(i);
		r->t = f->regs[i];
		r->write_pos = -1;
		r->writes = NULL;
		r->scope_end = SCOPE_NONE;
		r->referenced = false;
	}
	for(i=0;i<f->nops;i++)
		if( f->ops[i].op == ORef ) R(f->ops[i].p2)->referenced = true;

	emit_gen_size(ctx, BLOCK, 0);
	emit_gen(ctx,ENTER,UNUSED,UNUSED,M_NONE);
	ctx->op_pos = 0;
	// The arguments are read first, as the entry expects; then the homes of referenced registers exist before any store.
	int nargs = f->type->fun->nargs;
	ereg *arg_values = (ereg*)hl_malloc(&ctx->jit->falloc, sizeof(ereg) * (nargs + 1));
	for(i=0;i<nargs;i++)
		arg_values[i] = emit_gen(ctx, LOAD_ARG, UNUSED, UNUSED, hl_type_mode(f->type->fun->args[i]));
	for(i=0;i<f->nregs;i++) {
		vreg *r = R(i);
		r->home = UNUSED;
		if( !r->referenced || r->t->kind == HVOID ) {
			r->referenced = false;
			continue;
		}
		r->home = emit_gen_size(ctx, ALLOC_STACK, HL_WSIZE);
		// An argument's home gets its value below; any other register reads as zero until written, as an unwritten one does.
		if( i >= nargs )
			STORE_MEM(r->home, 0, LOAD_CONST(0, r->t));
	}
	ctx->in_args = true;
	for(i=0;i<nargs;i++) {
		ereg r = arg_values[i];
		STORE(R(i), r);
		// track every argument by its index : the compiler emits no assign for `this`,
		// so assigns cannot be paired with arguments positionally
		int_arr_add(ctx->values_track,-(i+2));
		int_arr_add(ctx->values_track,r);
		if( ctx->mod->debug ) {
			int_arr_add(ctx->live_ends,r);
			int_arr_add(ctx->live_ends,-1);
		}
	}
	ctx->in_args = false;
	// skip the arguments and captures assigns, they are not op positions
	while( ctx->current_assign < f->nassigns && ASSIGN_POS(f,ctx->current_assign) < 0 )
		ctx->current_assign++;

	unsigned char *fused_refs = scan_fused_array_refs(ctx, f, nargs);
	for(int op_pos=0;op_pos<f->nops;op_pos++) {
		ctx->op_pos = op_pos;
		while( ctx->current_assign < f->nassigns && ASSIGN_POS(f,ctx->current_assign) < op_pos )
			ctx->current_assign++;
		if( ctx->emit_pos > 0 && ctx->instrs[ctx->emit_pos-1].op == BLOCK )
			ctx->pos_map[op_pos] = ctx->emit_pos-1;
		else
			ctx->pos_map[op_pos] = ctx->emit_pos;
		if( ctx->arrival_points ) {
			if( ctx->arrival_points->id < op_pos )
				jit_assert();
			while( ctx->arrival_points && ctx->arrival_points->id == op_pos && !split_block(ctx) ) {
				emit_block *b = ctx->arrival_points->ptr;
				for_iter(blocks,bp,ctx->current_block->preds) {
					if( b == bp ) { b = NULL; break; }
				}
				if( b ) block_add_pred(ctx, ctx->current_block, b);
				ctx->arrival_points = ctx->arrival_points->next;
			}
			if( ctx->trap_count && ctx->traps[ctx->trap_count-1].target == ctx->op_pos )
				ctx->trap_count--;
			if( ctx->mod->debug && f->ops[op_pos].op != OLabel && blocks_count(ctx->current_block->preds) > 1 )
				emit_debug_scope_phis(ctx);
		}
		if( fused_refs && fused_refs[op_pos] ) {
			emit_fused_array_ref(ctx, f->ops + op_pos, fused_refs[op_pos] == 2);
			ctx->pos_map[op_pos + 1] = ctx->pos_map[op_pos];
			ctx->pos_map[op_pos + 2] = ctx->pos_map[op_pos];
			op_pos += 2;
			continue;
		}
		emit_opcode(ctx,f->ops + op_pos);
	}
	// emit a break if we're not supposed to reach here : will fix RtlUnwind on windows too.
	if( f->nops == 0 || f->ops[f->nops-1].op != ORet )
		BREAK();
	if( ctx->arrival_points )
		jit_assert();

	emit_null_checks(ctx);
	hl_emit_clean_phis(ctx);
	hl_emit_flush(ctx->jit);
	if( ctx->wait_seal ) jit_assert();
}

void hl_emit_alloc( jit_ctx *jit ) {
	emit_ctx *ctx = (emit_ctx*)malloc(sizeof(emit_ctx));
	if( ctx == NULL ) jit_assert();
	memset(ctx,0,sizeof(emit_ctx));
	ctx->jit = jit;
	jit->emit = ctx;
	if( sizeof(einstr) != 16 ) jit_assert();
	jit_dyn_bool_values[0].t = &hlt_bool;
	jit_dyn_bool_values[1].t = &hlt_bool;
	jit_dyn_bool_values[0].v.b = false;
	jit_dyn_bool_values[1].v.b = true;
	if( sizeof(vdynamic) != (1 << VDYNAMIC_SHIFT) ) jit_assert();
	jit_static_ints = hl_static_ints();
}

void hl_emit_free( jit_ctx *jit ) {
	emit_ctx *ctx = jit->emit;
	free(ctx->vregs);
	free(ctx->instrs);
	free(ctx->phis);
	free(ctx->pos_map);
	free(ctx);
	jit->emit = NULL;
}

/** Hands over the static closures of the functions compiled since the last call, the last one first. */
vclosure *hl_emit_take_closures( jit_ctx *jit ) {
	vclosure *list = jit->emit->closure_list;
	jit->emit->closure_list = NULL;
	return list;
}

/** Adds the static closures of the functions that follow those compiled so far. */
void hl_emit_add_closures( jit_ctx *jit, vclosure *list ) {
	if( list == NULL ) return;
	vclosure *last = list;
	while( last->value ) last = (vclosure*)last->value;
	last->value = jit->emit->closure_list;
	jit->emit->closure_list = list;
}

static void prepare_layout( hl_type *t ) {
	if( t->kind == HOBJ || t->kind == HSTRUCT ) hl_get_obj_rt(t);
}

/*
	Creates what emit_opcode would otherwise create in the module or the runtime as it meets it, in the order it would: the
	layouts of classes, decoded strings, hashed names (whose value depends on the order, as two names can collide) and static
	closures. False when out of memory.
*/
bool hl_emit_prepare( jit_ctx *jit, hl_module *m, jit_shared *s ) {
	hl_code *code = m->code;
	int nclosures = 0;
	s->first_closure = (int*)malloc(sizeof(int) * (code->nfunctions + 1));
	s->name_hashes = (int*)calloc(code->nfunctions + 1, sizeof(int));
	if( s->first_closure == NULL || s->name_hashes == NULL ) return false;
	for(int i=0;i<code->nfunctions;i++) {
		hl_function *f = code->functions + i;
		s->first_closure[i] = nclosures;
		for(int k=0;k<f->nops;k++) {
			hl_opcode *o = f->ops + k;
			switch( o->op ) {
			case OString:
				hl_get_ustring(code,o->p2);
				break;
			case ODynSet:
				hl_hash_gen(hl_get_ustring(code,o->p2),true);
				break;
			case OStaticClosure:
				nclosures++;
				break;
			case ONullCheck:
				null_check_name(m,f,k,s,true);
				break;
			case OJEq: case OJNotEq: case OJSLt: case OJSGte: case OJSLte: case OJSGt:
			case OJULt: case OJUGte: case OJNotLt: case OJNotGte:
			case ONew: case OSetField: case OGetArray: case OGetArrayUnchecked: case OPrefetch:
				prepare_layout(f->regs[o->p1]);
				break;
			case OField:
				prepare_layout(f->regs[o->p2]);
				break;
			case OSetArray: case OSetArrayUnchecked:
				prepare_layout(f->regs[o->p3]);
				break;
			case OGetThis: case OSetThis:
				prepare_layout(f->regs[0]);
				break;
			case OStructGet: case OStructSet:
				prepare_layout(code->types + o->extra[0]);
				break;
			default:
				break;
			}
		}
	}
	if( nclosures ) s->closures = (vclosure*)hl_malloc(&m->ctx.alloc,sizeof(vclosure) * nclosures);
	return true;
}

/*
 * Points the static closures the code made at their functions and lists them in the module. False, with nothing changed,
 * when the list cannot grow: a patch that drops a function checks no stored closure reaches it, these included
 * (`check_patch_guards`), so a closure left off the list would let a patch strand it.
 */
bool hl_emit_final( jit_ctx *jit ) {
	emit_ctx *ctx = jit->emit;
	hl_module *m = jit->mod;
	int count = 0;
	for(vclosure *l = ctx->closure_list; l; l = (vclosure*)l->value) count++;
	if( m->static_closure_count + count > m->static_closure_capacity ) {
		int capacity = m->static_closure_capacity ? m->static_closure_capacity : 64;
		while( capacity < m->static_closure_count + count ) capacity *= 2;
		vclosure **list = (vclosure**)realloc(m->static_closures,sizeof(vclosure*) * capacity);
		if( list == NULL ) return false;
		m->static_closures = list;
		m->static_closure_capacity = capacity;
	}
	vclosure *l = ctx->closure_list;
	while( l ) {
		vclosure *n = (vclosure*)l->value;
		l->value = NULL;
		l->fun = jit->final_code + (int_val)m->functions_ptrs[(int_val)l->fun];
		m->static_closures[m->static_closure_count++] = l;
		l = n;
	}
	ctx->closure_list = NULL;
	return true;
}

static bool seal_block_rec( emit_ctx *ctx, emit_block *b, int target ) {
	if( b->start_pos < target )
		return false;
	if( b->start_pos == target ) {
		b->wait_nexts--;
		block_add_pred(ctx, b, ctx->current_block);
		while( b && b->wait_nexts == 0 && ctx->wait_seal == b ) {
			seal_block(ctx,b);
			b = b->wait_seal_next;
			ctx->wait_seal = b;
		}
		return true;
	}
	for_iter(blocks,p,b->preds)
		if( p->start_pos < b->start_pos && seal_block_rec(ctx,p,target) )
			return true;
	return false;
}

static void register_block_jump( emit_ctx *ctx, int offs, bool cond ) {
	int jidx = ctx->emit_pos;
	emit_gen(ctx, cond ? JCOND : JUMP, UNUSED, UNUSED, 0);
	register_jump(ctx, jidx, offs);
	if( offs < 0 ) {
		int target = ctx->pos_map[ctx->op_pos + 1 + offs];
		emit_block *b = ctx->current_block;
		if( !seal_block_rec(ctx, b, target) ) jit_assert();
	}
}

static void prepare_loop_block( emit_ctx *ctx ) {
	emit_block *b = ctx->current_block;
	// gather all backward jumps to know when the block will be finished
	for(int i=ctx->op_pos+1;i<ctx->fun->nops;i++) {
		hl_opcode *op = &ctx->fun->ops[i];
		int offs = 0;
		switch( op->op ) {
		case OJFalse:
		case OJTrue:
		case OJNotNull:
		case OJNull:
			offs = op->p2;
			break;
		case OJAlways:
			offs = op->p1;
			break;
		case OJEq:
		case OJNotEq:
		case OJSLt:
		case OJSGte:
		case OJSLte:
		case OJSGt:
		case OJULt:
		case OJUGte:
		case OJNotLt:
		case OJNotGte:
			offs = op->p3;
			break;
		default:
			break;
		}
		if( offs < 0 && i + 1 + offs == ctx->op_pos ) {
			emit_debug("  WAIT @%X\n",i);
			b->wait_nexts++;
			if( b->sealed ) {
				b->sealed = false;
				b->loop = b;
				b->wait_seal_next = ctx->wait_seal;
				ctx->wait_seal = b;
			}
		}
	}
}

static void emit_jump_dyn( emit_ctx *ctx, hl_op op, hl_type *at, ereg a, hl_type *bt, ereg b, int offset ) {
	if( at->kind == HDYN || bt->kind == HDYN || at->kind == HFUN || bt->kind == HFUN ) {
		ereg args[2] = { a, b };
		ereg ret = emit_native_call(ctx,hl_dyn_compare,args,2,&hlt_i32);
		if( op == OJSGt || op == OJSGte ) {
			emit_cmp(ctx, ret, LOAD_CONST(hl_invalid_comparison,&hlt_i32), OJEq);
			int jinvalid = emit_jump(ctx, true);
			emit_test(ctx, ret, op);
			register_block_jump(ctx, offset, true);
			patch_jump(ctx, jinvalid);
			return;
		}
		emit_test(ctx, ret, op);
		// continue
	} else switch( at->kind ) {
	case HTYPE:
		{
			// A type is mostly compared with itself (an exact type test): equal pointers decide it, and only types at two
			// addresses take hl_same_type.
			ereg args[2] = { a, b };
			if( op == OJEq ) {
				// if( a == b || hl_same_type(a,b) ) goto
				emit_cmp(ctx,a,b,OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				ereg ret = emit_native_call(ctx,hl_same_type,args,2,&hlt_bool);
				emit_test(ctx, emit_gen_ext(ctx,UNOP,ret,UNUSED,M_I32,ONot), op);
				register_block_jump(ctx,offset,true);
			} else if( op == OJNotEq ) {
				// if( a != b && !hl_same_type(a,b) ) goto
				emit_cmp(ctx,a,b,OJEq);
				int jeq = emit_jump(ctx,true);
				ereg ret = emit_native_call(ctx,hl_same_type,args,2,&hlt_bool);
				emit_test(ctx, emit_gen_ext(ctx,UNOP,ret,UNUSED,M_I32,ONot), op);
				register_block_jump(ctx,offset,true);
				patch_jump(ctx,jeq);
			} else
				jit_assert();
		}
		return;
	case HNULL:
		{
			if( op == OJEq ) {
				// if( a == b || (a && b && a->v == b->v) ) goto
				emit_cmp(ctx,a,b,OJEq);
				register_block_jump(ctx,offset,true);
				emit_test(ctx,a,OJNull);
				int ja = emit_jump(ctx,true);
				emit_test(ctx,b,OJNull);
				int jb = emit_jump(ctx,true);
				hl_type *vt = at->tparam;
				emit_cmp(ctx, LOAD_MEM(a,HDYN_VALUE,vt), LOAD_MEM(b,HDYN_VALUE,vt), OJEq);
				register_block_jump(ctx,offset,true);
				patch_jump(ctx,ja);
				patch_jump(ctx,jb);
			} else if( op == OJNotEq ) {
				// if( a != b && (!a || !b || a->v != b->v) ) goto
				emit_cmp(ctx,a,b,OJEq);
				int jeq = emit_jump(ctx,true);
				emit_test(ctx,a,OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				emit_test(ctx,b,OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				hl_type *vt = at->tparam;
				emit_cmp(ctx, LOAD_MEM(a,HDYN_VALUE,vt), LOAD_MEM(b,HDYN_VALUE,vt), OJNotEq);
				register_block_jump(ctx,offset,true);
				patch_jump(ctx,jeq);
			} else
				jit_assert();
		}
		return;
	case HVIRTUAL:
		if( bt->kind == HOBJ ) {
			if( op == OJEq ) {
				// if( a == b || (a && a->value == b) ) goto
				emit_cmp(ctx, a, b, OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				emit_test(ctx, a, OJNull);
				int jnot = emit_jump(ctx, true);
				emit_cmp(ctx, LOAD_MEM_PTR(a,HL_WSIZE), b, OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				patch_jump(ctx, jnot);
			} else if( op == OJNotEq ) {
				// if( a != b && (!a || a->value != b) ) goto
				emit_cmp(ctx, a, b, OJEq);
				int jsame = emit_jump(ctx, true);
				emit_test(ctx, a, OJNull);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				emit_cmp(ctx, LOAD_MEM_PTR(a,HL_WSIZE), b, OJNotEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				patch_jump(ctx,jsame);
			} else
				jit_assert();
		} else {
			if( op == OJEq ) {
				// if( a == b || (a && b && a->value && a->value == b->value) ) goto
				emit_cmp(ctx, a, b, OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				emit_test(ctx, a, OJNull);
				int ja = emit_jump(ctx, true);
				emit_test(ctx, b, OJNull);
				int jb = emit_jump(ctx, true);
				ereg va = LOAD_MEM_PTR(a,HL_WSIZE);
				emit_test(ctx, va, OJNull);
				int jva = emit_jump(ctx, true);
				ereg vb = LOAD_MEM_PTR(b,HL_WSIZE);
				emit_cmp(ctx, va, vb, OJEq);
				register_block_jump(ctx,offset,true);
				split_block(ctx);
				patch_jump(ctx,ja);
				patch_jump(ctx,jb);
				patch_jump(ctx,jva);
			} else if( op == OJNotEq ) {
				// if( a != b && (!a || !b || !a->value || a->value != b->value) ) goto
				emit_cmp(ctx, a, b, OJEq);
				int jeq1 = emit_jump(ctx, true);
				emit_test(ctx, a, OJNull);
				int ja = emit_jump(ctx, true);
				emit_test(ctx, b, OJNull);
				int jb = emit_jump(ctx, true);
				ereg va = LOAD_MEM_PTR(a,HL_WSIZE);
				emit_test(ctx, va, OJNull);
				int jva = emit_jump(ctx, true);
				ereg vb = LOAD_MEM_PTR(b,HL_WSIZE);
				emit_cmp(ctx, va, vb, OJEq);
				int jeq2 = emit_jump(ctx, true);
				split_block(ctx);
				patch_jump(ctx,ja);
				patch_jump(ctx,jb);
				patch_jump(ctx,jva);
				register_block_jump(ctx,offset,false);
				split_block(ctx);
				patch_jump(ctx,jeq1);
				patch_jump(ctx,jeq2);
			} else
				jit_assert();
		}
		return;
	case HOBJ:
	case HSTRUCT:
		if( bt->kind == HVIRTUAL ) {
			emit_jump_dyn(ctx,op,bt,b,at,a,offset); // inverse
			return;
		}
		if( hl_get_obj_rt(at)->compareFun ) {
			ereg args[] = {a,b};
			switch( op ) {
			case OJEq:
				{
					// if( a == b || (a && b && cmp(a,b) == 0) ) goto
					emit_cmp(ctx,a,b,OJEq);
					int jeq = emit_jump(ctx, true);
					emit_test(ctx,a,OJNull);
					int ja = emit_jump(ctx, true);
					emit_test(ctx,b,OJNull);
					int jb = emit_jump(ctx, true);
					emit_test(ctx, emit_call_fid(ctx,(int)(int_val)at->obj->rt->compareFun,args,2,M_I32),OJNotNull);
					int jcmp = emit_jump(ctx, true);
					patch_jump(ctx, jeq);
					register_block_jump(ctx, offset, false);
					split_block(ctx);
					patch_jump(ctx, ja);
					patch_jump(ctx, jb);
					patch_jump(ctx, jcmp);
				}
				break;
			case OJNotEq:
				{
					// if( a != b && (!a || !b || cmp(a,b) != 0) ) goto
					emit_cmp(ctx,a,b,OJEq);
					add_jump_target(ctx, 0);
					int jeq = emit_jump(ctx, true);
					emit_test(ctx,a,OJEq);
					register_block_jump(ctx,offset,true);
					split_block(ctx);
					emit_test(ctx,b,OJEq);
					register_block_jump(ctx,offset,true);
					split_block(ctx);
					emit_test(ctx, emit_call_fid(ctx,(int)(int_val)at->obj->rt->compareFun,args,2,M_I32),OJNotNull);
					register_block_jump(ctx,offset,true);
					patch_jump(ctx,jeq);
				}
				break;
			default:
				{
					// if( a && b && cmp(a,b) ~op~ 0 ) goto
					emit_test(ctx,a,OJNull);
					int ja = emit_jump(ctx, true);
					emit_test(ctx,b,OJNull);
					int jb = emit_jump(ctx, true);
					emit_cmp(ctx, emit_call_fid(ctx,(int)(int_val)at->obj->rt->compareFun,args,2,M_I32), LOAD_CONST(0,&hlt_i32),op);
					register_block_jump(ctx,offset,true);
					patch_jump(ctx,ja);
					patch_jump(ctx,jb);
				}
				break;
			}
			return;
		}
		// fallthrough
	default:
		emit_cmp(ctx, a, b, op);
		break;
	}
	register_block_jump(ctx, offset, true);
}

static void emit_opcode( emit_ctx *ctx, hl_opcode *o ) {
	vreg *dst = R(o->p1);
	vreg *ra = R(o->p2);
	vreg *rb = R(o->p3);
	hl_module *m = ctx->mod;
#ifdef HL_DEBUG
	int uid = (ctx->fun->findex << 16) | ctx->op_pos;
	__ignore(&uid);
#endif
	switch( o->op ) {
	case OMov:
	case OUnsafeCast:
		STORE(dst, emit_gen(ctx,MOV,LOAD(ra),UNUSED,hl_type_mode(ra->t)));
		break;
	case OInt:
		STORE(dst, LOAD_CONST(m->code->ints[o->p2], dst->t));
		break;
	case OBool:
		STORE(dst, LOAD_CONST(o->p2, &hlt_bool));
		break;
	case ONull:
		STORE(dst, LOAD_CONST(0, dst->t));
		break;
	case OFloat:
		{
			union {
				float f;
				double d;
				uint64 i;
			} v;
			if( dst->t->kind == HF32 ) {
				v.i = 0;
				v.f = (float)m->code->floats[o->p2];
			} else
				v.d = m->code->floats[o->p2];
			STORE(dst, LOAD_CONST(v.i, dst->t));
		}
		break;
	case OString:
		STORE(dst, LOAD_CONST_PTR(hl_get_ustring(m->code,o->p2)));
		break;
	case OBytes:
		{
			char *b = m->code->version >= 5 ? m->code->bytes + m->code->bytes_pos[o->p2] : m->code->strings[o->p2];
			STORE(dst,LOAD_CONST_PTR(b));
		}
		break;
	case OGetGlobal:
		{
			int offs = m->globals_indexes[o->p2];
			STORE(dst, LOAD_MEM(LOAD_CONST_PTR(m->globals_data),offs,dst->t));
		}
		break;
	case OSetGlobal:
		{
			int offs = m->globals_indexes[o->p1];
			emit_managed_store(ctx,LOAD_CONST_PTR(m->globals_data),offs,LOAD(ra),ra->t,"OSetGlobal");
		}
		break;
	case OCall0:
		emit_call_fun(ctx, dst, o->p2, 0, NULL);
		break;
	case OCall1:
		emit_call_fun(ctx, dst, o->p2, 1, &o->p3);
		break;
	case OCall2:
		{
			int args[2] = { o->p3, (int)(int_val)o->extra };
			emit_call_fun(ctx, dst, o->p2, 2, args);
		}
		break;
	case OCall3:
		{
			int args[3] = { o->p3, o->extra[0], o->extra[1] };
			emit_call_fun(ctx, dst, o->p2, 3, args);
		}
		break;
	case OCall4:
		{
			int args[4] = { o->p3, o->extra[0], o->extra[1], o->extra[2] };
			emit_call_fun(ctx, dst, o->p2, 4, args);
		}
		break;
	case OCallN:
		emit_call_fun(ctx, dst, o->p2, o->p3, o->extra);
		break;
	case OSub:
	case OAdd:
	case OMul:
	case OSDiv:
	case OUDiv:
	case OShl:
	case OSShr:
	case OUShr:
	case OAnd:
	case OOr:
	case OXor:
	case OSMod:
	case OUMod:
		{
			ereg va = LOAD(ra);
			ereg vb = LOAD(rb);
			ereg r;
			if( (dst->t->kind == HF32 || dst->t->kind == HF64) && o->op == OSMod ) {
				ereg args[] = {va,vb};
				r = emit_native_call(ctx, dst->t->kind == HF32 ? (void*)fmodf : (void*)fmod, args, 2, dst->t);
			} else {
				r = emit_gen_ext(ctx, BINOP, va, vb, hl_type_mode(dst->t), o->op);
			}
			STORE(dst, r);
		}
		break;
	case ONeg:
		STORE(dst, emit_gen_ext(ctx, UNOP, LOAD(ra), UNUSED, hl_type_mode(dst->t), o->op));
		break;
	case ONot:
		STORE(dst, emit_gen_ext(ctx, UNOP, LOAD(ra), LOAD_CONST(1,&hlt_i32), hl_type_mode(dst->t), OXor));
		break;
	case OJFalse:
	case OJTrue:
	case OJNotNull:
	case OJNull:
		{
			emit_test(ctx, LOAD(dst), o->op);
			register_block_jump(ctx, o->p2, true);
			add_jump_target(ctx, 0);
		}
		break;
	case OJEq:
	case OJNotEq:
	case OJSLt:
	case OJSGte:
	case OJSLte:
	case OJSGt:
	case OJULt:
	case OJUGte:
	case OJNotLt:
	case OJNotGte:
		emit_jump_dyn(ctx,o->op,dst->t,LOAD(dst),ra->t,LOAD(ra),o->p3);
		add_jump_target(ctx, 0);
		break;
	case OJAlways:
		register_block_jump(ctx, o->p1, false);
		if( o->p1 == 0 ) add_jump_target(ctx, 0);
		break;
	case OToDyn:
		if( hl_is_dynamic(ra->t) ) {
			STORE(dst, LOAD(ra));
		} else if( ra->t->kind == HBOOL ) {
			ereg arg = LOAD(ra);
			uint64 cval;
			if( emit_get_reg_const(ctx, ra, arg, &cval) )
				STORE(dst, LOAD_CONST_PTR(hl_emit_dyn_bools[cval ? 1 : 0]));
			else {
				ereg idx = emit_gen_ext(ctx, CONV, arg, UNUSED, M_PTR, M_UI8);
				ereg addr = OFFSET(LOAD_CONST_PTR(hl_emit_dyn_bools), idx, HL_WSIZE, 0);
				STORE(dst, LOAD_MEM_PTR(addr, 0));
			}
		} else if( ra->t->kind == HI32 && !hl_is_flavored(ra->t) ) {
			// A small Int takes its shared box (hl_static_ints, as the runtime's boxing does); a larger one gets a new box.
			ereg arg = LOAD(ra);
			uint64 cval;
			if( emit_get_reg_const(ctx, ra, arg, &cval) ) {
				int v = (int)cval;
				if( (unsigned)(v - HL_STATIC_INT_MIN) < HL_STATIC_INT_COUNT )
					STORE(dst, LOAD_CONST_PTR(&jit_static_ints[v - HL_STATIC_INT_MIN]));
				else
					emit_box_alloc(ctx, ra, dst);
			} else {
				ereg index = emit_gen_ext(ctx, BINOP, arg, LOAD_CONST(-HL_STATIC_INT_MIN,&hlt_i32), M_I32, OAdd);
				emit_cmp(ctx, index, LOAD_CONST(HL_STATIC_INT_COUNT,&hlt_i32), OJUGte);
				int jlarge = emit_jump(ctx, true);
				ereg offset = emit_gen_ext(ctx, BINOP, index, LOAD_CONST(VDYNAMIC_SHIFT,&hlt_i32), M_I32, OShl);
				STORE(dst, OFFSET(LOAD_CONST_PTR(jit_static_ints), emit_conv(ctx, offset, M_I32, M_PTR, false), 1, 0));
				int jend = emit_jump(ctx, false);
				patch_jump(ctx, jlarge);
				emit_box_alloc(ctx, ra, dst);
				patch_jump(ctx, jend);
			}
		} else
			emit_box_alloc(ctx, ra, dst);
		break;
	case OToSFloat:
	case OToInt:
	case OToUFloat:
		STORE(dst, emit_conv(ctx,LOAD(ra),hl_type_mode(ra->t),hl_type_mode(dst->t), o->op == OToUFloat));
		break;
	case ORet:
		emit_gen(ctx, RET, dst->t->kind == HVOID ? UNUSED : LOAD(dst), 0, M_NORET);
		patch_instr_mode(ctx, hl_type_mode(dst->t));
		break;
	case OIncr:
	case ODecr:
		STORE(dst, emit_gen_ext(ctx,UNOP,LOAD(dst),UNUSED,hl_type_mode(dst->t),o->op));
		break;
	case ONew:
		if(ctx->jit->cfg.alloc_inline && !m->debug) {
			hl_jit_alloc_data data;
			if(hl_jit_alloc_prepare(dst->t,&data)) {
				hl_jit_alloc_data *saved = (hl_jit_alloc_data*)hl_malloc(&ctx->jit->galloc,sizeof(data));
				*saved = data;
				ctx->current_block->has_inline_alloc = true;
				einstr *e = emit_instr(ctx,ALLOC_OBJECT);
				e->mode = M_PTR; e->value = (uint64)(int_val)saved;
				STORE(dst,new_value(ctx));
				break;
			}
		}
		{
			ereg arg = UNUSED;
			void *allocFun = NULL;
			int nargs = 1;
			switch( dst->t->kind ) {
			case HOBJ:
			case HSTRUCT:
				allocFun = hl_alloc_obj;
				break;
			case HDYNOBJ:
				allocFun = hl_alloc_dynobj;
				nargs = 0;
				break;
			case HVIRTUAL:
				allocFun = hl_alloc_virtual;
				break;
			default:
				jit_assert();
			}
			if( nargs ) arg = LOAD_CONST_PTR(dst->t);
			STORE(dst, emit_native_call(ctx,allocFun,&arg,nargs,dst->t));
		}
		break;
	case OInstanceClosure:
		{
			ereg args[3];
			args[0] = LOAD_CONST_PTR(m->code->functions[m->functions_indexes[o->p2]].type);
			if( m->staging_patch )
				args[1] = LOAD_MEM_PTR(LOAD_CONST_PTR(m->functions_ptrs), o->p2 * HL_WSIZE);
			else {
				einstr *e = emit_instr(ctx, LOAD_FUN);
				e->mode = M_PTR;
				e->size_offs = o->p2;
				args[1] = new_value(ctx);
			}
			args[2] = LOAD(rb);
			STORE(dst, emit_native_call(ctx,hl_alloc_closure_ptr,args,3,dst->t));
		}
		break;
	case OVirtualClosure:
		{
			hl_type *t = NULL;
			hl_type *ot = ra->t;
			while( t == NULL ) {
				int i;
				for(i=0;i<ot->obj->nproto;i++) {
					hl_obj_proto *pp = ot->obj->proto + i;
					if( pp->pindex == o->p3 ) {
						t = m->code->functions[m->functions_indexes[pp->findex]].type;
						break;
					}
				}
				ot = ot->obj->super;
			}
			ereg args[3];
			ereg obj = LOAD(ra);
			args[0] = LOAD_CONST_PTR(t);
			args[1] = LOAD_OBJ_METHOD(obj,o->p3);
			args[2] = obj;
			STORE(dst, emit_native_call(ctx,hl_alloc_closure_ptr,args,3,dst->t));
		}
		break;
	case OCallClosure:
		if( ra->t->kind == HDYN ) {
			int i;
			ereg st = emit_gen_size(ctx, ALLOC_STACK, o->p3 * HL_WSIZE);
			for(i=0;i<o->p3;i++) {
				vreg *r = R(o->extra[i]);
				if( !hl_is_dynamic(r->t) ) jit_assert();
				STORE_MEM(st,i*HL_WSIZE,LOAD(r));
			}
			ereg args[3];
			args[0] = LOAD(ra);
			args[1] = st;
			args[2] = LOAD_CONST(o->p3,&hlt_i32);
			emit_dyn_cast(ctx,emit_native_call(ctx,hl_dyn_call,args,3,dst->t),ra->t,dst);
		} else {
			ereg r = LOAD(ra);
			ereg *args = get_tmp_args(ctx,o->p3+1);
			// Code for if( c->hasValue ) c->fun(c->value,args) else c->fun(args)
			ereg has = LOAD_MEM(r,HL_WSIZE*2,&hlt_i32);
			emit_test(ctx, has, OJNull);
			int jidx = emit_jump(ctx, true);
			int i;
			args[0] = LOAD_MEM_PTR(r,HL_WSIZE * 3);
			for(i=0;i<o->p3;i++)
				args[i+1] = LOAD(R(o->extra[i]));
			ereg v1 = emit_dyn_call(ctx,LOAD_MEM_PTR(r,HL_WSIZE),args,o->p3 + 1,dst->t);
			STORE(dst, v1);
			int jend = emit_jump(ctx, false);
			patch_jump(ctx, jidx);
			for(i=0;i<o->p3;i++)
				args[i] = LOAD(R(o->extra[i]));
			ereg v2 = emit_dyn_call(ctx,LOAD_MEM_PTR(r,HL_WSIZE),args,o->p3,dst->t);
			STORE(dst, v2);
			patch_jump(ctx, jend);
		}
		break;
	case OStaticClosure:
		{
			if( m->staging_patch ) {
				ereg args[2];
				int fidx = m->functions_indexes[o->p2];
				args[0] = LOAD_CONST_PTR(fidx >= m->code->nfunctions ? m->code->natives[fidx - m->code->nfunctions].t : m->code->functions[fidx].type);
				args[1] = LOAD_MEM_PTR(LOAD_CONST_PTR(m->functions_ptrs), o->p2 * HL_WSIZE);
				STORE(dst, emit_native_call(ctx,hl_alloc_closure_void,args,2,dst->t));
			} else {
				vclosure *c = alloc_static_closure(ctx,o->p2);
				STORE(dst, LOAD_CONST_PTR(c));
			}
		}
		break;
	case OField:
		{
			switch( ra->t->kind ) {
			case HOBJ:
			case HSTRUCT:
				{
					hl_runtime_obj *rt = hl_get_obj_rt(ra->t);
					ereg r = LOAD(ra);
					if( dst->t->kind == HSTRUCT ) {
						hl_type *ft = hl_obj_field_fetch(ra->t,o->p3)->t;
						if( ft->kind == HPACKED ) {
							STORE(dst,OFFSET(r, UNUSED, 0, rt->fields_indexes[o->p3]));
							break;
						}
					}
					STORE(dst, emit_load_field(ctx,r,rt->fields_indexes[o->p3],hl_obj_field_fetch(ra->t,o->p3)->t,dst->t));
				}
				break;
			case HVIRTUAL:
				// code for : if( hl_vfields(o)[f] ) r = *hl_vfields(o)[f]; else r = hl_dyn_get(o,hash(field),vt)
				{
					ereg obj = LOAD(ra);
					ereg field = LOAD_MEM_PTR(obj,sizeof(vvirtual)+HL_WSIZE*o->p3);
					emit_test(ctx, field, OJNull);
					int jidx = emit_jump(ctx, true);
					ereg v1 = LOAD_MEM(field,0,dst->t);
					STORE(dst, v1);
					int jend = emit_jump(ctx, false);
					patch_jump(ctx, jidx);
					bool need_type = dyn_need_type(dst->t);
					ereg args[3];
					args[0] = obj;
					args[1] = LOAD_CONST(ra->t->virt->fields[o->p3].hashed_name,&hlt_i32);
					if( need_type ) args[2] = LOAD_CONST_PTR(dst->t);
					ereg v2 = emit_native_call(ctx,get_dynget(dst->t),args,need_type?3:2,dst->t);
					STORE(dst, v2);
					patch_jump(ctx, jend);
				}
				break;
			default:
				jit_assert();
				break;
			}
		}
		break;
	case OSetField:
		{
			switch( dst->t->kind ) {
			case HOBJ:
			case HSTRUCT:
				{
					ereg obj = LOAD(dst);
					ereg val = LOAD(rb);
					hl_runtime_obj *rt = hl_get_obj_rt(dst->t);
					int field_pos = rt->fields_indexes[o->p2];
					if( rb->t->kind == HSTRUCT ) {
						hl_type *ft = hl_obj_field_fetch(dst->t,o->p2)->t;
						if( ft->kind == HPACKED ) {
							emit_managed_copy(ctx,obj,field_pos,val,0,hl_get_obj_rt(ft->tparam)->size,ft->tparam,true,"OSetField");
							break;
						}
					}
					emit_managed_store(ctx,obj,field_pos,val,hl_obj_field_fetch(dst->t,o->p2)->t,"OSetField");
				}
				break;
			case HVIRTUAL:
				// code for : if( hl_vfields(o)[f] ) *hl_vfields(o)[f] = v; else hl_dyn_set(o,hash(field),vt,v)
				{
					ereg obj = LOAD(dst);
					ereg val = LOAD(rb);
					ereg field = LOAD_MEM_PTR(obj,sizeof(vvirtual)+HL_WSIZE*o->p2);
					emit_test(ctx, field, OJNull);
					int jidx = emit_jump(ctx, true);
					emit_managed_store(ctx,field,0,val,dst->t->virt->fields[o->p2].t,"OSetField");
					int jend = emit_jump(ctx, false);
					patch_jump(ctx, jidx);
					bool need_type = dyn_need_type(rb->t);
					ereg args[4];
					args[0] = obj;
					args[1] = LOAD_CONST(dst->t->virt->fields[o->p2].hashed_name,&hlt_i32);
					if( need_type ) {
						args[2] = LOAD_CONST_PTR(rb->t);
						args[3] = val;
					} else {
						args[2] = val;
					}
					emit_native_call(ctx,get_dynset(rb->t),args,need_type?4:3,dst->t);
					patch_jump(ctx, jend);
				}
				break;
			default:
				jit_assert();
				break;
			}
		}
		break;
	case OGetThis:
		{
			vreg *r = R(0);
			ereg obj = LOAD(r);
			hl_runtime_obj *rt = hl_get_obj_rt(r->t);
			int field_pos = rt->fields_indexes[o->p2];
			if( dst->t->kind == HSTRUCT ) {
				hl_type *ft = hl_obj_field_fetch(r->t,o->p2)->t;
				if( ft->kind == HPACKED ) {
					STORE(dst, OFFSET(obj, UNUSED, 0, field_pos));
					break;
				}
			}
			STORE(dst, emit_load_field(ctx, obj, field_pos, hl_obj_field_fetch(r->t,o->p2)->t, dst->t));
		}
		break;
	case OSetThis:
		{
			vreg *r = R(0);
			ereg obj = LOAD(r);
			ereg val = LOAD(ra);
			hl_runtime_obj *rt = hl_get_obj_rt(r->t);
			int field_pos = rt->fields_indexes[o->p1];
			if( ra->t->kind == HSTRUCT ) {
				hl_type *ft = hl_obj_field_fetch(r->t,o->p1)->t;
				if( ft->kind == HPACKED ) {
					emit_managed_copy(ctx,obj,field_pos,val,0,hl_get_obj_rt(ft->tparam)->size,ft->tparam,true,"OSetThis");
					break;
				}
			}
			emit_managed_store(ctx,obj,field_pos,val,hl_obj_field_fetch(r->t,o->p1)->t,"OSetThis");
		}
		break;
	case OCallThis:
		{
			int i;
			int nargs = o->p3 + 1;
			ereg obj = LOAD(R(0));
			ereg *args = get_tmp_args(ctx, nargs);
			args[0] = obj;
			for(i=1;i<nargs;i++)
				args[i] = LOAD(R(o->extra[i-1]));
			ereg fun = LOAD_OBJ_METHOD(obj, o->p2);
			STORE(dst, emit_dyn_call(ctx,fun,args,nargs,dst->t));
		}
		break;
	case OCallMethod:
		{
			vreg *r = R(o->extra[0]);
			ereg obj = LOAD(r);
			switch( r->t->kind ) {
			case HOBJ:
				{
					int i;
					int nargs = o->p3;
					ereg *args = get_tmp_args(ctx, nargs);
					for(i=0;i<nargs;i++)
						args[i] = LOAD(R(o->extra[i]));
					ereg fun = LOAD_OBJ_METHOD(obj, o->p2);
					STORE(dst, emit_dyn_call(ctx,fun,args,nargs,dst->t));
				}
				break;
			case HVIRTUAL:
				// code for : if( (fun=hl_vfields(o)[f]) ) dst = fun(o->value,args...); else dst = hl_dyn_call_obj(o->value,ft,field,args,&ret)
				{
					vreg *_o = R(o->extra[0]);
					ereg obj = LOAD(_o);
					ereg fun = LOAD_MEM_PTR(obj,sizeof(vvirtual)+HL_WSIZE*o->p2);
					emit_test(ctx, fun, OJNull);
					int jidx = emit_jump(ctx, true);

					int nargs = o->p3;
					ereg *args = get_tmp_args(ctx, nargs);
					int i;
					args[0] = LOAD_MEM_PTR(obj,HL_WSIZE);
					for(i=1;i<nargs;i++)
						args[i] = LOAD(R(o->extra[i]));
					ereg v1 = emit_dyn_call(ctx,fun,args,nargs,dst->t);
					STORE(dst, v1);

					int jend = emit_jump(ctx, false);
					patch_jump(ctx, jidx);

					nargs = o->p3 - 1;
					ereg eargs = nargs == 0 ? LOAD_CONST_PTR(NULL) : emit_gen_size(ctx, ALLOC_STACK, nargs * HL_WSIZE);
					for(i=0;i<nargs;i++) {
						vreg *r = R(o->extra[i+1]);
						if( hl_is_ptr(r->t) )
							STORE_MEM(eargs,i*HL_WSIZE,LOAD(r));
						else
							STORE_MEM(eargs,i*HL_WSIZE,emit_gen(ctx, ADDRESS, LOAD(r), UNUSED, M_PTR));
					}
					bool need_dyn = !hl_is_ptr(dst->t) && dst->t->kind != HVOID;
					ereg edyn = need_dyn ? emit_gen_size(ctx, ALLOC_STACK, sizeof(vdynamic)) : LOAD_CONST_PTR(NULL);

					args = get_tmp_args(ctx, 5);
					args[0] = LOAD_MEM_PTR(obj,HL_WSIZE);
					args[1] = LOAD_CONST_PTR(_o->t->virt->fields[o->p2].t);
					args[2] = LOAD_CONST(_o->t->virt->fields[o->p2].hashed_name,&hlt_i32);
					args[3] = eargs;
					args[4] = edyn;

					ereg v2 = emit_native_call(ctx, hl_dyn_call_obj, args, 5, &hlt_bytes);
					if( need_dyn )
						STORE(dst, LOAD_MEM(edyn,HDYN_VALUE,dst->t));
					else
						STORE(dst, v2);
					patch_jump(ctx, jend);
				}
				break;
			default:
				jit_assert();
				break;
			}
		}
		break;
	case OThrow:
	case ORethrow:
		{
			ereg arg = LOAD(dst);
			emit_native_call(ctx, o->op == OThrow ? hl_throw : hl_rethrow, &arg, 1, NULL);
		}
		break;
	case OLabel:
		split_block(ctx);
		prepare_loop_block(ctx);
		if( ctx->mod->debug && (!ctx->current_block->sealed || blocks_count(ctx->current_block->preds) > 1) )
			emit_debug_scope_phis(ctx);
		break;
	case OGetI8:
	case OGetI16:
	case OGetMem:
		{
			hl_type *size_t = o->op == OGetI8 ? &hlt_ui8 : o->op == OGetI16 ? &hlt_ui16 : dst->t;
			ereg offs = OFFSET(LOAD(ra),LOAD(rb),1,0);
			ereg val = emit_load_mem(ctx, offs, 0, size_t, dst->t);
			STORE(dst, val);
		}
		break;
	case OSetI8:
	case OSetI16:
	case OSetMem:
		{
			ereg offs = OFFSET(LOAD(dst), LOAD(ra),1,0);
			ereg val = LOAD(rb);
			// A pointer stored by address (a field of a structure value inside an array or a raw block) is a heap store like any other.
			if( o->op == OSetMem ) emit_managed_store(ctx, offs, 0, val, rb->t,"OSetMem");
			else {
				STORE_MEM(offs, 0, val);
				patch_instr_mode(ctx, o->op == OSetI8 ? M_UI8 : M_UI16);
			}
		}
		break;
	case OType:
		STORE(dst, LOAD_CONST_PTR(m->code->types + o->p2));
		break;
	case OStructGet:
	case OStructSet:
		// code for : if( o && o->t == record ) r = o.field (o.field = v); else r = f(o, name) (f(o, name, v))
		// A field of a Haxeon structure value: in place when its object is exactly the shape's record, else through the reader
		// or writer p3, which handles null and any other object. Get: p1 dst, p2 object; set: p1 object, p2 value.
		{
			hl_type *record = m->code->types + o->extra[0];
			// The test reads the object's type at offset 0, which a class has and a struct does not.
			if( record->kind != HOBJ ) jit_error("OStructGet/OStructSet on a type that is not a class");
			hl_obj_field *field = hl_obj_field_fetch(record, o->extra[1]);
			if( field == NULL ) jit_error("OStructGet/OStructSet field out of range");
			hl_runtime_obj *rt = hl_get_obj_rt(record);
			hl_type *ft = field->t;
			int field_pos = rt->fields_indexes[o->extra[1]];
			bool set = o->op == OStructSet;
			ereg obj = LOAD(set ? dst : ra);
			ereg val = set ? LOAD(ra) : UNUSED;
			emit_test(ctx, obj, OJNull);
			int jnull = emit_jump(ctx, true);
			emit_cmp(ctx, LOAD_MEM_PTR(obj, 0), LOAD_CONST_PTR(record), OJNotEq);
			int jother = emit_jump(ctx, true);
			if( set )
				emit_managed_store(ctx, obj, field_pos, val, ft, "OStructSet");
			else
				STORE(dst, emit_load_field(ctx, obj, field_pos, ft, dst->t));
			int jend = emit_jump(ctx, false);
			patch_jump(ctx, jnull);
			patch_jump(ctx, jother);
			ereg args[3];
			args[0] = obj;
			args[1] = LOAD_MEM(LOAD_CONST_PTR(m->globals_data), m->globals_indexes[o->extra[2]], m->code->globals[o->extra[2]]);
			if( set ) {
				args[2] = val;
				emit_call_fid(ctx, o->p3, args, 3, M_VOID);
			} else
				STORE(dst, emit_call_fid(ctx, o->p3, args, 2, hl_type_mode(dst->t)));
			patch_jump(ctx, jend);
		}
		break;
	case OGetType:
		{
			ereg r = LOAD(ra);
			emit_test(ctx, r, OJNotNull);
			int jidx = emit_jump(ctx, true);
			ereg v1 = LOAD_CONST_PTR(&hlt_void);
			STORE(dst,v1);
			int jend = emit_jump(ctx, false);
			patch_jump(ctx, jidx);
			ereg v2 = LOAD_MEM_PTR(r,0);
			STORE(dst,v2);
			patch_jump(ctx, jend);
		}
		break;
	case OGetArray:
		{
			if( ra->t->kind == HABSTRACT ) {
				int osize;
				bool isPtr = dst->t->kind != HOBJ && dst->t->kind != HSTRUCT;
				if( isPtr )
					osize = HL_WSIZE; // a pointer into the carray
				else {
					hl_runtime_obj *rt = hl_get_obj_rt(dst->t);
					osize = rt->size; // a mem offset into it
				}
				ereg pos = (osize <= 8 && ((osize - 1) & osize) == 0) ? OFFSET(LOAD(ra), LOAD(rb), osize, 0) : OFFSET(LOAD(ra), emit_gen_ext(ctx,BINOP,LOAD(rb),MK_CONST(osize),M_I32,OMul),1,0);
				ereg val = isPtr ? LOAD_MEM_PTR(pos,0) : pos;
				STORE(dst, val);
			} else {
				ereg check_args[2] = { LOAD(ra), LOAD(rb) };
				ereg data;
				if( ctx->jit->cfg.inline_arrays ) {
					if( dst->t->kind == HI32 || dst->t->kind == HF64 || hl_is_ptr(dst->t) ) {
						STORE(dst,emit_gen_ext(ctx,BINOP,check_args[0],check_args[1],hl_type_mode(dst->t),OJitArrayGet));
						break;
					}
					data = emit_gen_ext(ctx,BINOP,check_args[0],check_args[1],M_PTR,OJitArrayCheck);
				} else {
					emit_native_call(ctx, hl_array_check, check_args, 2, &hlt_void);
					data = LOAD_MEM_PTR(LOAD(ra), offsetof(varray,data));
				}
				ereg pos = OFFSET(data, LOAD(rb), hl_type_size(dst->t), HL_WSIZE);
				STORE(dst, LOAD_MEM(pos,0,dst->t));
			}
		}
		break;
	case OSetArray:
		{
			if( dst->t->kind == HABSTRACT ) {
				int osize;
				bool isPtr = rb->t->kind != HOBJ && rb->t->kind != HSTRUCT;
				if( isPtr) {
					osize = HL_WSIZE;
				} else {
					hl_runtime_obj *rt = hl_get_obj_rt(rb->t);
					osize = rt->size;
				}
				ereg pos = (osize <= 8 && ((osize - 1) & osize) == 0) ? OFFSET(LOAD(dst), LOAD(ra), osize, 0) : OFFSET(LOAD(dst), emit_gen_ext(ctx,BINOP,LOAD(ra),MK_CONST(osize),M_I32,OMul),1,0);
				emit_managed_copy(ctx,pos,0,LOAD(rb),0,osize,rb->t,!isPtr,"OSetArray");
			} else  {
				ereg check_args[2] = { LOAD(dst), LOAD(ra) };
				ereg data;
				if( ctx->jit->cfg.inline_arrays ) {
					data = emit_gen_ext(ctx,BINOP,check_args[0],check_args[1],M_PTR,OJitArrayCheck);
				} else {
					emit_native_call(ctx, hl_array_check, check_args, 2, &hlt_void);
					data = LOAD_MEM_PTR(LOAD(dst), offsetof(varray,data));
				}
				ereg pos = OFFSET(data, LOAD(ra), hl_type_size(rb->t), HL_WSIZE);
				emit_managed_store(ctx,pos,0,LOAD(rb),rb->t,"OSetArray");
			}
		}
		break;
	case OGetArrayUnchecked:
		{
			if( ra->t->kind == HABSTRACT ) {
				int osize;
				bool isPtr = dst->t->kind != HOBJ && dst->t->kind != HSTRUCT;
				if( isPtr )
					osize = HL_WSIZE; // a pointer into the carray
				else {
					hl_runtime_obj *rt = hl_get_obj_rt(dst->t);
					osize = rt->size; // a mem offset into it
				}
				ereg pos = (osize <= 8 && ((osize - 1) & osize) == 0) ? OFFSET(LOAD(ra), LOAD(rb), osize, 0) : OFFSET(LOAD(ra), emit_gen_ext(ctx,BINOP,LOAD(rb),MK_CONST(osize),M_I32,OMul),1,0);
				ereg val = isPtr ? LOAD_MEM_PTR(pos,0) : pos;
				STORE(dst, val);
			} else {
				if( ctx->jit->cfg.inline_arrays && (dst->t->kind == HI32 || dst->t->kind == HF32 || dst->t->kind == HF64 || hl_is_ptr(dst->t)) ) {
					STORE(dst, emit_gen_ext(ctx, BINOP, LOAD(ra), LOAD(rb), hl_type_mode(dst->t), OJitArrayGetUnchecked));
					break;
				}
				ereg data = LOAD_MEM_PTR(LOAD(ra), offsetof(varray,data));
				ereg pos = OFFSET(data, LOAD(rb), hl_type_size(dst->t), HL_WSIZE);
				STORE(dst, LOAD_MEM(pos,0,dst->t));
			}
		}
		break;
	case OSetArrayUnchecked:
		{
			if( dst->t->kind == HABSTRACT ) {
				int osize;
				bool isPtr = rb->t->kind != HOBJ && rb->t->kind != HSTRUCT;
				if( isPtr ) {
					osize = HL_WSIZE;
				} else {
					hl_runtime_obj *rt = hl_get_obj_rt(rb->t);
					osize = rt->size;
				}
				ereg pos = (osize <= 8 && ((osize - 1) & osize) == 0) ? OFFSET(LOAD(dst), LOAD(ra), osize, 0) : OFFSET(LOAD(dst), emit_gen_ext(ctx,BINOP,LOAD(ra),MK_CONST(osize),M_I32,OMul),1,0);
				emit_managed_copy(ctx,pos,0,LOAD(rb),0,osize,rb->t,!isPtr,"OSetArrayUnchecked");
			} else {
				ereg data = LOAD_MEM_PTR(LOAD(dst), offsetof(varray,data));
				ereg pos = OFFSET(data, LOAD(ra), hl_type_size(rb->t), HL_WSIZE);
				emit_managed_store(ctx,pos,0,LOAD(rb),rb->t,"OSetArrayUnchecked");
			}
		}
		break;
	case OSelect:
		// dst = cond ? whenTrue : whenFalse (p1=dst, p2=cond, p3=whenTrue, extra=whenFalse)
		{
			vreg *vt = R(o->p3);
			vreg *vf = R((int)(int_val)o->extra);
			ereg cond = LOAD(ra);
			ereg tval = LOAD(vt);
			ereg fval = LOAD(vf);
			STORE(dst, fval);
			emit_test(ctx, cond, OJFalse);
			int jfalse = emit_jump(ctx, true);
			STORE(dst, emit_gen(ctx, MOV, tval, UNUSED, hl_type_mode(dst->t)));
			patch_jump(ctx, jfalse);
		}
		break;
	case OArraySize:
		STORE(dst, LOAD_MEM(LOAD(ra),HL_WSIZE*2,&hlt_i32));
		break;
	case OStackArea:
		// Reserved in the frame when registers are allocated, so running the op again (in a loop) takes no more stack.
		STORE(dst, OFFSET(emit_gen_size(ctx, ALLOC_STACK, (o->p2 + HL_WSIZE - 1) & ~(HL_WSIZE - 1)), UNUSED, 0, 0));
		break;
	case ORef:
		// The address of the register's home, as a value of its own.
		STORE(dst, OFFSET(ra->home, UNUSED, 0, 0));
		break;
	case OUnref:
		STORE(dst, LOAD_MEM(LOAD(ra),0,dst->t));
		break;
	case OSetref:
		emit_managed_store(ctx,LOAD(dst),0,LOAD(ra),dst->t->tparam,"OSetRef");
		break;
	case ORefData:
		switch( ra->t->kind ) {
		case HARRAY:
			STORE(dst, OFFSET(LOAD_MEM_PTR(LOAD(ra), offsetof(varray,data)), UNUSED, 0, HL_WSIZE));
			break;
		default:
			jit_assert();
		}
		break;
	case ORefOffset:
		STORE(dst, OFFSET(LOAD(ra),LOAD(rb), hl_type_size(dst->t->tparam),0));
		break;
	case OToVirtual:
		{
			ereg args[2];
			args[0] = LOAD_CONST_PTR(dst->t);
			args[1] = LOAD(ra);
			STORE(dst, emit_native_call(ctx,hl_to_virtual,args,2, dst->t));
		}
		break;
	case OMakeEnum:
		{
			ereg args[2];
			args[0] = LOAD_CONST_PTR(dst->t);
			args[1] = LOAD_CONST(o->p2,&hlt_i32);
			ereg en = emit_native_call(ctx, hl_alloc_enum, args, 2, dst->t);
			hl_enum_construct *c = &dst->t->tenum->constructs[o->p2];
			for(int i=0;i<c->nparams;i++)
				STORE_MEM(en, c->offsets[i], LOAD(R(o->extra[i])));
			STORE(dst, en);
		}
		break;
	case OEnumAlloc:
		{
			ereg args[2];
			args[0] = LOAD_CONST_PTR(dst->t);
			args[1] = LOAD_CONST(o->p2,&hlt_i32);
			STORE(dst, emit_native_call(ctx, hl_alloc_enum, args, 2, dst->t));
		}
		break;
	case OEnumField:
		{
			hl_enum_construct *c = &ra->t->tenum->constructs[o->p3];
			int slot = (int)(int_val)o->extra;
			STORE(dst, LOAD_MEM(LOAD(ra),c->offsets[slot], dst->t));
		}
		break;
	case OEnumIndex:
		STORE(dst, LOAD_MEM(LOAD(ra),HL_WSIZE,dst->t));
		break;
	case OSetEnumField:
		{
			hl_enum_construct *c = &dst->t->tenum->constructs[0];
			emit_managed_store(ctx,LOAD(dst),c->offsets[o->p2],LOAD(rb),c->params[o->p2],"OSetEnumField");
		}
		break;
	case ONullCheck:
		{
			emit_test(ctx, LOAD(dst), OJNull);
			int jthrow = ctx->emit_pos;
			emit_gen(ctx, JCOND, UNUSED, UNUSED, M_NORET);

			int hashed_name = null_check_name(m, ctx->fun, ctx->op_pos, ctx->jit->shared, false);
			int_arr_add(ctx->null_checks, jthrow);
			int_arr_add(ctx->null_checks, hashed_name);
		}
		break;
	case OSafeCast:
		emit_dyn_cast(ctx, LOAD(ra), ra->t, dst);
		break;
	case ODynGet:
		{
			bool need_type = dyn_need_type(dst->t);
			ereg args[3];
			args[0] = LOAD(ra);
			args[1] = LOAD_CONST(hl_hash_utf8(m->code->strings[o->p3]),&hlt_i32);
			if( need_type ) args[2] = LOAD_CONST_PTR(dst->t);
			STORE(dst, emit_native_call(ctx, get_dynget(dst->t), args, need_type ? 3 : 2, dst->t));
		}
		break;
	case ODynSet:
		{
			bool need_type = dyn_need_type(rb->t);
			ereg args[4];
			args[0] = LOAD(dst);
			args[1] = LOAD_CONST(hl_hash_gen(hl_get_ustring(m->code,o->p2),true),&hlt_i32);
			if( need_type ) {
				args[2] = LOAD_CONST_PTR(rb->t);
				args[3] = LOAD(rb);
			} else
				args[2] = LOAD(rb);
			emit_native_call(ctx, get_dynset(rb->t), args, need_type ? 4 : 3, &hlt_void);
		}
		break;
	case OTrap: case OCleanupTrap:
		{
			int trap_start = ctx->emit_pos;
			ereg st = emit_gen_size(ctx, ALLOC_STACK, o->op == OCleanupTrap ? sizeof(hl_cleanup_trap_ctx) : sizeof(hl_trap_ctx));

			/*
				Catch slots. The catch is entered from any instruction of the region (from here to the handler, which is
				where emission pops the trap), with every register as it was at the throw. A register is a storage
				location, not one variable: a register allocator reuses it for values that do not overlap, and a copy
				shares its source's value, so a write is not forwarded into the storage the register's value had here.
				Instead each register the region writes gets a stack word, set to its value here and on every write in
				the region, and the catch path below loads them back.
			*/
			int *slot_of = (int*)hl_malloc(&ctx->jit->falloc, sizeof(int) * ctx->fun->nregs);
			int *slot_regs = (int*)hl_malloc(&ctx->jit->falloc, sizeof(int) * ctx->fun->nregs);
			int nslot_regs = 0;
			for(int k=0;k<ctx->fun->nregs;k++) slot_of[k] = -1;
			int region_end = ctx->op_pos + 1 + o->p2;
			for(int k=ctx->op_pos+1;k<region_end && k<ctx->fun->nops;k++) {
				hl_opcode *w = ctx->fun->ops + k;
				// Every opcode that writes its first operand; an inner trap's exception register is written when its catch
				// runs, inside this region. An end of trap names its trap's register without writing it.
				bool writes = op_writes_first[w->op] || w->op == OTrap || w->op == OCleanupTrap;
				if( !writes || w->op == OEndTrap || w->op == OEndCleanupTrap ) continue;
				vreg *wr = R(w->p1);
				// This trap's own register is what the catch receives, the exception, whatever the region left in it.
				if( w->p1 == o->p1 || wr->t->kind == HVOID || wr->referenced || slot_of[w->p1] >= 0 ) continue;
				slot_of[w->p1] = nslot_regs;
				slot_regs[nslot_regs++] = w->p1;
			}
			ereg slots = nslot_regs ? emit_gen_size(ctx, ALLOC_STACK, nslot_regs * HL_WSIZE) : UNUSED;
			for(int k=0;k<nslot_regs;k++) {
				vreg *sr = R(slot_regs[k]);
				STORE_MEM(slots, k * HL_WSIZE, sr->write_pos >= 0 ? LOAD(sr) : LOAD_CONST(0, sr->t));
			}

			ereg thread, current_addr;
			static hl_thread_info *tinf = NULL;
			static hl_trap_ctx *trap = NULL;
#			ifndef HL_THREADS
			if( tinf == NULL ) tinf = hl_get_thread();
			current_addr = LOAD_CONST_PTR(&tinf->trap_current);
#			else
			thread = emit_native_call(ctx, hl_get_thread, NULL, 0, &hlt_bytes);
			current_addr = OFFSET(thread, UNUSED, 0, (int)(int_val)&tinf->trap_current);
#			endif
			STORE_MEM(st, (int)(int_val)&trap->prev, LOAD_MEM_PTR(current_addr,0));
			STORE_MEM(current_addr, 0, st);
			if( o->op == OCleanupTrap ) {
				ereg guard_args[1] = { st };
				emit_native_call(ctx, hl_cleanup_trap_enter, guard_args, 1, &hlt_void);
			}


			/*
				trap E,@catch
				catch g
				catch g2
				...
				@:catch

				// Before haxe 5
				This is a bit hackshish : we want to detect the type of exception filtered by the catch so we check the following
				sequence of HL opcodes:

				trap E,@catch
				...
				@catch:
				global R, _
				call _, ???(R,E)

				??? is expected to be hl.BaseType.check
			*/
			hl_function *f = ctx->fun;
			hl_opcode *cat = f->ops + ctx->op_pos + 1;
			hl_opcode *next = f->ops + ctx->op_pos + 1 + o->p2;
			hl_opcode *next2 = f->ops + ctx->op_pos + 2 + o->p2;
			void *addr = NULL;
			int offs = 0;
			if( cat->op == OCatch || (next->op == OGetGlobal && next2->op == OCall2 && next2->p3 == next->p1 && dst->id == (int)(int_val)next2->extra) ) {
				int gindex = cat->op == OCatch ? cat->p1 : next->p2;
				hl_type *gt = m->code->globals[gindex];
				while( gt->kind == HOBJ && gt->obj->super ) gt = gt->obj->super;
				if( gt->kind == HOBJ && gt->obj->nfields && gt->obj->fields[0].t->kind == HTYPE ) {
					addr = m->globals_data;
					offs = m->globals_indexes[gindex];
				}
			}
			STORE_MEM(st, (int)(int_val)&trap->tcheck, addr ? LOAD_MEM_PTR(LOAD_CONST_PTR(addr),offs) : LOAD_CONST_PTR(NULL));

			void *fun = SETJMP_FUN;
			ereg args[2];
			int nargs = 1;
			args[0] = st;
#if defined(HL_WIN) && defined(HL_64)
			// On Win64 setjmp actually takes two arguments
			// the jump buffer and the frame pointer (or the stack pointer if there is no FP)
			nargs = 2;
			args[1] = emit_gen(ctx,LEA,MK_STACK_REG(0),UNUSED,M_PTR);
#endif
			ereg ret = emit_native_call(ctx, fun, args, nargs, &hlt_i32);
			emit_test(ctx, ret, OJNull);
			int jskip = emit_jump(ctx, true);
			STORE(dst, tinf ? LOAD_CONST_PTR(&tinf->exc_value) : LOAD_MEM_PTR(thread,(int)(int_val)&tinf->exc_value));
			STORE_MEM(tinf ? LOAD_CONST_PTR(&tinf->exc_value) : thread, tinf ? 0 : (int)(int_val)&tinf->exc_value, LOAD_CONST_PTR(NULL));
			// The catch sees each register the region writes as it was at the throw, from its slot.
			for(int k=0;k<nslot_regs;k++) {
				vreg *sr = R(slot_regs[k]);
				STORE(sr, LOAD_MEM(slots, k * HL_WSIZE, sr->t));
			}

			int jtrap = ctx->emit_pos;
			emit_gen(ctx, JUMP, UNUSED, UNUSED, 0);
			register_jump(ctx, jtrap, o->p2);
			emit_block *catch_from = ctx->current_block;
			split_block(ctx);
			patch_jump(ctx, jskip);

			if( ctx->trap_count == MAX_TRAPS ) jit_error("Too many try/catch depth");
			trap_inf *inf = &ctx->traps[ctx->trap_count++];
			inf->stack = st;
			inf->target = o->p2 + 1 + ctx->op_pos;
			inf->start = trap_start;
			inf->block = catch_from;
			inf->slots = slots;
			inf->slot_of = slot_of;
		}
		break;
	case OEndTrap: case OEndCleanupTrap:
		{
			if( ctx->trap_count == 0 ) jit_assert();

			ereg thread, current_addr;
			static hl_thread_info *tinf = NULL;
			static hl_trap_ctx *trap = NULL;
#			ifndef HL_THREADS
			if( tinf == NULL ) tinf = hl_get_thread();
			current_addr = LOAD_CONST_PTR(&tinf->trap_current);
#			else
			thread = emit_native_call(ctx, hl_get_thread, NULL, 0, &hlt_bytes);
			current_addr = OFFSET(thread, UNUSED, 0, (int)(int_val)&tinf->trap_current);
#			endif

			/* Consecutive OEndTrap opcodes can unwind several nested handlers.
			   ctx->traps is static JIT state, so pop the active runtime handler. */
			ereg active_trap = LOAD_MEM_PTR(current_addr,0);
			if( o->op == OEndCleanupTrap ) {
				ereg guard_args[1] = { active_trap };
				emit_native_call(ctx, hl_cleanup_trap_leave, guard_args, 1, &hlt_void);
			}
			STORE_MEM(current_addr, 0, LOAD_MEM_PTR(active_trap,(int)(int_val)&trap->prev));

			emit_instr(ctx, CATCH);
		}
		break;
	case OSwitch:
		{
			ereg v = LOAD(dst);
			int count = o->p2;
			int ncases = 0;
			for(int k=0;k<count;k++) {
				int offs = o->extra[k];
				if( offs < 0 ) jit_assert();
				if( offs ) ncases++;
			}
			if( ncases <= 3 ) {
				if( ncases == 0 ) break;
				// translate to tests with jumps
				for(int k=0;k<count;k++) {
					int offs = o->extra[k];
					if( offs == 0 ) continue;
					emit_cmp(ctx,v,LOAD_CONST(k,&hlt_i32),OJEq);
					register_block_jump(ctx, offs, true);
					if( --ncases )
						split_block(ctx);
					else
						add_jump_target(ctx, 0);
				}
				break;
			}
			emit_cmp(ctx,v,LOAD_CONST(count,&hlt_i32),OJUGte);
			add_jump_target(ctx, 0);
			int jdefault = emit_jump(ctx, true);
			emit_block *table_block = ctx->current_block;
			int pos = ctx->emit_pos;
			einstr *e = emit_instr(ctx, JUMP_TABLE);
			e->a = v;
			patch_instr_mode(ctx, M_NORET);
			/* Each target is reached through an edge block of its own that only jumps to it. The moves into a target's phis
			   then run on the edge to that target alone: placed before the table, they would also run on the way to the
			   others, where the registers they write may hold live values. Codegen sends an entry whose edge block needs
			   no moves straight to the target (hl_jit_jump_destination). */
			ereg *entries = (ereg*)hl_malloc(&ctx->jit->falloc, sizeof(ereg) * count);
			for(int k=0;k<count;k++) {
				int offs = o->extra[k];
				int same = 0;
				while( same < k && o->extra[same] != offs ) same++;
				if( same < k ) {
					entries[k] = entries[same];
					continue;
				}
				if( !split_block(ctx) ) jit_assert();
				block_add_pred(ctx, ctx->current_block, table_block);
				entries[k] = ctx->current_block->start_pos - (pos + 1);
				register_block_jump(ctx, offs, false);
				if( offs == 0 ) add_jump_target(ctx, 0);
			}
			hl_emit_store_table(ctx,ctx->instrs + pos,entries,count);
			patch_jump(ctx, jdefault);
		}
		break;
	case OGetTID:
		STORE(dst, LOAD_MEM(LOAD(ra),0,&hlt_i32));
		break;
	case OAssert:
		emit_native_call(ctx, hl_jit_assert, NULL, 0, NULL);
		break;
	case ONop:
		break;
	case OPrefetch:
		{
			ereg r = LOAD(dst);
			if( o->p2 > 0 ) {
				switch( dst->t->kind ) {
				case HOBJ:
				case HSTRUCT:
					{
						hl_runtime_obj *rt = hl_get_obj_rt(dst->t);
						r = OFFSET(r, UNUSED, 0, rt->fields_indexes[o->p2-1]);
					}
					break;
				default:
					jit_assert();
					break;
				}
			}
			emit_gen_ext(ctx, PREFETCH, r, UNUSED, M_NONE, o->p3);
		}
		break;
	case OAsm:
		jit_assert();
		break;
	case OCatch:
		// Only used by OTrap typing
		break;
	default:
		jit_error(hl_op_name(o->op));
		break;
	}
}
