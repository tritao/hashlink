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
#include "data_struct.h"

#define VAL(k)		(ctx->values + (k))

//#define REGS_DEBUG

#ifdef REGS_DEBUG
#	define regs_debug	jit_debug
#else
#	define regs_debug(...)
#endif

#define INVALID	0x80000000

#define VIDX(e)	(((e) < 0) ? ctx->jit->value_count + (-(e)-1) : (e))
#define VAL_REG(e) VAL(VIDX(e))
#define REG_MODE(m)	(IS_FLOAT(m) ? 1 :0)
#define REG_CFG(m)	(m ? &ctx->jit->cfg.floats : &ctx->jit->cfg.regs)

#define EMIT(r,a,b,m)	regs_emit(ctx,UNUSED,r,a,b,m,0)
#define BREAK()	EMIT(DEBUG_BREAK,UNUSED,UNUSED,0)

// The page size a large frame is probed at (see ENTER).
#define STACK_PROBE_SIZE	4096

typedef struct {
	int id;
	int start;
	int stack_pos;
	int last_read;
	int tot_reads;
	int tracked;
	bool debug_loop;
	bool save_calls;
	bool loop_constant;
	bool hoisted;
	bool register_phi; // a loop phi the pressure of its loop lets live in a register
	bool in_memory; // read from its stack slot, to leave its register to a loop phi
	int overwrite;
	emit_mode mode;
	ereg pref_reg;
	ereg reg;
	int_arr reads;
	// Most values have only one use. Allocate the list only for later uses.
	int first_read;
	int read_cur;
} value_info;

#define S_TYPE			values
#define S_NAME(name)	values_##name
#define S_VALUE			value_info*
#include "data_struct.c"
#define values_add(set,v)		values_add_impl(DEF_ALLOC,&(set),v)

struct _regs_ctx {
	jit_ctx *jit;
	value_info *values;
	values scratch;
	values persists;
	int *ncalls;
	int_arr jump_regs;
	int_arr pack_movs;
	int_arr *blocks_phis;
	int max_instrs;
	int cur_op;
	int emit_pos;
	int stack_size;
	int stack_offset;
	einstr *instrs;
	ereg *out_write;
	eblock *cur_block;
	int *pos_map;
	bool flushed;
	bool has_direct_call;
	bool counting_phis;
	int_arr *call_saved;
	bool has_loop_constants;
	bool has_try;
	long long *call_weights;
	int *loop_weights;
	int *hot_calls;
	int *call_policy;
	int *call_seen;
	int *call_work;
	int persists_uses[2];
	// No value in scratch or persists is read last before this instruction, so none expires before it.
	int live_expiry;
	int epilog_pos;
};

typedef int call_regs[2];

static ereg get_call_reg( regs_ctx *ctx, call_regs regs, emit_mode m ) {
	ereg r;
	int mode = REG_MODE(m);
	reg_config *cfg = REG_CFG(mode);
	int idx = IS_WINCALL64 ? 0 : mode;
	if( regs[idx] < cfg->nargs )
		r = cfg->arg[regs[idx]++];
	else
		r = UNUSED;
	return r;
}

static int get_stack_size( regs_ctx *ctx, emit_mode m ) {
	int size = hl_emit_mode_sizes[m];
	if( size < HL_WSIZE ) size = HL_WSIZE;
	int min = ctx->jit->cfg.stack_arg_size;
	if( min && size < min ) size = min;
	return size;
}

static int get_persist_slot_size( regs_ctx *ctx ) {
	return ctx->jit->cfg.persist_reg_size ? ctx->jit->cfg.persist_reg_size : HL_WSIZE;
}

/* The i-th saved register in push order (general registers, then floats), and the slot a push would have put it in. */
static ereg persist_reg( regs_ctx *ctx, int i ) {
	return i < ctx->persists_uses[0] ? ctx->jit->cfg.regs.persist[i] : ctx->jit->cfg.floats.persist[i - ctx->persists_uses[0]];
}

static emit_mode persist_mode( regs_ctx *ctx, int i ) {
	return i < ctx->persists_uses[0] ? M_PTR : M_F64;
}

static ereg persist_slot_addr( regs_ctx *ctx, int i ) {
	return MK_ADDR(REG_REG(ctx->jit->cfg.stack_pos), -(i + 1) * get_persist_slot_size(ctx));
}

// Compute native-ABI stack argument offsets for CALL_PTR. Returns the total
// allocation, rounded to the ABI stack alignment, and writes -1 for arguments
// passed in registers.
static int compute_native_stack_layout( regs_ctx *ctx, einstr *e, ereg *args, int *offsets ) {
	call_regs cregs = {0};
	int offs = 0;
	int layout = ctx->jit->cfg.native_stack_layout;
	for(int k=0;k<e->nargs;k++) {
		value_info *v = REG_IS_VAL(args[k]) ? VAL_REG(args[k]) : NULL;
		emit_mode mode = v ? v->mode : M_I32;
		ereg r = get_call_reg(ctx,cregs,mode);
		if( !IS_NULL(r) ) {
			offsets[k] = -1;
			continue;
		}
		int size = hl_emit_mode_sizes[mode];
		if( size <= 0 ) size = HL_WSIZE;
		if( layout == NATIVE_STACK_LAYOUT_APPLE_ARM64 ) {
			int align = size;
			offs = (offs + align - 1) & ~(align - 1);
			offsets[k] = offs;
			offs += size;
		} else {
			offsets[k] = offs;
			offs += HL_WSIZE;
		}
	}
	if( offs & 15 ) offs = (offs + 15) & ~15;
	return offs;
}

static void regs_write_instr( regs_ctx *ctx, einstr *e, ereg out ) {
	if( ctx->emit_pos == ctx->max_instrs ) {
		int pos = ctx->emit_pos;
		int next_size = ctx->max_instrs ? (ctx->max_instrs << 1) : 256;
		einstr *instrs = (einstr*)malloc(sizeof(einstr) * next_size);
		ereg *out = (ereg*)malloc(sizeof(ereg) * next_size);
		if( instrs == NULL || out == NULL ) jit_error("Out of memory");
		memcpy(instrs, ctx->instrs, pos * sizeof(einstr));
		memcpy(out, ctx->out_write, pos * sizeof(ereg));
		memset(instrs + pos, 0, (next_size - pos) * sizeof(einstr));
		free(ctx->instrs);
		free(ctx->out_write);
		ctx->instrs = instrs;
		ctx->out_write = out;
		ctx->max_instrs = next_size;
	} else if( (ctx->emit_pos & 0xFF) == 0 )
		memset(ctx->instrs + ctx->emit_pos, 0, 256 * sizeof(einstr));
	ctx->out_write[ctx->emit_pos] = out;
	ctx->instrs[ctx->emit_pos++] = *e;
}

static void regs_emit( regs_ctx *ctx, ereg out, emit_op op, ereg a, ereg b, emit_mode m, int size_offs ) {
	einstr e;
	e.header = op;
	e.mode = m;
	e.a = a;
	e.b = b;
	e.size_offs = size_offs;
	regs_write_instr(ctx, &e, out);
}

static void regs_emit_mov( regs_ctx *ctx, ereg to, ereg from, emit_mode m ) {
	if( to == from ) return;
	regs_emit(ctx,to,MOV,from,UNUSED,m,0);
}

static int regs_alloc_stack( regs_ctx *ctx, int size ) {
	ctx->stack_size += size;
	ctx->stack_size += jit_pad_size(ctx->stack_size,size);
	return -ctx->stack_size;
}

static ereg shift_local( regs_ctx *ctx, ereg r ) {
	rkind k = REG_KIND(r);
	if( REG_REG(r) != STACK_REG || (k != R_REG && k != R_REG_PTR) ) return r;
	int offs = REG_VALUE(r);
	if( offs >= 0 ) return r;
	return MK_REG_VAL(STACK_REG,k,offs - ctx->stack_offset);
}

#define value_str(v)	value_to_str(ctx,v)

static const char *value_to_str( regs_ctx *ctx, value_info *v ) {
	static char out[20];
	sprintf(out,"%s:%s", val_str(v->id,v->mode), val_str(v->reg,v->mode));
	return out;
}

static void spill( regs_ctx *ctx, value_info *v ) {
	if( v->stack_pos == INVALID ) v->stack_pos = regs_alloc_stack(ctx, hl_emit_mode_sizes[v->mode]);
	v->reg = MK_STACK_REG(v->stack_pos);
	values_remove(&ctx->scratch,v);
	values_remove(&ctx->persists,v);
	regs_debug("REG SPILL %s @%X\n",value_str(v),ctx->cur_op);
}

static void live_add( regs_ctx *ctx, values *set, value_info *v ) {
	values_add(*set, v);
	if( v->last_read < ctx->live_expiry ) ctx->live_expiry = v->last_read;
}

static value_info *live_in( values *set, ereg r ) {
	for_iter(values,v,*set)
		if( v->reg == r ) return v;
	return NULL;
}

static value_info *regs_current( regs_ctx *ctx, ereg r ) {
	value_info *v = live_in(&ctx->scratch,r);
	return v ? v : live_in(&ctx->persists,r);
}

static void mark_persist_used( regs_ctx *ctx, int mode, ereg r ) {
	reg_config *cfg = REG_CFG(mode);
	for(int i=0;i<cfg->npersists;i++)
		if( cfg->persist[i] == r ) {
			if( ctx->persists_uses[mode] < i + 1 ) ctx->persists_uses[mode] = i + 1;
			return;
		}
}

static ereg alloc_persist( regs_ctx *ctx, int mode ) {
	reg_config *cfg = REG_CFG(mode);
	for(int i=0;i<cfg->npersists;i++) {
		ereg r = cfg->persist[i];
		if( regs_current(ctx,r) ) continue;
		mark_persist_used(ctx, mode, r);
		return r;
	}
	return UNUSED;
}

static bool live_across_call( regs_ctx *ctx, value_info *v, int from ) {
	if( v->last_read <= from + 1 ) return false;
	return ctx->ncalls[v->last_read] > ctx->ncalls[from + 1];
}

static int next_use( value_info *v, int pos ) {
	if( v->first_read >= pos ) return v->first_read;
	while( v->read_cur < int_arr_count(v->reads) && int_arr_get(v->reads,v->read_cur) < pos )
		v->read_cur++;
	return v->read_cur < int_arr_count(v->reads) ? int_arr_get(v->reads,v->read_cur) : INVALID;
}

static int spill_cost( regs_ctx *ctx, value_info *v, int pos ) {
	int n = next_use(v, pos);
	if( n == INVALID )
		return v->last_read > pos ? 0 : 0x7FFFFFFF;
	return n - pos;
}

static bool reg_is_persist( reg_config *cfg, ereg r ) {
	for(int i=0;i<cfg->npersists;i++)
		if( cfg->persist[i] == r ) return true;
	return false;
}

static ereg steal_persist( regs_ctx *ctx, int mode, int weight ) {
	reg_config *cfg = REG_CFG(mode);
	value_info *best = NULL;
	for_iter(values,v,ctx->persists) {
		if( REG_MODE(v->mode) != mode || !reg_is_persist(cfg,v->reg) ) continue;
		if( best == NULL || v->tot_reads < best->tot_reads ) best = v;
	}
	if( best == NULL || best->tot_reads * 2 > weight ) return UNUSED;
	ereg r = best->reg;
	spill(ctx, best);
	return r;
}

static void regs_alloc_reg( regs_ctx *ctx, value_info *v, bool across_call ) {
	// lookup available reg
	int mode = REG_MODE(v->mode);
	reg_config *cfg = REG_CFG(mode);
	bool pref_free = !IS_NULL(v->pref_reg) && !regs_current(ctx,v->pref_reg);
	if( across_call ) {
		ereg r;
		if( pref_free && reg_is_persist(cfg,v->pref_reg) ) {
			r = v->pref_reg;
			mark_persist_used(ctx, mode, r);
		} else
			r = alloc_persist(ctx, mode);
		if( IS_NULL(r) ) r = steal_persist(ctx, mode, v->tot_reads);
		if( !IS_NULL(r) ) {
			v->reg = r;
			live_add(ctx, &ctx->persists, v);
			return;
		}
	}
	if( pref_free && !reg_is_persist(cfg,v->pref_reg) ) {
		v->reg = v->pref_reg;
		live_add(ctx, &ctx->scratch, v);
		return;
	}
	for(int i=0;i<cfg->nscratchs;i++) {
		ereg r = cfg->scratch[i];
		if( !live_in(&ctx->scratch,r) ) {
			v->reg = r;
			live_add(ctx, &ctx->scratch, v);
			return;
		}
	}
	{
		ereg r = alloc_persist(ctx, mode);
		if( !IS_NULL(r) ) {
			v->reg = r;
			live_add(ctx, &ctx->persists, v);
			return;
		}
	}
	// Only rank spill candidates once all registers are occupied. Walk them in
	// configuration order so equal-cost candidates keep the same priority.
	value_info *first = NULL;
	int first_cost = -1;
	for(int i=0;i<cfg->nscratchs;i++) {
		value_info *used = live_in(&ctx->scratch,cfg->scratch[i]);
		int cost = spill_cost(ctx,used,ctx->cur_op);
		if( !first || cost > first_cost || (cost == first_cost && used->tot_reads < first->tot_reads) ) {
			first = used;
			first_cost = cost;
		}
	}
	if( !first ) jit_assert();
	v->reg = first->reg;
	spill(ctx, first);
	live_add(ctx, &ctx->scratch, v);
}

// Phase 0 found no gain for unconditional returning calls in hot loops.
// A call block is conditional if a loop back edge can be reached from the
// header without passing it. Cache this function-local CFG fact per block.
static bool mandatory_loop_call( regs_ctx *ctx, eblock *block ) {
	eblock *header = block->loop_end > 0 ? block : block->loop_parent;
	if( !header ) return false;
	int bid = (int)(block - ctx->jit->blocks);
	if( ctx->call_policy[bid] ) return ctx->call_policy[bid] == 1;
	if( block == header ) { ctx->call_policy[bid] = 1; return true; }
	int stamp = bid + 1, top = 0;
	int hid = (int)(header - ctx->jit->blocks);
	for(int k=0;k<header->pred_count;k++) {
		int pred = header->preds[k];
		if( pred == bid || ctx->jit->blocks[pred].start_pos <= header->start_pos || ctx->call_seen[pred] == stamp ) continue;
		ctx->call_seen[pred] = stamp;
		ctx->call_work[top++] = pred;
	}
	while( top > 0 ) {
		int current = ctx->call_work[--top];
		if( current == hid ) { ctx->call_policy[bid] = 2; return false; }
		eblock *b = ctx->jit->blocks + current;
		for(int k=0;k<b->pred_count;k++) {
			int pred = b->preds[k];
			if( pred == bid || ctx->call_seen[pred] == stamp ) continue;
			ctx->call_seen[pred] = stamp;
			ctx->call_work[top++] = pred;
		}
	}
	ctx->call_policy[bid] = 1;
	return true;
}

static void regs_assign( regs_ctx *ctx, value_info *v ) {
	if( v->reg != UNUSED ) jit_assert();
	// Debugger-visible loop phis need one stable location on every incoming edge.
	// Keeping them in a stack slot avoids exposing an edge-specific native
	// register as the merged source variable's location.
	bool across = live_across_call(ctx, v, ctx->cur_op);
	// Keep the established pressure policy across mandatory loop calls.
	bool register_phi = v->register_phi &&
		(!across || (ctx->hot_calls && ctx->hot_calls[v->last_read] == ctx->hot_calls[ctx->cur_op + 1]));
	if( v->in_memory || (v->id < 0 && v->tracked && v->debug_loop && !register_phi) ) {
		if( v->stack_pos == INVALID ) v->stack_pos = regs_alloc_stack(ctx, hl_emit_mode_sizes[v->mode]);
		v->reg = MK_STACK_REG(v->stack_pos);
		return;
	}
	regs_alloc_reg(ctx, v, across);
	if( across && v->id < 0 && v->tracked && v->debug_loop && ctx->call_weights && ctx->hot_calls[v->last_read] == ctx->hot_calls[ctx->cur_op + 1] && (ctx->jit->cfg.regopt & JIT_REGOPT_CALL_SAVE) && !ctx->jit->mod->debug && !ctx->has_try &&
		IS_REG(v->reg) && !reg_is_persist(REG_CFG(REG_MODE(v->mode)),v->reg) ) {
		long long calls = ctx->call_weights[v->last_read] - ctx->call_weights[ctx->cur_op + 1];
		long long memory = (long long)v->tot_reads + ctx->loop_weights[v->start];
		// One store and one reload per returning call versus loads at uses and
		// a store at the definition. Equal cost keeps the established policy.
		if( memory > calls * 2 + 1 ) {
			v->save_calls = true;
			if( v->stack_pos == INVALID ) v->stack_pos = regs_alloc_stack(ctx, hl_emit_mode_sizes[v->mode]);
		}
	}
	regs_debug("REG ASSIGN %s @%X-@%X\n",value_str(v),ctx->cur_op,v->last_read);
}

static int block_loop_depth( eblock *block ) {
	int d = 0;
	eblock *b = (block->loop_end > 0) ? block : block->loop_parent;
	while( b && d < 7 ) {
		d++;
		b = b->loop_parent;
	}
	return d;
}

static void regs_loop_liveness( regs_ctx *ctx, eblock *block, value_info *v, int pos ) {
	int write = v->id >= 0 ? ctx->jit->values_writes[v->id] : -1;
	eblock *b = (block->loop_end > 0) ? block : block->loop_parent;
	while( b ) {
		if( write >= b->start_pos ) break;
		// A loop phi needs its own back edge, not the extent of an enclosing loop.
		if( v->id < 0 && v->register_phi && v->start >= b->start_pos ) {
			if( v->start == b->start_pos && pos < b->loop_end ) pos = b->loop_end;
			break;
		}
		if( pos < b->loop_end ) pos = b->loop_end;
		b = b->loop_parent;
	}
	if( v->last_read < pos ) v->last_read = pos;
	v->tot_reads += 1 << (block_loop_depth(block) * 3);
}

static void regs_write_live( regs_ctx *ctx, ereg *r ) {
	if( IS_NULL(*r) ) jit_assert();
	if( !REG_IS_VAL(*r) ) return; // some are injections of native regs at emit
	value_info *v = VAL_REG(*r);
	if( v->first_read < 0 )
		v->first_read = ctx->cur_op;
	else if( v->first_read != ctx->cur_op ) {
		int n = int_arr_count(v->reads);
		if( n == 0 || int_arr_get(v->reads,n-1) != ctx->cur_op )
			int_arr_add(v->reads, ctx->cur_op);
	}
	regs_loop_liveness(ctx, ctx->cur_block, v, ctx->cur_op);
}

static void regs_compute_liveness( regs_ctx *ctx ) {
	int write_index = 1;
	jit_ctx *jit = ctx->jit;
	hl_type *tret = ctx->jit->fun->type->fun->ret;
	emit_mode mret = tret->kind == HF32 || tret->kind == HF64 ? M_F64 : M_PTR;
	ereg ret = REG_CFG(REG_MODE(mret))->ret;
	int calls = 0;
	ctx->ncalls[0] = 0;
	for(int cur_op=0;cur_op<jit->instr_count;cur_op++) {
		einstr *e = jit->instrs + cur_op;
		value_info *write = NULL;

		if( write_index < jit->value_count && jit->values_writes[write_index] == cur_op )
			write = VAL(write_index++);

		ctx->cur_op = cur_op;
		hl_emit_reg_iter(jit,e,ctx,(void*)regs_write_live);
		if( IS_CALL(e->op) ) {
			if( e->mode != M_NORET ) calls++;
			// anticipate register usage in call so we can previlege this assign
			ereg *r = hl_emit_get_args(jit->emit, e);
			call_regs regs = {0};
			bool needs_push = false;
			for(int k=0;k<e->nargs;k++) {
				ereg arg = r[k];
				value_info *v = REG_IS_VAL(arg) ? VAL_REG(r[k]) : NULL;
				ereg r = get_call_reg(ctx, regs, v ? v->mode : M_I32);
				if( IS_NULL(r) ) {
					needs_push = true;
					continue;
				}
				if( v && IS_NULL(v->pref_reg) )
					v->pref_reg = r;
			}
			// A call that never returns still runs a native callee that spills its register arguments into the
			// caller-provided home space, so the frame must have it even when the function is only a throw.
			if( !needs_push ) ctx->has_direct_call = true;
			if( write && IS_NULL(write->pref_reg) )
				write->pref_reg = REG_CFG(REG_MODE(e->mode))->ret;
		} else switch( e->op ) {
		case LOAD_CONST:
			if( write && IS_FLOAT(e->mode) && e->value && ctx->cur_block && block_loop_depth(ctx->cur_block) )
				ctx->has_loop_constants = write->loop_constant = true;
			break;
		case RET:
			if( e->a ) {
				value_info *v = VAL_REG(e->a);
				if( v->pref_reg == UNUSED ) v->pref_reg = ret;
			}
			break;
		case BINOP:
			switch( e->size_offs ) {
			case OSShr:
			case OUShr:
			case OShl:
				if( jit->cfg.req_bit_shifts && REG_IS_VAL(e->b) ) VAL_REG(e->b)->pref_reg = jit->cfg.req_bit_shifts;
				break;
			case OSDiv:
			case OUDiv:
			case OSMod:
			case OUMod:
				if( !IS_FLOAT(e->mode) ) {
					if( jit->cfg.req_div_a ) VAL_REG(e->a)->pref_reg = jit->cfg.req_div_a;
					if( jit->cfg.req_div_b && REG_IS_VAL(e->b) ) VAL_REG(e->b)->pref_reg = jit->cfg.req_div_b;
				}
				break;
			}
			break;
		case BLOCK:
			ctx->cur_block = jit->blocks + e->size_offs;
			break;
		default:
			break;
		}
		ctx->ncalls[cur_op + 1] = calls;
	}
	// compute reverse phis
	for(int b=0;b<jit->block_count;b++) {
		eblock *bl = jit->blocks + b;
		for(int p=0;p<bl->phi_count;p++) {
			ephi *ph = bl->phis + p;
			VAL_REG(ph->value)->mode = ph->mode;
			for(int k=0;k<ph->nvalues;k++) {
				ereg v = ph->values[k];
				eblock *b2 = jit->blocks + ph->blocks[k];
				value_info *val = VAL_REG(v);
				int_arr *arr = &ctx->blocks_phis[b2 - jit->blocks];
				regs_debug("ADD PHI %s:=%s to #%d@%X\n",val_str(ph->value,ph->mode),val_str(v,ph->mode),(int)(b2 - jit->blocks),b2->end_pos-1);
				int_arr_add(*arr,v);
				int_arr_add(*arr,ph->value);
				int_arr_add(*arr,(bl - b2) == 1);
				regs_loop_liveness(ctx, b2, val, b2->end_pos);
				// since we jump at end of instruction (after cmovs), let's keep the index live longer
				einstr *term = jit->instrs + b2->end_pos - 1;
				if( term->op == JUMP_TABLE && REG_IS_VAL(term->a) )
					regs_loop_liveness(ctx, b2, VAL_REG(term->a), bl->start_pos + 1);
			}
		}
	}
}

static void regs_extend_debug_liveness( regs_ctx *ctx ) {
	jit_ctx *jit = ctx->jit;
	int nops = jit->fun->nops;
	for(int i=0;i<jit->live_ends_count;i++) {
		value_info *v = VAL_REG(jit->live_ends[i<<1]);
		int scope_end = jit->live_ends[(i<<1)|1];
		int end = scope_end < 0 || scope_end >= nops ? jit->instr_count : jit->emit_pos_map[scope_end];
		if( v->last_read < end ) v->last_read = end;
	}
	for(int i=jit->value_count;i<jit->value_count + jit->phi_count;i++) {
		value_info *v = ctx->values + i;
		if( !v->tracked ) continue;
		for(int k=0;k<jit->live_ends_count;k++) {
			value_info *a = VAL_REG(jit->live_ends[k<<1]);
			if( a->tracked != v->tracked ) continue;
			if( v->last_read < a->last_read ) v->last_read = a->last_read;
		}
	}
}

/* A loop whose float values just exceed the bank would otherwise keep every accumulator in memory, each costing a load,
 * a store and a store-to-load latency per iteration. A value the loop only reads costs no more than a load per use, so
 * move the coldest of those to their stack slots, at most one per phi, and only then leave the coldest phis behind.
 * Returns false, changing nothing, when the loop is not such a case. */
static bool regs_fit_float_phis( regs_ctx *ctx, eblock *bl, int *live ) {
	jit_ctx *jit = ctx->jit;
	int first = bl->start_pos, end = bl->loop_end;
	// Returning calls already push scratch values to memory.
	if( ctx->ncalls[end] != ctx->ncalls[first] ) return false;
	value_info *phis[16];
	int nphis = 0;
	for(int p=0;p<bl->phi_count && nphis < 16;p++) {
		value_info *v = VAL_REG(bl->phis[p].value);
		if( v->tracked && v->debug_loop && IS_FLOAT(v->mode) && ctx->ncalls[v->last_read] == ctx->ncalls[first + 1] )
			phis[nphis++] = v;
	}
	if( !nphis ) return false;
	int peak = 0;
	for(int i=first;i<end;i++)
		if( live[i] > peak ) peak = live[i];
	reg_config *cfg = &jit->cfg.floats;
	int excess = peak - (cfg->nscratchs + cfg->npersists);
	if( excess <= 0 || excess > nphis ) return false;
	// Arguments are placed on entry, so only values an instruction writes before the loop can move.
	value_info *reads[16];
	int nreads = 0;
	for(int i=jit->fun->type->fun->nargs + 1;i<jit->value_count;i++) {
		value_info *v = VAL(i);
		if( !IS_FLOAT(v->mode) || v->in_memory || v->start >= first || v->last_read < end ) continue;
		// keep the `excess` coldest, coldest first
		int k = nreads;
		while( k > 0 && v->tot_reads < reads[k-1]->tot_reads ) k--;
		if( k == excess ) continue;
		if( nreads < excess ) nreads++;
		for(int j=nreads-1;j>k;j--) reads[j] = reads[j-1];
		reads[k] = v;
	}
	int left = excess - nreads;
	if( left >= nphis ) return false;
	for(int i=0;i<nreads;i++) {
		value_info *v = reads[i];
		v->in_memory = true;
		for(int k=v->start;k<v->last_read && k<=jit->instr_count;k++)
			live[k]--;
	}
	for(int n=nphis - left;n>0;n--) {
		int best = -1;
		for(int k=0;k<nphis;k++)
			if( !phis[k]->register_phi && (best < 0 || phis[k]->tot_reads > phis[best]->tot_reads) ) best = k;
		phis[best]->register_phi = true;
	}
	return true;
}

// Register phis need room in the register file. Baseline live intervals conservatively include values already forced to
// memory; that can reject opportunities but prevents crowded-loop regressions. With cfg.phi_loop_pressure a phi is judged
// by its own loop, whose live values must fit the bank, so a crowded stretch elsewhere in the function does not cost a
// small loop its registers. Otherwise a bank is won or lost by the whole function's peak, with headroom to spare.
// Recompute liveness only after selecting a phi, keeping functions without one exact.
static void regs_relax_loop_phis( regs_ctx *ctx, int nvalues ) {
	jit_ctx *jit = ctx->jit;
	if( !(jit->cfg.regopt & JIT_REGOPT_LOOP_PHI) || jit->mod->debug || ctx->has_try ) return;
	// Register phis across returning calls require the paired save-around-call
	// policy. In loop-phi-only mode, leave every function containing one on the
	// established allocator path.
	if( ctx->ncalls[jit->instr_count] && !(jit->cfg.regopt & JIT_REGOPT_CALL_SAVE) ) return;
	bool local = jit->cfg.phi_loop_pressure;
	int count = jit->instr_count + 1;
	int *live = NULL;
	int *peaks = NULL; // per mode and pressure range, its most live values plus one; 0 until computed
	bool selected[2] = {false,false};
	for(int b=0;b<jit->block_count;b++) {
		eblock *bl = jit->blocks + b;
		if( live == NULL && bl->phi_count ) {
			live = (int*)hl_zalloc(&jit->falloc,sizeof(int) * count * 2);
			peaks = (int*)hl_zalloc(&jit->falloc,sizeof(int) * jit->block_count * 2);
			for(int i=1;i<nvalues;i++) {
				value_info *u = VAL(i);
				if( u->last_read <= u->start ) continue;
				int *bank = live + REG_MODE(u->mode) * count;
				bank[u->start]++;
				bank[u->last_read < count ? u->last_read : count - 1]--;
			}
			for(int m=0;m<2;m++)
				for(int i=1;i<count;i++)
					live[m * count + i] += live[m * count + i - 1];
		}
		// A loop too crowded for all its float phis may still hold them, or some of them.
		bool fitted = local && bl->loop_end > 0 && bl->phi_count && regs_fit_float_phis(ctx,bl,live + count);
		if( fitted ) {
			selected[1] = true;
			memset(peaks + jit->block_count,0,sizeof(int) * jit->block_count);
		}
		for(int p=0;p<bl->phi_count;p++) {
			value_info *v = VAL_REG(bl->phis[p].value);
			if( !v->tracked || !v->debug_loop ) continue;
			// The baseline interval runs to the end of every enclosing loop, so a call anywhere in an
			// outer loop would reject an inner phi. A register phi lives to its own back edge or its
			// last use: judge its own loop, and regs_assign rejects it if a later use crosses a call.
			int end = bl->loop_end > 0 && bl->loop_end < v->last_read ? bl->loop_end : v->last_read;
			bool across = ctx->ncalls[end] != ctx->ncalls[v->start + 1];
			if( across && (!ctx->hot_calls || ctx->hot_calls[end] != ctx->hot_calls[v->start + 1]) ) continue;
			int mode = REG_MODE(v->mode);
			if( fitted && mode ) continue;
			int *cached = peaks + mode * jit->block_count + (local ? b : 0);
			if( !*cached ) {
				int first = local ? bl->start_pos : 0;
				int last = count - 1;
				if( local ) {
					int range_end = bl->loop_end > 0 ? bl->loop_end : end;
					if( range_end < last ) last = range_end;
				}
				int peak = 0;
				for(int i=first;i<=last;i++)
					if( live[mode * count + i] > peak ) peak = live[mode * count + i];
				*cached = peak + 1;
			}
			int peak = *cached - 1;
			reg_config *config = REG_CFG(mode);
			int registers = config->nscratchs + config->npersists;
			// Judged by its loop, a phi only has to fit with what is live there: values the loop merely carries are
			// spilled first when its body needs the registers. Judged by the whole function, a float phi only needs a
			// register for itself (XMM copies are cheap and there is no callee-saved policy to disturb), and crowded
			// integer banks keep half the bank free, or in a large one (AArch64) eight registers spare.
			if( local ? peak <= registers : (peak * (mode ? 1 : 2) <= registers || peak + 8 <= registers) )
				v->register_phi = selected[mode] = true;
		}
	}
	if( selected[0] || selected[1] ) {
		for(int i=1;i<nvalues;i++) {
			value_info *v = VAL(i);
			// A bank won by the whole function's peak takes all its phis, those across calls included.
			if( !local && i >= jit->value_count && selected[REG_MODE(v->mode)] ) v->register_phi = true;
			v->first_read = v->last_read = -1;
			v->tot_reads = 0;
			v->pref_reg = UNUSED;
			int_arr_free(&v->reads);
		}
		for(int i=0;i<jit->block_count;i++) int_arr_free(&ctx->blocks_phis[i]);
		ctx->cur_block = NULL;
		ctx->has_direct_call = false;
		regs_compute_liveness(ctx);
		regs_extend_debug_liveness(ctx);
	}
}

// Keep live values in allocation order for spill tie breaks. Removing each expired
// value separately would search the set again and shift the suffix for every one.
static int expire_live( values *set, int pos, int next ) {
	int kept = 0;
	for_iter(values,v,*set) {
		if( v->last_read <= pos ) continue;
		set->values[kept++] = v;
		if( v->last_read < next ) next = v->last_read;
	}
	set->cur = kept;
	return next;
}

static void regs_assign_regs( regs_ctx *ctx ) {
	jit_ctx *jit = ctx->jit;
	// assign args
	call_regs regs = {0};
	int args_count = 0;
	for(int i=1;i<=ctx->jit->fun->type->fun->nargs;i++) {
		value_info *v = VAL(i);
		einstr *e = ctx->jit->instrs + ctx->jit->values_writes[i];
		int size = hl_emit_mode_sizes[e->mode];
		if( size <= 0 && e->mode != M_VOID ) jit_assert();
		ereg r = get_call_reg(ctx,regs,e->mode);
		if( !IS_NULL(r) ) {
			ereg p = live_across_call(ctx,v,0) ? alloc_persist(ctx,REG_MODE(e->mode)) : UNUSED;
			if( !IS_NULL(p) ) {
				v->reg = p;
				live_add(ctx, &ctx->persists, v);
			} else {
				v->reg = r;
				live_add(ctx, &ctx->scratch, v);
			}
		}
	if( IS_NULL(r) || IS_WINCALL64 ) {
		// use existing stack storage
		int stride = ctx->jit->cfg.stack_arg_size ? ctx->jit->cfg.stack_arg_size : HL_WSIZE;
		v->stack_pos = 2 * HL_WSIZE + args_count++ * stride;
		if( IS_NULL(r) ) v->reg = MK_STACK_REG(v->stack_pos);
	}
	}
	// assign registers
	int write_index = 1;
	for(int cur_op=0;cur_op<jit->instr_count;cur_op++) {
		einstr e = jit->instrs[cur_op];
		value_info *write = NULL;
#		ifdef HL_DEBUG
		int eid = (jit->fun->findex << 16) | cur_op;
		__ignore(&eid);
#		endif
		ctx->cur_op = cur_op;


		if( write_index < jit->value_count && jit->values_writes[write_index] == cur_op ) {
			write = VAL(write_index++);
			// try to preserve ops in the from  A = A op B
			if( (e.op == UNOP || e.op == BINOP) && (e.size_offs < OJitArrayGet || e.size_offs > OJitArrayGetUnchecked) && write->pref_reg == UNUSED ) {
				value_info *v = VAL_REG(e.a);
				if( IS_REG(v->reg) && REG_MODE(v->mode) == REG_MODE(write->mode) ) write->pref_reg = v->reg;
			}
		}

		if( cur_op >= ctx->live_expiry ) {
			int expiry = expire_live(&ctx->scratch,cur_op,0x7FFFFFFF);
			ctx->live_expiry = expire_live(&ctx->persists,cur_op,expiry);
		}

		if( IS_CALL(e.op) ) {
			ereg *args = hl_emit_get_args(ctx->jit->emit,&e);
			call_regs regs = {0};
			bool will_scratch = e.mode != M_NORET;
			// Argument moves on a terminating edge cannot affect the continuing path.
			// flush_movs handles overlapping sources. Keep protecting indirect targets.
			bool terminal = !will_scratch && !jit->mod->debug && !ctx->has_try && (jit->cfg.regopt & JIT_REGOPT_NORET);
			value_info *vcall = e.op == CALL_REG ? VAL_REG(e.a) : NULL;
			if( will_scratch ) {
				for_iter_back(values,v2,ctx->scratch) {
					if( v2->last_read > cur_op ) {
						if( v2->save_calls ) int_arr_add(ctx->call_saved[cur_op],v2->id);
						else spill(ctx,v2);
					}
				}
			}
			for(int k=0;k<e.nargs;k++) {
				if( !REG_IS_VAL(args[k]) ) continue;
				value_info *v = VAL_REG(args[k]);
				ereg r = get_call_reg(ctx,regs,v->mode);
				if( !IS_NULL(r) ) {
					value_info *cur = regs_current(ctx,r);
					if( !terminal && cur && cur != v && !cur->save_calls )
						spill(ctx,cur);
					if( vcall && vcall->reg == r )
						spill(ctx,vcall);
				}
			}
			if( will_scratch ) {
				for_iter_back(values,v,ctx->scratch)
					if( !v->save_calls ) values_remove(&ctx->scratch,v);
			}
		}
		switch( e.op ) {
		case BLOCK:
			{
				eblock *bl = jit->blocks + e.size_offs;
				for(int k=0;k<bl->phi_count;k++) {
					ephi *p = bl->phis + k;
					value_info *v = VAL_REG(p->value);
					for(int n=0;n<p->nvalues;n++) {
						value_info *vn = VAL_REG(p->values[n]);
						// ignore previously set pref_reg (minimize moves)
						if( IS_REG(vn->reg) && !regs_current(ctx,vn->reg) ) {
							v->pref_reg = vn->reg;
							break;
						}
					}
					regs_assign(ctx, v);
				}
			}
			break;
		case CATCH:
			{
				for_iter_back(values,v2,ctx->scratch)
					spill(ctx,v2);
				for_iter_back(values,v3,ctx->persists)
					spill(ctx,v3);
			}
			break;
		case ALLOC_STACK:
			write->reg = MK_STACK_OFFS(regs_alloc_stack(ctx, e.size_offs));
			continue;
		case LOAD_ARG:
			if( write->reg == UNUSED )
				regs_assign(ctx, write); // assign for stack reg
			continue;
		case ADDRESS:
			{
				if( REG_KIND(e.a) == R_CONST ) jit_assert();
				value_info *v = VAL_REG(e.a);
				spill(ctx, v);
				break;
			}
		default:
			break;
		}
		if( write ) regs_assign(ctx, write);
	}
	// assign stack regs
	int nvalues = jit->value_count + jit->phi_count;
	int persist_count = ctx->persists_uses[0] + ctx->persists_uses[1];
	int persist_size = persist_count * get_persist_slot_size(ctx);
	ctx->stack_offset = persist_size + jit_pad_size(persist_size,jit->cfg.stack_align);
	for(int i=0;i<nvalues;i++) {
		value_info *v = ctx->values + i;
		if( v->reg == UNUSED ) v->reg = MK_STACK_REG(v->stack_pos);
		v->reg = shift_local(ctx, v->reg);
	}
}

static void flush_movs( regs_ctx *ctx, bool cond ) {
	int_arr movs = ctx->pack_movs;
	while( true ) {
		int size = int_arr_count(movs);
		if( !size ) break;
		bool cycle = true;
		for(int k=0;k<size;k+=3) {
			ereg to = int_arr_get(movs,k);
			ereg from = int_arr_get(movs,k+1);
			if( to == from ) {
				int_arr_remove_range(&movs,k,3);
				cycle = false;
				continue;
			}
			bool read = false;
			for(int k2=1;k2<size;k2+=3) {
				ereg from = int_arr_get(movs,k2);
				if( from == to ) {
					read = true;
					break;
				}
			}
			if( !read ) {
				ereg from = int_arr_get(movs,k+1);
				int mode = int_arr_get(movs,k+2);
				bool cmov = cond && IS_REG(to);
				if( ctx->counting_phis && ctx->jit->regstats_enabled ) ctx->jit->regstats_phi_moves++;
				regs_emit(ctx,to,cmov?CMOV:MOV,from,UNUSED,mode,0);
				int_arr_remove_range(&movs,k,3);
				cycle = false;
				break;
			}
		}
		if( cycle ) {
			ereg to = int_arr_get(movs,0);
			ereg from = int_arr_get(movs,1);
			int mode = int_arr_get(movs,2);
			bool cmov = cond && (IS_REG(to) || IS_REG(from));
			if( ctx->counting_phis && ctx->jit->regstats_enabled ) ctx->jit->regstats_phi_moves++;
			regs_emit(ctx,UNUSED,cmov?CXCHG:XCHG,to,from,IS_FLOAT(mode)?M_F64:M_PTR,0);
			int_arr_remove_range(&movs,0,3);
			size -= 3;
			for(int k=1;k<size;k+=3) {
				if( int_arr_get(movs,k) == to )
					movs.values[k] = from;
				else if( int_arr_get(movs,k) == from )
					movs.values[k] = to;
			}
		}
	}
	ctx->pack_movs = movs;
	int_arr_reset(&ctx->pack_movs);
}

typedef enum {
	PHI_COND = 0,
	PHI_NEXT = 1,
	PHI_JUMP = 2,
} phi_edges;

static void flush_phis( regs_ctx *ctx, eblock *b, phi_edges edges ) {
	if( !b ) return;
	jit_ctx *jit = ctx->jit;
	int bid = (int)(b - jit->blocks);
	int_arr arr = ctx->blocks_phis[bid];
	int idx = 0;
	int_arr movs = ctx->pack_movs;

	while( idx < int_arr_count(arr) ) {
		ereg a = int_arr_get(arr,idx++);
		ereg b = int_arr_get(arr,idx++);
		int bcount = int_arr_get(arr,idx++);
		if( edges != PHI_JUMP && (edges == PHI_NEXT) != (bcount == 1) )
			continue;
		value_info *from = VAL_REG(a);
		value_info *to = VAL_REG(b);
		if( from->reg == to->reg ) continue;
		int size = int_arr_count(movs);
		bool dup = false;
		for(int k=0;k<size;k+=3) {
			if( int_arr_get(movs,k) == to->reg && int_arr_get(movs,k+1) == from->reg ) {
				dup = true;
				break;
			}
		}
		if( !dup ) {
			int_arr_add(movs, to->reg);
			int_arr_add(movs, from->reg);
			int_arr_add(movs, from->mode);
		}
	}
	ctx->pack_movs = movs;
	bool cond = edges == PHI_COND;
	if( !cond )
		int_arr_free(&ctx->blocks_phis[bid]);
	ctx->counting_phis = true;
	flush_movs(ctx, cond);
	ctx->counting_phis = false;
}

// Use only scratch registers left unused by the entire allocation. Entry loads
// cannot overwrite incoming arguments, and no returning call can clobber them.
// Keep address-taken values in their assigned slots. Match literals by bits.
static void hoist_loop_constants( regs_ctx *ctx ) {
	jit_ctx *jit = ctx->jit;
	if( !ctx->has_loop_constants || !(jit->cfg.regopt & JIT_REGOPT_LOOP_CONST) || jit->mod->debug || ctx->has_try ||
		ctx->ncalls[jit->instr_count] ) return;
	reg_config *cfg = &jit->cfg.floats;
	bool used[128] = {false};
	for(int i=0;i<cfg->nargs;i++) used[REG_REG(cfg->arg[i])] = true;
	for(int i=1;i<jit->value_count + jit->phi_count;i++) {
		ereg r = VAL(i)->reg;
		if( IS_REG(r) ) used[REG_REG(r)] = true;
	}
	int first = ctx->emit_pos, next = 0;
	for(int i=1;i<jit->value_count;i++) {
		value_info *v = VAL(i);
		if( !v->loop_constant || v->last_read < 0 || !IS_REG(v->reg) ) continue;
		einstr *load = jit->instrs + v->start;
		int k = first;
		while( k < ctx->emit_pos && (ctx->instrs[k].mode != load->mode || ctx->instrs[k].value != load->value) ) k++;
		if( k == ctx->emit_pos ) {
			while( next < cfg->nscratchs && used[REG_REG(cfg->scratch[next])] ) next++;
			if( next == cfg->nscratchs ) continue;
			regs_write_instr(ctx,load,cfg->scratch[next++]);
		}
		v->reg = ctx->out_write[k];
		v->hoisted = true;
	}
}

static void regs_emit_instrs( regs_ctx *ctx ) {
	jit_ctx *jit = ctx->jit;
	eblock *cur_block = NULL;
	call_regs regs = {0};
	int write_index = 1;
	ctx->pos_map[0] = 0;

	int persist_count = ctx->persists_uses[0] + ctx->persists_uses[1];
	int persist_size = persist_count * get_persist_slot_size(ctx);
	int stack_offset = ctx->stack_size + ctx->stack_offset - persist_size;
	// Keep the alignment calculation in terms of the target's saved-register
	// slot while retaining the logical offsets used by the debugger and shared
	// IR. AArch64 saves each GPR/D register in one 8-byte slot and rounds the
	// aggregate frame to the ABI's 16-byte alignment.
	int persist_slot = get_persist_slot_size(ctx);
	int push_size = HL_WSIZE * 2 + persist_count * persist_slot; // FP/LR + saved registers
	if( jit->cfg.stack_align ) {
		int align = (stack_offset + push_size) % jit->cfg.stack_align;
		if( align ) stack_offset += jit->cfg.stack_align - align;
	}
	if( IS_WINCALL64 && ctx->has_direct_call )
		stack_offset += 0x20;

	for(int cur_op=0;cur_op<jit->instr_count;cur_op++) {
		einstr e = jit->instrs[cur_op];
		ereg *ret_val = NULL;
		int nread;
		int instr_stack_offset = 0;
		ctx->cur_op = cur_op;

		value_info *vout = NULL;
		ereg out = UNUSED;
		if( write_index < jit->value_count && jit->values_writes[write_index] == cur_op ) {
			vout = VAL(write_index++);
			out = vout->reg;
		}

		if( IS_CALL(e.op) ) {
			int_arr saved = {0};
			if( ctx->call_saved ) saved = ctx->call_saved[cur_op];
			for(int k=0;k<int_arr_count(saved);k++) {
				value_info *v = VAL_REG(int_arr_get(saved,k));
				if( IS_REG(v->reg) ) regs_emit_mov(ctx,shift_local(ctx,MK_STACK_REG(v->stack_pos)),v->reg,v->mode);
			}
			ereg *args = hl_emit_get_args(ctx->jit->emit,&e);
			call_regs regs = {0};
			int stack_args = 0;
			bool stack_slots[256] = {false};
			bool native_layout = (e.op == CALL_PTR && ctx->jit->cfg.native_stack_layout != NATIVE_STACK_LAYOUT_HL);
			int native_offsets[256];
			int native_total = 0;
			if( native_layout ) {
				if( e.nargs > (int)(sizeof(native_offsets) / sizeof(native_offsets[0])) )
					jit_error("too many native call args");
				native_total = compute_native_stack_layout(ctx,&e,args,native_offsets);
			}
			for(int k=0;k<e.nargs;k++) {
				value_info *v = REG_IS_VAL(args[k]) ? VAL_REG(args[k]) : NULL;
				emit_mode mode = v ? v->mode : M_I32;
				ereg r = get_call_reg(ctx,regs,mode);
				if( IS_NULL(r) ) {
					if( !native_layout ) {
						stack_args += get_stack_size(ctx,mode);
						stack_slots[k] = true;
					}
				} else if( !v || r != v->reg ) {
					int_arr_add(ctx->pack_movs,r);
					int_arr_add(ctx->pack_movs,v ? v->reg : args[k]);
					int_arr_add(ctx->pack_movs,mode);
				}
			}
			if( native_layout && native_total > 0 ) {
				regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,M_PTR,-native_total);
				for(int k=0;k<e.nargs;k++) {
					if( native_offsets[k] < 0 ) continue;
					value_info *v = REG_IS_VAL(args[k]) ? VAL_REG(args[k]) : NULL;
					emit_mode mode = v ? v->mode : M_I32;
					ereg src_reg = v ? v->reg : args[k];
					regs_emit(ctx,UNUSED,STORE,ctx->jit->cfg.stack_reg,src_reg,mode,native_offsets[k]);
				}
				instr_stack_offset = native_total;
			} else if( stack_args > 0 ) {
				int offset = 0;
				if( jit->cfg.stack_align ) {
					int align = stack_args % jit->cfg.stack_align;
					if( align ) offset = jit->cfg.stack_align - align;
				}
				if( jit->cfg.stack_stores ) {
					// The layout the pushes would leave: the first stack argument lowest, the padding above the last.
					regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,0,-(offset + stack_args));
					int slot = 0;
					for(int k=0;k<e.nargs;k++) {
						if( !stack_slots[k] ) continue;
						value_info *v = VAL_REG(args[k]);
						emit_mode mode = IS_FLOAT(v->mode) ? v->mode : M_PTR;
						regs_emit(ctx,UNUSED,STORE,jit->cfg.stack_reg,v->reg,mode,slot);
						slot += get_stack_size(ctx,v->mode);
					}
				} else {
					if( offset )
						regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,0,-offset);
					for(int k=e.nargs-1;k>=0;k--) {
						if( stack_slots[k] ) {
							value_info *v = REG_IS_VAL(args[k]) ? VAL_REG(args[k]) : NULL;
							EMIT(PUSH,VAL_REG(args[k])->reg,UNUSED,v && IS_FLOAT(v->mode) ? v->mode : M_PTR);
						}
					}
				}
				if( IS_WINCALL64 ) {
					regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,0,-0x20);
					offset += 0x20;
				}
				instr_stack_offset = stack_args+offset;
			}
			flush_movs(ctx,0);
			e.nargs = 0xFF;
			e.size_offs = stack_args;
			if( vout && vout->last_read > cur_op )
				ret_val = &REG_CFG(REG_MODE(e.mode))->ret;
			else if( e.mode != M_NORET ) {
				e.mode = M_VOID; // ignore output
				out = UNUSED;
			}
			if( e.op == CALL_REG )
				e.a = VAL_REG(e.a)->reg;
		} else {
			ereg *regs[2];
			nread = hl_emit_get_regs(&e,regs);
			for(int k=0;k<nread;k++) {
				ereg *r = regs[k];
				if( !REG_IS_VAL(*r) ) continue;
				value_info *v = VAL_REG(*r);
				*r = v->reg;
			}
		}
		switch( e.op ) {
		case ALLOC_STACK:
		case CATCH:
			break;
		case BLOCK:
			cur_block = jit->blocks + e.size_offs;
			break;
		case LOAD_CONST:
			// Folded immediates and constants loaded at entry need no local load.
			if( vout && (vout->last_read < 0 || vout->hoisted) ) break;
			regs_write_instr(ctx, &e, out);
			break;
		case LOAD_ARG:
			{
				ereg def = get_call_reg(ctx,regs,e.mode);
				if( def && out != def )
					regs_emit_mov(ctx,out,def,e.mode);
				else
					regs_write_instr(ctx, &e, out);
			}
			break;
		case ENTER:
			{
				EMIT(PUSH,jit->cfg.stack_pos,UNUSED,M_PTR);
				regs_emit_mov(ctx,jit->cfg.stack_pos,jit->cfg.stack_reg,M_PTR);
				if( !jit->cfg.stack_stores ) {
					for(int i=0;i<ctx->persists_uses[0];i++)
						EMIT(PUSH,ctx->jit->cfg.regs.persist[i],UNUSED,M_PTR);
					for(int i=0;i<ctx->persists_uses[1];i++)
						EMIT(PUSH,ctx->jit->cfg.floats.persist[i],UNUSED,M_F64);
				}
				// A frame of a page or more is touched a page at a time from the top before SP moves past it. Skipping
				// the stack's guard page faults on Windows (whose stack grows a page at a time), and lands silently in
				// whatever lies below a thread's stack elsewhere. The loads go through the frame pointer, which stays
				// 16-byte aligned: SP may be 8 modulo 16 after the saved registers, and AArch64 faults on loads through it.
				int frame_size = persist_size + stack_offset;
				if( stack_offset && frame_size >= STACK_PROBE_SIZE ) {
					int fp = REG_REG(jit->cfg.stack_pos);
					for(int offs=STACK_PROBE_SIZE;offs<frame_size;offs+=STACK_PROBE_SIZE)
						EMIT(TEST,MK_ADDR(fp,-offs),UNUSED,M_I32);
					EMIT(TEST,MK_ADDR(fp,-frame_size),UNUSED,M_I32);
				}
				if( jit->cfg.stack_stores ) {
					// The saved registers take the slots the pushes would, below the frame pointer, written after one SP
					// adjustment for them and the locals together.
					if( frame_size )
						regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,M_PTR,-frame_size);
					for(int i=0;i<persist_count;i++)
						regs_emit_mov(ctx,persist_slot_addr(ctx,i),persist_reg(ctx,i),persist_mode(ctx,i));
				} else if( stack_offset )
					regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,M_PTR,-stack_offset);
				hoist_loop_constants(ctx);
			}
			break;
		case PUSH_ADDR:
			regs_write_instr(ctx, &e, out);
			int_arr_add(ctx->jump_regs, ctx->emit_pos - 1);
			int_arr_add(ctx->jump_regs, cur_op + 1 + e.size_offs);
			break;
		case JCOND:
		case JUMP:
		case JUMP_TABLE:
			{
				bool noret = e.op == JCOND && e.mode == M_NORET;
				// The emitter reaches a table's targets through edge blocks of their own, which carry the moves.
				if( e.op == JUMP_TABLE && cur_block && int_arr_count(ctx->blocks_phis[cur_block - jit->blocks]) ) jit_assert();
				if( !noret && e.op != JUMP_TABLE ) flush_phis(ctx,cur_block, e.op == JCOND ? PHI_COND: PHI_JUMP);
				if( e.op == JUMP_TABLE ) {
					// copy args (remap later)
					hl_emit_store_table(jit->emit,&e,hl_emit_get_args(jit->emit,&e),e.nargs);
				}
				regs_write_instr(ctx, &e, out);
				int_arr_add(ctx->jump_regs, ctx->emit_pos - 1);
				int_arr_add(ctx->jump_regs, cur_op + 1 + (e.op == JUMP_TABLE ? 0 : e.size_offs));
				if( e.op == JCOND && !noret ) flush_phis(ctx,cur_block, PHI_NEXT);
			}
			break;
		case RET:
			if( e.a ) {
				ereg ret = REG_CFG(REG_MODE(e.mode))->ret;
				if( e.a != ret )
					regs_emit_mov(ctx, ret, e.a, e.mode);
			}
#			ifdef WIN64_UNWIND_TABLES
			// if we have our stack offset just after a call, the unwind algorithm
			// will subtract and create invalid stack frame. this is because we do
			// not register the stack offset in our unwind table so all functions
			// can share the same definition
			if( (ctx->emit_pos && IS_CALL(ctx->instrs[ctx->emit_pos-1].op)) ||
				(!stack_offset && ctx->emit_pos > 1 && ctx->instrs[ctx->emit_pos-1].op == STACK_OFFS && IS_CALL(ctx->instrs[ctx->emit_pos-2].op)) )
				EMIT(NOP,UNUSED,UNUSED,M_NONE);
#			endif
			if( ctx->epilog_pos >= 0 ) {
				regs_emit(ctx,UNUSED,JUMP,UNUSED,UNUSED,M_NONE,ctx->epilog_pos - (ctx->emit_pos + 1));
				break;
			}
			{
				int epilog_start = ctx->emit_pos;
				if( ctx->jit->cfg.clear_stack_on_return && stack_offset ) {
					// A conservative stack scan can retain a managed value from a
					// returned JIT frame until the caller reuses its slots. Clear the
					// local frame while SP still addresses its bottom; saved registers
					// and FP/LR live above stack_offset. The epilog is shared, so a
					// function clears its frame in one place however many returns it has.
					int clear = 0;
					while( clear + HL_WSIZE <= stack_offset ) {
						regs_emit(ctx,UNUSED,STORE,ctx->jit->cfg.stack_reg,MK_CONST(0),M_PTR,clear);
						clear += HL_WSIZE;
					}
					if( clear < stack_offset )
						regs_emit(ctx,UNUSED,STORE,ctx->jit->cfg.stack_reg,MK_CONST(0),M_I32,clear);
				}
				if( jit->cfg.stack_stores ) {
					for(int i=persist_count-1;i>=0;i--)
						regs_emit_mov(ctx,persist_reg(ctx,i),persist_slot_addr(ctx,i),persist_mode(ctx,i));
					if( persist_size + stack_offset )
						regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,M_PTR,persist_size + stack_offset);
				} else {
					if( stack_offset )
						regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,M_PTR,stack_offset);
					for(int i=ctx->persists_uses[1]-1;i>=0;i--)
						EMIT(POP,ctx->jit->cfg.floats.persist[i],UNUSED,M_F64);
					for(int i=ctx->persists_uses[0]-1;i>=0;i--)
						EMIT(POP,ctx->jit->cfg.regs.persist[i],UNUSED,M_PTR);
				}
				EMIT(POP,jit->cfg.stack_pos,UNUSED,M_PTR);
				EMIT(RET,UNUSED,UNUSED,M_NONE);
				if( ctx->emit_pos - epilog_start >= 6 )
					ctx->epilog_pos = epilog_start;
			}
			break;
		case MOV:
			if( out == e.a ) break;
			// fallthrough
		default:
			if( e.op == ADDRESS ) {
				e.op = LEA;
				if( REG_KIND(e.a) != R_REG_PTR ) jit_assert();
				e.a = (e.a & ~R_REG_PTR) | R_REG;
			}
			if( ret_val && out ) {
				regs_write_instr(ctx, &e, *ret_val);
				regs_emit_mov(ctx, out, *ret_val, e.mode);
			} else
				regs_write_instr(ctx, &e, out);
			break;
		}
		if( instr_stack_offset )
			regs_emit(ctx,UNUSED,STACK_OFFS,UNUSED,UNUSED,M_PTR,instr_stack_offset);
		if( IS_CALL(e.op) && e.mode != M_NORET ) {
			int_arr saved = {0};
			if( ctx->call_saved ) saved = ctx->call_saved[cur_op];
			for(int k=0;k<int_arr_count(saved);k++) {
				value_info *v = VAL_REG(int_arr_get(saved,k));
				if( IS_REG(v->reg) ) regs_emit_mov(ctx,v->reg,shift_local(ctx,MK_STACK_REG(v->stack_pos)),v->mode);
			}
		}
		if( cur_block && cur_block->end_pos == cur_op+1 )
			flush_phis(ctx,cur_block,PHI_NEXT);
		if( ctx->call_saved ) int_arr_free(&ctx->call_saved[cur_op]);
		ctx->pos_map[cur_op+1] = ctx->emit_pos;
	}
}

void hl_regs_flush( jit_ctx *jit ) {
	regs_ctx *ctx = jit->regs;
	if( ctx->flushed ) return;
	ctx->flushed = true;
	jit->reg_instr_count = ctx->emit_pos;
	jit->reg_instrs = ctx->instrs;
	jit->reg_writes = ctx->out_write;
	jit->reg_pos_map = ctx->pos_map;
	if( ctx->pos_map ) ctx->pos_map[ctx->cur_op+1] = ctx->emit_pos;
	hl_emit_remap_jumps(jit->emit, &ctx->jump_regs, ctx->instrs, ctx->pos_map);

	int_arr regs_track = {0};

	// register persist backup for debugger
	int nsaved = 0;
	for(int mode=0;mode<2;mode++) {
		reg_config *cfg = mode ? &jit->cfg.floats : &jit->cfg.regs;
		for(int i=0;i<ctx->persists_uses[mode];i++) {
			int_arr_add(regs_track, -1);
			int_arr_add(regs_track, -(++nsaved) * HL_WSIZE); // offset from EBP
			int_arr_add(regs_track, 0);
			int_arr_add(regs_track, cfg->persist[i]);
		}
	}

	// register variables ranges for debugger
	int nargs = jit->fun->type->fun->nargs;
	int end_pos = ctx->emit_pos;
	for(int i=0;i<jit->value_count + jit->phi_count;i++) {
		value_info *v = VAL(i);
		if( v->tracked && v->reg ) {
			int start = ctx->pos_map[v->start];
			if( v->id < 0 && start > 0 ) start--;
			int end = v->id < 0 && v->last_read >= 0 && v->last_read < jit->instr_count ? ctx->pos_map[v->last_read + 1] : end_pos;
			int assign;
			if( v->tracked < 0 )
				assign = -v->tracked - 1;
			else
				assign = nargs + ASSIGN_POS(jit->fun, v->tracked - 1);
			int_arr_add(regs_track, assign);
			int_arr_add(regs_track, start);
			int_arr_add(regs_track, end);
			int_arr_add(regs_track, v->reg);
		}
	}
	jit->regs_track = regs_track.values;
	jit->regs_track_count = regs_track.cur;
}

void hl_regs_function( jit_ctx *jit ) {
	regs_ctx *ctx = jit->regs;
	int nvalues = jit->value_count + jit->phi_count;
	memset(ctx->persists_uses,0,sizeof(ctx->persists_uses));
	free(ctx->pos_map);
	ctx->flushed = false;
	ctx->has_direct_call = false;
	ctx->pos_map = (int*)malloc((jit->instr_count + 1) * sizeof(int));
	ctx->emit_pos = 0;
	ctx->cur_op = 0;
	ctx->stack_size = 0;
	ctx->epilog_pos = -1;
	jit->reg_instrs = NULL;
	values_free(&ctx->scratch);
	values_free(&ctx->persists);
	ctx->live_expiry = 0x7FFFFFFF;
	int_arr_free(&ctx->jump_regs);
	int_arr_free(&ctx->pack_movs);
	ctx->cur_block = NULL;
	ctx->ncalls = (int*)hl_malloc(&jit->falloc,sizeof(int) * (jit->instr_count + 1));
	ctx->call_saved = NULL;
	ctx->call_weights = NULL;
	ctx->loop_weights = NULL;
	ctx->hot_calls = NULL;
	ctx->has_loop_constants = false;
	ctx->has_try = false;
	if( jit->cfg.regopt && !jit->mod->debug ) {
		for(int i=0;i<jit->fun->nops;i++) if( jit->fun->ops[i].op == OTrap || jit->fun->ops[i].op == OCleanupTrap ) ctx->has_try = true;
	}
	ctx->blocks_phis = (int_arr*)hl_zalloc(&jit->falloc,sizeof(int_arr) * jit->block_count);
	ctx->values = (value_info*)hl_zalloc(&jit->falloc,sizeof(value_info) * nvalues);
	for(int i=1;i<nvalues;i++) {
		value_info *v = VAL(i);
		v->reg = UNUSED;
		v->pref_reg = UNUSED;
		v->stack_pos = INVALID;
		v->first_read = v->last_read = -1;
		v->overwrite = -1;
		v->register_phi = false;
		if( i < jit->value_count ) {
			v->id = i;
			v->start = jit->values_writes[i];
			v->mode = jit->instrs[v->start].mode;
		} else {
			v->id = -(i-jit->value_count) - 1;
			v->mode = M_NONE;
		}
	}
	for(int i=0;i<jit->track_count;i++) {
		int v = jit->values_track[(i<<1)|1];
		if( VIDX(v) >= nvalues ) jit_assert();
		VAL_REG(v)->tracked = jit->values_track[i<<1] + 1;
	}
	for(int b=0;b<jit->block_count;b++) {
		eblock *bl = jit->blocks + b;
		for(int p=0;p<bl->phi_count;p++) {
			ephi *ph = bl->phis + p;
			value_info *v = VAL_REG(ph->value);
			v->start = bl->start_pos;
			v->mode = ph->mode;
			for(int k=0;k<ph->nvalues;k++) {
				if( ph->blocks[k] >= b ) v->debug_loop = true;
				int t = VAL_REG(ph->values[k])->tracked;
				if( t && (!v->tracked || t < v->tracked) ) v->tracked = t;
			}
		}
	}
	regs_compute_liveness(ctx);
	regs_extend_debug_liveness(ctx);
	if( (jit->cfg.regopt & JIT_REGOPT_CALL_SAVE) && !jit->mod->debug && !ctx->has_try && ctx->ncalls[jit->instr_count] ) {
		// Build call metadata only for returning calls crossed by loop phis. The
		// allocator never saves another value, so classifying unrelated calls is
		// pure compile-time overhead.
		int *relevant_calls = (int*)hl_zalloc(&jit->falloc,sizeof(int) * (jit->instr_count + 1));
		bool potential = false;
		for(int i=jit->value_count;i<nvalues;i++) {
			value_info *v = VAL(i);
			if( !v->tracked || !v->debug_loop || v->last_read <= v->start ) continue;
			if( ctx->ncalls[v->last_read] == ctx->ncalls[v->start + 1] ) continue;
			potential = true;
			relevant_calls[v->start + 1]++;
			relevant_calls[v->last_read]--;
		}
		if( potential ) {
			ctx->call_policy = (int*)hl_zalloc(&jit->falloc,sizeof(int) * jit->block_count);
			ctx->call_seen = (int*)hl_zalloc(&jit->falloc,sizeof(int) * jit->block_count);
			ctx->call_work = (int*)hl_malloc(&jit->falloc,sizeof(int) * jit->block_count);
			ctx->hot_calls = (int*)hl_zalloc(&jit->falloc,sizeof(int) * (jit->instr_count + 1));
			eblock *call_block = jit->blocks;
			int eligible = 0, relevant = 0;
			for(int i=0;i<jit->instr_count;i++) {
				einstr *e = jit->instrs + i;
				if( e->op == BLOCK ) call_block = jit->blocks + e->size_offs;
				relevant += relevant_calls[i];
				bool hot = relevant && IS_CALL(e->op) && e->mode != M_NORET && mandatory_loop_call(ctx,call_block);
				ctx->hot_calls[i+1] = ctx->hot_calls[i] + (hot ? 1 : 0);
				if( relevant && IS_CALL(e->op) && e->mode != M_NORET && !hot ) eligible++;
			}
			if( eligible ) {
				ctx->call_saved = (int_arr*)hl_zalloc(&jit->falloc,sizeof(int_arr) * jit->instr_count);
				ctx->call_weights = (long long*)hl_zalloc(&jit->falloc,sizeof(long long) * (jit->instr_count + 1));
				ctx->loop_weights = (int*)hl_zalloc(&jit->falloc,sizeof(int) * jit->instr_count);
				eblock *block = jit->blocks;
				for(int i=0;i<jit->instr_count;i++) {
					einstr *e = jit->instrs + i;
					if( e->op == BLOCK ) block = jit->blocks + e->size_offs;
					int weight = 1 << (block_loop_depth(block) * 3);
					ctx->loop_weights[i] = weight;
					ctx->call_weights[i+1] = ctx->call_weights[i] + (IS_CALL(e->op) && e->mode != M_NORET ? weight : 0);
				}
			}
		}
	}
	regs_relax_loop_phis(ctx,nvalues);
	regs_assign_regs(ctx);
	jit->regstats_stack_values = 0;
	jit->regstats_loop_stack_phis = 0;
	jit->regstats_phi_moves = 0;
	for(int i=1;jit->regstats_enabled && i<nvalues;i++) {
		value_info *v = VAL(i);
		if( REG_KIND(v->reg) == R_REG_PTR && REG_REG(v->reg) == STACK_REG ) {
			jit->regstats_stack_values++;
			if( v->id < 0 && v->debug_loop ) jit->regstats_loop_stack_phis++;
		}
	}
	regs_emit_instrs(ctx);
	hl_regs_flush(ctx->jit);
}


void hl_regs_alloc( jit_ctx *jit ) {
	regs_ctx *ctx = malloc(sizeof(regs_ctx));
	memset(ctx,0,sizeof(regs_ctx));
	ctx->jit = jit;
	jit->regs = ctx;
}

void hl_regs_free( jit_ctx *jit ) {
	regs_ctx *ctx = jit->regs;
	free(ctx->pos_map);
	free(ctx->instrs);
	free(ctx->out_write);
	free(ctx);
}

