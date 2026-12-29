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
#include <jit.h>
#include "data_struct.h"
#if !defined(HL_WIN) && !defined(HL_CONSOLE)
#include <unistd.h>
#endif
#if defined(HL_LINUX)
#include <sched.h>
#endif
#ifdef __GLIBC__
#include <malloc.h>
#endif

static int hl_jit_os_page_size( void ) {
#if defined(HL_WIN) || defined(HL_CONSOLE)
	return 4096;
#else
	static int cached = 0;
	if( cached == 0 ) {
		long ps = sysconf(_SC_PAGESIZE);
		cached = (ps > 0 && ps <= 0x100000) ? (int)ps : 4096;
	}
	return cached;
#endif
}

HL_THREAD_STATIC_VAR jit_ctx *current_ctx = NULL;

int hl_jit_trampoline = -1;

static hl_alloc callback_alloc = {0};
static ptr_set callback_natives = {0};

void hl_jit_tag_callback( void *native ) {
	ptr_set_add_impl(&callback_alloc,&callback_natives,native);
}

bool hl_jit_is_callback( void *native ) {
	return ptr_set_exists(callback_natives,native);
}

void hl_jit_error( const char *msg, const char *func, int line ) {
	// One thread reports and ends the process; another that fails meanwhile waits for that here.
	if( current_ctx && current_ctx->error_lock ) hl_mutex_acquire(current_ctx->error_lock);
	// The reason first, unbuffered: dumping a half-built function may itself fail.
	fprintf(stderr, "*** JIT ERROR %s:%d (%s)****\n", func, line, msg);
	fflush(stderr);
	if( current_ctx  ) {
		jit_ctx *ctx = current_ctx;
		current_ctx = NULL;
		hl_emit_dump(ctx);
	}
	fflush(stdout);
}

void hl_jit_assert() {
	vdynamic *d = hl_alloc_dynamic(&hlt_bytes);
	d->v.ptr = USTR("Assert");
	hl_throw(d);
}

void hl_emit_alloc( jit_ctx *jit );
void hl_emit_free( jit_ctx *jit );
void hl_emit_function( jit_ctx *jit );
bool hl_emit_final( jit_ctx *jit );
bool hl_emit_prepare( jit_ctx *jit, hl_module *m, jit_shared *s );
vclosure *hl_emit_take_closures( jit_ctx *jit );
void hl_emit_add_closures( jit_ctx *jit, vclosure *list );

void hl_regs_alloc( jit_ctx *jit );
void hl_regs_free( jit_ctx *jit );
void hl_regs_function( jit_ctx *jit );

void hl_codegen_alloc( jit_ctx *jit );
void hl_codegen_init( jit_ctx *jit );
void hl_codegen_free( jit_ctx *jit );
void hl_codegen_flush_consts( jit_ctx *jit );
void hl_codegen_function( jit_ctx *jit );
void hl_codegen_final( jit_ctx *jit );
void hl_codegen_share( jit_ctx *jit, jit_ctx *main );
void hl_codegen_join( jit_ctx *jit, code_ctx *run, unsigned char *output, int base );
void hl_codegen_release( code_ctx *ctx );
int hl_codegen_const_size( jit_ctx *jit );
bool hl_codegen_same( jit_ctx *a, jit_ctx *b );

void hl_jit_init_regs( regs_config *cfg );

jit_ctx *hl_jit_alloc() {
	hl_gc_young_jit_starts();
	// its code would store past a card table set later (gc_young.c)
	if( !hl_gc_young_jit_code() ) hl_gc_undeclared_natives();
	jit_ctx *ctx = (jit_ctx*)malloc(sizeof(jit_ctx));
	memset(ctx,0,sizeof(jit_ctx));
	hl_jit_init_regs(&ctx->cfg);
	const char *stats = getenv("HL_JIT_REGSTATS");
	ctx->regstats_enabled = stats && (atoi(stats) == 1 || atoi(stats) == 2);
	hl_alloc_init(&ctx->falloc);
	hl_emit_alloc(ctx);
	hl_regs_alloc(ctx);
	hl_codegen_alloc(ctx);
	return ctx;
}

int hl_jit_entry_pad( hl_module *m ) {
#ifdef HL_JIT_DIRECT_PATCHABLE_CALLS
	/* Patch generations are only reached through stubs, so only the base module's functions carry the nop. */
	return m->patchable && !m->staging_patch ? HL_JIT_ENTRY_PAD : 0;
#else
	return 0;
#endif
}

int hl_jit_jump_destination( jit_ctx *jit, int target ) {
	// A chain of jumps is as long as the edge blocks in it; the bound keeps a jump to itself from looping.
	for(int hops=0;hops<8 && target < jit->reg_instr_count && jit->reg_instrs[target].op == JUMP;hops++)
		target += jit->reg_instrs[target].size_offs + 1;
	return target;
}

void hl_jit_define_function( jit_ctx *ctx, int start, int size ) {
#ifdef WIN64_UNWIND_TABLES
	int fid = ctx->fdef_index++;
	if( fid >= ctx->mod->unwind_table_size ) jit_assert();
	ctx->mod->unwind_table[fid].BeginAddress = start;
	ctx->mod->unwind_table[fid].EndAddress = start + size;
#endif
}

static bool jit_code_reserve( jit_ctx *ctx, int size ) {
	int pos = ctx->out_pos;
	if( pos + size > ctx->out_max ) {
		int nsize = ctx->out_max ? ctx->out_max * 3 : 4096;
		while( pos + ctx->code_size > nsize ) nsize *= 3;
		unsigned char *nout = malloc(nsize);
		if( !nout ) return false;
		memcpy(nout,ctx->output,pos);
		free(ctx->output);
		ctx->output = nout;
		ctx->out_max = nsize;
	}
	return true;
}

static bool jit_code_append( jit_ctx *ctx ) {
	if( !jit_code_reserve(ctx,ctx->code_size) )
		return false;
	int pos = ctx->out_pos;
	memcpy(ctx->output + pos, ctx->code_instrs, ctx->code_size);
	ctx->out_pos += ctx->code_size;
	return true;
}

void hl_jit_init( jit_ctx *ctx, hl_module *m ) {
	ctx->mod = m;
	hl_jit_tag_callback(hl_dyn_call);
	hl_jit_tag_callback(hl_dyn_call_obj);
#ifdef WIN64_UNWIND_TABLES
	unsigned char version = 1;
	unsigned char flags = 0;
	unsigned char CountOfCodes = 2;
	unsigned char SizeOfProlog = 4;
	unsigned char FrameRegister = 5; // RBP
	unsigned char FrameOffset = 0;
	jit_code_reserve(ctx,64);
#	define B(v)	ctx->output[ctx->out_pos++] = v
#	define UW(offs,code,inf)	B(offs); B((code) | (inf) << 4)
	B((version) | (flags) << 3);
	B(SizeOfProlog);
	B(CountOfCodes);
	B((FrameRegister) | (FrameOffset) << 4);
	UW(4, 3 /*UWOP_SET_FPREG*/, 0);
	UW(1, 0 /*UWOP_PUSH_NONVOL*/, 5);
	while( ctx->out_pos & 15 ) B(0);
#endif
	hl_codegen_init(ctx);
	jit_code_append(ctx);
	ctx->special_code_size = ctx->out_pos;
	/* Machine-code-to-opcode mappings are useful for native crash diagnostics
	   even when the bytecode does not contain source debug tables. */
	m->jit_debug = (hl_debug_infos*)malloc(sizeof(hl_debug_infos) * m->code->nfunctions);
	memset(m->jit_debug, 0, sizeof(hl_debug_infos) * m->code->nfunctions);
}

void hl_jit_free( jit_ctx *ctx, h_bool can_reset ) {
	hl_codegen_free(ctx);
	hl_regs_free(ctx);
	hl_emit_free(ctx);
	hl_free(&ctx->falloc);
	hl_free(&ctx->galloc);
	/* Final code lives in executable memory; the assembly buffer is temporary. */
	free(ctx->output);
	free(ctx);
}

void hl_jit_reset( jit_ctx *ctx, hl_module *m ) {
}

// Diagnostic process totals include every compilation, including hot patches.
// No allocation decisions depend on these counters. Output goes to stderr.
static unsigned long long regstats_totals[6];
static int regstats_mode = -1;
static void regstats_exit(void) {
	fprintf(stderr,"HL_JIT_REGSTATS total functions=%llu instructions=%llu stack_values=%llu loop_stack_phis=%llu phi_moves=%llu code_bytes=%llu\n",
		regstats_totals[0],regstats_totals[1],regstats_totals[2],regstats_totals[3],regstats_totals[4],regstats_totals[5]);
}
static void regstats_record(jit_ctx *ctx) {
	if( !ctx->regstats_enabled ) return;
	if( regstats_mode < 0 ) {
		const char *option = getenv("HL_JIT_REGSTATS");
		regstats_mode = option ? atoi(option) : 0;
		if( regstats_mode ) atexit(regstats_exit);
	}
	if( !regstats_mode ) return;
	regstats_totals[0]++;
	regstats_totals[1] += ctx->instr_count;
	regstats_totals[2] += ctx->regstats_stack_values;
	regstats_totals[3] += ctx->regstats_loop_stack_phis;
	regstats_totals[4] += ctx->regstats_phi_moves;
	regstats_totals[5] += ctx->code_size;
	if( regstats_mode == 2 )
		fprintf(stderr,"HL_JIT_REGSTATS function=%d name=%s instructions=%d stack_values=%d loop_stack_phis=%d phi_moves=%d code_bytes=%d\n",
			ctx->fun->findex,hl_code_function_name(ctx->mod->code,ctx->fun) ? hl_code_function_name(ctx->mod->code,ctx->fun) : "?",ctx->instr_count,ctx->regstats_stack_values,ctx->regstats_loop_stack_phis,ctx->regstats_phi_moves,ctx->code_size);
}

int hl_jit_function( jit_ctx *ctx, hl_module *m, hl_function *f ) {
	hl_free(&ctx->falloc);
	ctx->mod = m;
	ctx->fun = f;
	ctx->reg_instr_count = 0;
	ctx->code_size = 0;
	current_ctx = ctx;
	hl_emit_function(ctx);
	hl_regs_function(ctx);
	hl_codegen_function(ctx);
	regstats_record(ctx);
	int pos = ctx->out_pos;
	/* The unwind data of a patchable module's function starts after its entry nop: a thread stopped on the entry
	   (or on the jump that replaced the nop) has pushed nothing, which is how code without unwind data is read. */
	int pad = hl_jit_entry_pad(m);
	hl_jit_define_function(ctx, pos + pad, ctx->code_size - pad);
	if( m->jit_debug && ctx->code_pos_map ) {
		bool compact = ctx->code_size < 0xFFFF;
		void *debug = malloc((compact ? sizeof(unsigned short) : sizeof(int)) * (f->nops + 1));
		for(int i=0;i<=f->nops;i++) {
			int ipos = ctx->emit_pos_map[i];
			int rpos = ctx->reg_pos_map[ipos];
			int cpos = ctx->code_pos_map[rpos];
			if( compact )
				((unsigned short*)debug)[i] = (unsigned short)cpos;
			else
				((int*)debug)[i] = cpos;
		}
		int fid = (int)(f - m->code->functions);
		hl_debug_infos *dbg = &m->jit_debug[fid];
		dbg->start = pos;
		dbg->offsets = debug;
		dbg->opcodes = (unsigned char*)malloc(f->nops);
		for(int i=0;i<f->nops;i++) dbg->opcodes[i] = (unsigned char)f->ops[i].op;
		dbg->large = !compact;
		dbg->vars_size = ctx->regs_track_count * sizeof(int);
		dbg->vars = malloc(dbg->vars_size);
		for(int i=0;i<ctx->regs_track_count>>2;i++) {
			if( ctx->regs_track[i<<2] < 0 ) continue; // saved register, not a code range
			ctx->regs_track[(i<<2)|1] = ctx->code_pos_map[ctx->regs_track[(i<<2)|1] + 1];
			ctx->regs_track[(i<<2)|2] = ctx->code_pos_map[ctx->regs_track[(i<<2)|2]];
		}
		memcpy(dbg->vars,ctx->regs_track,dbg->vars_size);
	}
	if( !jit_code_append(ctx) )
		return -1;
	current_ctx = NULL;
	return pos;
}

/*
	Compiling a module on several threads. Its functions are split into runs of consecutive ones. Each thread compiles runs
	into a context of its own, and the runs' code is then joined in order, which gives the code one thread makes, byte for byte
	(jit_join.h). While the threads run nothing writes to the module but each function's own offset, debug information and
	unwind entry: hl_emit_prepare creates before them what functions would share.
*/

// Fewer functions than this compile on the caller's thread alone, in less time than it takes to start others.
#define JIT_THREADS_MIN_FUNCTIONS	256
#define JIT_THREADS_MAX				8
#define JIT_RUNS_PER_THREAD			16

typedef struct {
	int first;
	int count;
	int weight; // opcodes, which the time to compile follows
	int base; // where the code goes in the module's
	int size;
	unsigned char *output;
	hl_alloc alloc; // of `code`
	code_ctx *code;
	vclosure *closures;
} jit_run;

typedef struct {
	hl_module *m;
	jit_ctx *main;
	jit_run *runs;
	int count;
	jit_run **order; // the largest first, so that no thread is left alone with one at the end
	int next;
	bool failed;
	// Objects of the collector, which can run on another thread while the caller waits: jit_work is on its stack.
	hl_mutex *lock; // of `next` and `failed`
	hl_mutex *error_lock;
	hl_semaphore *finished;
} jit_work;

typedef struct {
	jit_work *work;
	jit_ctx *ctx;
} jit_worker;

static int jit_cpu_count( void ) {
#if defined(HL_WIN)
	SYSTEM_INFO info;
	GetSystemInfo(&info);
	return (int)info.dwNumberOfProcessors;
#else
#	if defined(HL_LINUX) && defined(CPU_COUNT)
	cpu_set_t cpus; // those this process may use
	if( sched_getaffinity(0,sizeof(cpus),&cpus) == 0 ) return CPU_COUNT(&cpus);
#	endif
#	if defined(_SC_NPROCESSORS_ONLN)
	return (int)sysconf(_SC_NPROCESSORS_ONLN);
#	else
	return 1;
#	endif
#endif
}

/* HL_JIT_THREADS is the number to use, for any module; 1 compiles on the caller's thread. */
static int jit_thread_count( jit_ctx *ctx, int functions ) {
#ifndef HL_THREADS
	return 1;
#else
	const char *option = getenv("HL_JIT_THREADS");
	int count = option ? atoi(option) : 0;
	if( ctx->regstats_enabled ) return 1; // reports functions in order
	if( count <= 0 ) {
		if( functions < JIT_THREADS_MIN_FUNCTIONS ) return 1;
		count = jit_cpu_count();
		if( count > JIT_THREADS_MAX ) count = JIT_THREADS_MAX;
	}
	if( count > 64 ) count = 64;
	if( count > functions ) count = functions;
	return count < 1 ? 1 : count;
#endif
}

static bool jit_compile_run( jit_work *w, jit_ctx *ctx, jit_run *r ) {
	hl_module *m = w->m;
	ctx->fdef_index = w->main->fdef_index + r->first;
	for(int i=r->first;i<r->first+r->count;i++) {
		hl_function *f = m->code->functions + i;
		int pos = hl_jit_function(ctx,m,f);
		if( pos < 0 ) return false;
		m->functions_ptrs[f->findex] = (void*)(int_val)pos;
	}
	r->size = ctx->out_pos;
	r->output = (unsigned char*)realloc(ctx->output,r->size); // it grows by three
	if( r->output == NULL ) r->output = ctx->output;
	r->code = ctx->code;
	r->alloc = ctx->galloc;
	r->closures = hl_emit_take_closures(ctx);
	ctx->output = NULL;
	ctx->out_pos = ctx->out_max = 0;
	hl_alloc_init(&ctx->galloc);
	hl_codegen_alloc(ctx);
	hl_codegen_share(ctx,w->main);
	return true;
}

static void jit_compile_runs( jit_worker *worker ) {
	jit_work *w = worker->work;
	while( true ) {
		hl_mutex_acquire(w->lock);
		jit_run *r = w->failed || w->next == w->count ? NULL : w->order[w->next++];
		hl_mutex_release(w->lock);
		if( r == NULL ) break;
		if( !jit_compile_run(w,worker->ctx,r) ) {
			hl_mutex_acquire(w->lock);
			w->failed = true;
			hl_mutex_release(w->lock);
		}
	}
}

static void jit_thread_entry( void *worker ) {
	hl_semaphore *finished = ((jit_worker*)worker)->work->finished;
	jit_compile_runs((jit_worker*)worker);
	hl_semaphore_release(finished); // the last use of what the caller owns
}

static void jit_release_run( jit_run *r ) {
	if( r->code ) hl_codegen_release(r->code);
	r->code = NULL;
	hl_free(&r->alloc);
}

static int compare_runs( const void *a, const void *b ) {
	const jit_run *x = *(jit_run**)a, *y = *(jit_run**)b;
	return x->weight != y->weight ? (x->weight > y->weight ? -1 : 1) : x->first - y->first;
}

/** Splits the functions into runs of about the same weight. */
static bool jit_split_runs( jit_work *w, int threads ) {
	hl_code *code = w->m->code;
	double total = 0;
	int i, max = threads * JIT_RUNS_PER_THREAD;
	for(i=0;i<code->nfunctions;i++) total += code->functions[i].nops + 1;
	double target = total / max;
	// A run ends once it reaches the target, so all but the last one do.
	w->runs = (jit_run*)calloc(max + 1,sizeof(jit_run));
	w->order = (jit_run**)malloc(sizeof(jit_run*) * (max + 1));
	if( w->runs == NULL || w->order == NULL ) return false;
	jit_run *r = NULL;
	for(i=0;i<code->nfunctions;i++) {
		if( r == NULL || (r->weight >= target && w->count <= max) ) {
			r = w->runs + w->count;
			w->order[w->count++] = r;
			r->first = i;
		}
		r->count++;
		r->weight += code->functions[i].nops + 1;
	}
	qsort(w->order,w->count,sizeof(jit_run*),compare_runs);
	return true;
}

static bool jit_join_runs( jit_work *w ) {
	jit_ctx *ctx = w->main;
	hl_module *m = w->m;
	int i, pos = ctx->out_pos;
	for(i=0;i<w->count;i++) {
		jit_run *r = w->runs + i;
		r->base = pos;
		pos += r->size;
		hl_codegen_join(ctx,r->code,r->output,r->base);
		hl_emit_add_closures(ctx,r->closures);
		jit_release_run(r);
		for(int k=r->first;k<r->first+r->count;k++) {
			void **offset = m->functions_ptrs + m->code->functions[k].findex;
			*offset = (void*)((int_val)*offset + r->base);
			if( m->jit_debug ) m->jit_debug[k].start += r->base;
#ifdef WIN64_UNWIND_TABLES
			m->unwind_table[ctx->fdef_index + k].BeginAddress += r->base;
			m->unwind_table[ctx->fdef_index + k].EndAddress += r->base;
#endif
		}
	}
	// The code, then the constants that hl_jit_code adds.
	int size = pos + hl_codegen_const_size(ctx) + 64;
	unsigned char *output = (unsigned char*)malloc(size);
	if( output == NULL ) return false;
	memcpy(output,ctx->output,ctx->out_pos);
	for(i=0;i<w->count;i++) {
		jit_run *r = w->runs + i;
		memcpy(output + r->base,r->output,r->size);
		free(r->output);
		r->output = NULL;
	}
	free(ctx->output);
	ctx->output = output;
	ctx->out_max = size;
	ctx->out_pos = pos;
#ifdef WIN64_UNWIND_TABLES
	ctx->fdef_index += m->code->nfunctions;
#endif
	return true;
}

static bool jit_functions_threaded( jit_ctx *ctx, hl_module *m, int threads ) {
	jit_work w = {0};
	jit_worker *workers = (jit_worker*)calloc(threads,sizeof(jit_worker));
	int i, started = 0;
	w.m = m;
	w.main = ctx;
	bool ok = workers != NULL && jit_split_runs(&w,threads);
	if( ok ) {
		w.error_lock = hl_mutex_alloc(false);
		w.lock = hl_mutex_alloc(false);
		w.finished = hl_semaphore_alloc(0);
		// Every context first: making one sets the backend's processor features, which compiling reads.
		for(i=0;i<threads;i++) {
			jit_ctx *c = hl_jit_alloc();
			c->mod = m;
			c->shared = ctx->shared;
			c->error_lock = w.error_lock;
			hl_codegen_share(c,ctx);
			workers[i].work = &w;
			workers[i].ctx = c;
		}
		// Not threads of the collector: they allocate nothing it owns. A thread that does not start leaves its work to the others.
		for(i=1;i<threads;i++)
			if( hl_thread_start(jit_thread_entry,workers + i,false) ) started++;
		jit_compile_runs(workers);
		for(i=0;i<started;i++) hl_semaphore_acquire(w.finished);
		for(i=0;i<threads;i++) hl_jit_free(workers[i].ctx,false);
		ok = !w.failed && jit_join_runs(&w);
	}
	for(i=0;i<w.count;i++) {
		free(w.runs[i].output);
		jit_release_run(w.runs + i);
	}
	free(w.runs);
	free(w.order);
	free(workers);
#ifdef __GLIBC__
	malloc_trim(0); // each thread had a heap of its own, which keeps what is freed: 220 MB for a program of 60,000 functions
#endif
	return ok;
}

static bool jit_functions_serial( jit_ctx *ctx, hl_module *m, bool dump ) {
	for(int i=0;i<m->code->nfunctions;i++) {
		hl_function *f = m->code->functions + i;
		int pos = hl_jit_function(ctx,m,f);
		if( pos < 0 ) return false;
		m->functions_ptrs[f->findex] = (void*)(int_val)pos;
		if( dump ) hl_emit_dump(ctx);
	}
	return true;
}

static void jit_free_debug( hl_module *m, hl_debug_infos *debug ) {
	for(int i=0;i<m->code->nfunctions;i++) {
		free(debug[i].offsets);
		free(debug[i].opcodes);
		free(debug[i].vars);
	}
	free(debug);
}

static bool same_debug( hl_debug_infos *a, hl_debug_infos *b, int nops ) {
	return a->start == b->start && a->large == b->large && a->vars_size == b->vars_size
		&& memcmp(a->offsets,b->offsets,(a->large ? sizeof(int) : sizeof(unsigned short)) * (nops + 1)) == 0
		&& (nops == 0 || memcmp(a->opcodes,b->opcodes,nops) == 0)
		&& (a->vars_size == 0 || memcmp(a->vars,b->vars,a->vars_size) == 0);
}

/*
	HL_JIT_VERIFY=1: compiles the module again on this thread alone and ends the process unless the code, constants,
	references, function offsets, debug information, unwind table and static closures are the same.
*/
static bool jit_verify( jit_ctx *ctx, hl_module *m, int threads ) {
	int n = m->code->nfunctions, i, nclosures = 0;
	const char *error = NULL;
	hl_debug_infos *debug = m->jit_debug;
	vclosure *list = hl_emit_take_closures(ctx), *c;
	for(c=list;c;c=(vclosure*)c->value) nclosures++;
	// The second compilation links the same closures again.
	vclosure **closures = (vclosure**)malloc(sizeof(vclosure*) * (nclosures + 1));
	int *offsets = (int*)malloc(sizeof(int) * (n + 1));
	jit_ctx *ref = hl_jit_alloc();
	if( closures == NULL || offsets == NULL ) return false;
	for(i=0,c=list;c;c=(vclosure*)c->value) closures[i++] = c;
	for(i=0;i<n;i++) offsets[i] = (int)(int_val)m->functions_ptrs[m->code->functions[i].findex];
#ifdef WIN64_UNWIND_TABLES
	int unwind_size = sizeof(RUNTIME_FUNCTION) * m->unwind_table_size;
	void *unwind = malloc(unwind_size);
	if( unwind == NULL ) return false;
	memcpy(unwind,m->unwind_table,unwind_size);
#endif
	hl_jit_init(ref,m);
	ref->shared = ctx->shared;
	if( !jit_functions_serial(ref,m,false) ) return false;
	for(i=0;i<n && !error;i++) {
		hl_function *f = m->code->functions + i;
		if( offsets[i] != (int)(int_val)m->functions_ptrs[f->findex] ) error = "function offset";
		else if( !same_debug(debug + i,m->jit_debug + i,f->nops) ) error = "debug information";
		if( error ) fprintf(stderr,"HL_JIT_VERIFY: function %d\n",f->findex);
	}
	if( !error && (ctx->out_pos != ref->out_pos || memcmp(ctx->output,ref->output,ctx->out_pos)) ) error = "code";
	if( !error && !hl_codegen_same(ctx,ref) ) error = "constants or references";
	list = hl_emit_take_closures(ref);
	for(i=0,c=list;c && i<nclosures && closures[i] == c;c=(vclosure*)c->value) i++;
	if( !error && (c || i != nclosures) ) error = "static closures";
#ifdef WIN64_UNWIND_TABLES
	if( !error && (ctx->fdef_index != ref->fdef_index || memcmp(unwind,m->unwind_table,unwind_size)) ) error = "unwind table";
	free(unwind);
#endif
	if( error ) {
		fprintf(stderr,"HL_JIT_VERIFY: %d threads make a different %s than one\n",threads,error);
		exit(1);
	}
	fprintf(stderr,"HL_JIT_VERIFY: %d threads, %d functions, %d bytes: same as one thread\n",threads,n,ctx->out_pos + hl_codegen_const_size(ctx));
	hl_emit_add_closures(ctx,list);
	jit_free_debug(m,m->jit_debug);
	m->jit_debug = debug;
	hl_jit_free(ref,false);
	free(closures);
	free(offsets);
	return true;
}

bool hl_jit_functions( jit_ctx *ctx, hl_module *m, bool dump ) {
	jit_shared shared = {0};
	int threads = dump ? 1 : jit_thread_count(ctx,m->code->nfunctions);
	bool ok = hl_emit_prepare(ctx,m,&shared);
	ctx->shared = &shared;
	if( ok ) ok = threads > 1 ? jit_functions_threaded(ctx,m,threads) : jit_functions_serial(ctx,m,dump);
	const char *verify = getenv("HL_JIT_VERIFY");
	if( ok && verify && atoi(verify) ) ok = jit_verify(ctx,m,threads);
	ctx->shared = NULL;
	free(shared.first_closure);
	free(shared.name_hashes);
	return ok;
}

static void *call_jit_c2hl = hl_jit_assert;
static void *call_jit_hl2c = hl_jit_assert;
static void *jit_support_code = NULL;
static int jit_support_code_size = 0;
static int arg_reg_count = 0;
static int arg_fp_count = 0;
static jit_special_funs jit_support_funs;
#ifdef WIN64_UNWIND_TABLES
static PRUNTIME_FUNCTION jit_support_unwind = NULL;
#endif

/* Names the shared JIT stub containing addr, for profilers; NULL when addr is not in the stubs. */
const char *hl_jit_support_symbol( void *addr, void **start, void **base, int *size ) {
	unsigned char *code = (unsigned char*)jit_support_code, *pc = (unsigned char*)addr;
	struct { int offset; const char *name; } stubs[] = {
		{ 0, "hl_jit_null_check" },
		{ jit_support_funs.c2hl, "hl_jit_c2hl" },
		{ jit_support_funs.hl2c, "hl_jit_hl2c" },
#ifdef JIT_CUSTOM_LONGJUMP
		{ jit_support_funs.longjump, "hl_jit_longjump" },
#endif
		{ jit_support_funs.trampoline, "hl_jit_trampoline" },
	};
	int found = -1, offset;
	if( code == NULL || pc < code || pc >= code + jit_support_code_size ) return NULL;
	offset = (int)(pc - code);
	for(int i=0;i<(int)(sizeof(stubs)/sizeof(stubs[0]));i++)
		if( (i == 0 || stubs[i].offset > 0) && stubs[i].offset <= offset && (found < 0 || stubs[i].offset >= stubs[found].offset) ) found = i;
	*start = code + stubs[found].offset;
	*base = code;
	*size = jit_support_code_size;
	return stubs[found].name;
}

static void hl_jit_free_support() {
	if( jit_support_code == NULL ) return;
#	ifdef WIN64_UNWIND_TABLES
	if( jit_support_unwind ) {
		RtlDeleteFunctionTable(jit_support_unwind);
		free(jit_support_unwind);
		jit_support_unwind = NULL;
	}
#	endif
	hl_free_executable_memory(jit_support_code,jit_support_code_size);
	jit_support_code = NULL;
	jit_support_code_size = 0;
	call_jit_c2hl = hl_jit_assert;
	call_jit_hl2c = hl_jit_assert;
}

static int get_next_reg( hl_type *t, int *rp, int *fp ) {
	if( t->kind == HF32 || t->kind == HF64 ) {
		if( *fp < arg_fp_count ) {
			int r = (*fp)++;
			if( IS_WINCALL64 ) (*rp)++;
			return r;
		}
		return -1;
	}
	if( *rp < arg_reg_count ) {
		int r = (*rp)++;
		if( IS_WINCALL64 ) (*fp)++;
		return r;
	}
	return -1;
}

static void *default_wrapper( hl_type *ft ) {
	return call_jit_hl2c;
}

static void *callback_c2hl( void *f, hl_type *t, void **args, vdynamic *ret ) {
	int nargs = t->fun->nargs;
	if( nargs > MAX_ARGS )
		hl_error("Too many arguments for dynamic call");
	struct {
		void *regs[MAX_ARGS];
		void *stack[MAX_ARGS];
	} vargs;
	memset(&vargs,0,sizeof(vargs));
	int rp = 0, fp = 0, sp = 0;
	for(int i=0;i<t->fun->nargs;i++) {
		hl_type *at = t->fun->args[i];
		void *v = args[i];
		int r = get_next_reg(at,&rp,&fp);
		int_val iv;
		switch( at->kind ) {
		case HBOOL:
		case HUI8:
		case HUI16:
		case HENUMTAG:
		case HI32:
		case HF32:
			iv = *(int*)v;
			break;
		case HI64:
		case HGUID:
		case HF64:
			iv = *(int_val*)v;
			break;
		default:
			iv = (int_val)v;
			break;
		}
		if( r >= 0 )
			vargs.regs[r + (at->kind == HF32 || at->kind == HF64 ? arg_reg_count : 0)] = (void*)iv;
		else
			vargs.stack[sp++] = (void*)iv;
	}
	// The AArch64 c2hl trampoline needs the unpadded count while the x86
	// trampoline keeps receiving the ABI-padded size.  The final stack slot is
	// reserved for this metadata; at most eight arguments can spill when the
	// two AAPCS64 register classes are full.
	vargs.stack[MAX_ARGS - 1] = (void *)(int_val)sp;
	if( sp & 1 ) sp++; // align stack
	switch( t->fun->ret->kind ) {
	case HUI8:
	case HUI16:
	case HENUMTAG:
	case HI32:
	case HBOOL:
		ret->v.i = ((int (*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
		return &ret->v.i;
	case HI64:
	case HGUID:
		ret->v.i64 = ((int64 (*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
		return &ret->v.i64;
	case HF32:
		ret->v.f = ((float (*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
		return &ret->v.f;
	case HF64:
		ret->v.d = ((double (*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
		return &ret->v.d;
	default:
		return ((void *(*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
	}
}

static vdynamic *callback_hl2c( vclosure_wrapper *c, char *stack_args, void **regs ) {
	vdynamic *args[MAX_ARGS];
	int nargs = c->cl.t->fun->nargs;
	if( nargs > MAX_ARGS )
		hl_error("Too many arguments for wrapped call");
	int rp = 0, fp = 0;
	rp++; // skip fptr in HL64 - was passed as arg0
	if( IS_WINCALL64 ) fp++;
	for(int i=0;i<nargs;i++) {
		hl_type *t = c->cl.t->fun->args[i];
		int creg = get_next_reg(t,&rp,&fp);
		if( creg < 0 ) {
			args[i] = hl_is_dynamic(t) ? *(vdynamic**)stack_args : hl_make_dyn(stack_args,t);
			stack_args += (t->kind == HF64 ? 8 : HL_WSIZE);
		} else if( hl_is_dynamic(t) ) {
			args[i] = *(vdynamic**)(regs + creg);
		} else if( t->kind == HF32 || t->kind == HF64 ) {
			args[i] = hl_make_dyn(regs + arg_reg_count + creg,&hlt_f64);
		} else {
			args[i] = hl_make_dyn(regs + creg,t);
		}
	}
	return hl_dyn_call(c->wrappedFun,args,nargs);
}

void *hl_jit_wrapper_ptr( vclosure_wrapper *c, char *stack_args, void **regs ) {
	vdynamic *ret = callback_hl2c(c, stack_args, regs);
	hl_type *tret = c->cl.t->fun->ret;
	switch( tret->kind ) {
	case HVOID:
		return NULL;
	case HUI8:
	case HUI16:
	case HENUMTAG:
	case HI32:
	case HBOOL:
		return (void*)(int_val)hl_dyn_casti(&ret,&hlt_dyn,tret);
	case HI64:
	case HGUID:
		return (void*)(int_val)hl_dyn_casti64(&ret,&hlt_dyn);
	case HSTRUCT: {
		void *value = hl_dyn_castp(&ret,&hlt_dyn,tret);
		if( value == NULL ) return NULL;
		void *copy = hl_alloc_obj(tret);
		hl_gc_copy_packed(copy,value,hl_get_obj_rt(tret)->size,tret);
		return copy;
	}
	default:
		return hl_dyn_castp(&ret,&hlt_dyn,tret);
	}
}

double hl_jit_wrapper_d( vclosure_wrapper *c, char *stack_args, void **regs ) {
	vdynamic *ret = callback_hl2c(c, stack_args, regs);
	return hl_dyn_castd(&ret,&hlt_dyn);
}

static void *hl_jit_code_finalize( jit_ctx *ctx, hl_module *m, int *codesize, hl_debug_infos **debug, hl_module *previous, bool publish_wrappers ) {
	hl_codegen_flush_consts(ctx);
	jit_code_append(ctx);
	int page = hl_jit_os_page_size();
	int mask = page - 1;
	int size = ctx->out_pos;
	if( size & mask ) size += page - (size & mask);
	unsigned char *code = (unsigned char*)hl_alloc_executable_memory(size);
	if( code == NULL ) return NULL;
	hl_jit_write_begin_range(code,size);
	memcpy(code,ctx->output,ctx->out_pos);
	if( size > ctx->out_pos )
		memset(code + ctx->out_pos, 0, size - ctx->out_pos);
	*codesize = size;
	*debug = m->jit_debug;
	ctx->final_code = code;
	if( !hl_emit_final(ctx) ) {
		// Out of memory listing the code's static closures: no code rather than code the patch guard cannot see.
		hl_jit_write_end_range(code,size);
		hl_free_executable_memory(code,size);
		ctx->final_code = NULL;
		return NULL;
	}
	hl_codegen_final(ctx);
	hl_jit_write_end_range(code,size);
	if( publish_wrappers ) {
		if( jit_support_code == NULL ) {
			jit_support_code_size = (ctx->special_code_size + mask) & ~mask;
			jit_support_code = hl_alloc_executable_memory(jit_support_code_size);
			if( jit_support_code == NULL ) return NULL;
			hl_jit_write_begin_range(jit_support_code,jit_support_code_size);
			memcpy(jit_support_code,ctx->final_code,ctx->special_code_size);
			jit_support_funs = ctx->code_funs;
			hl_jit_write_end_range(jit_support_code,jit_support_code_size);
#			ifdef WIN64_UNWIND_TABLES
			// The copied stubs keep their offsets, and the shared unwind info at offset 0 comes with them.
			int stubs = 0;
			while( stubs < ctx->fdef_index && (int)ctx->mod->unwind_table[stubs].EndAddress <= ctx->special_code_size ) stubs++;
			jit_support_unwind = (PRUNTIME_FUNCTION)malloc(sizeof(RUNTIME_FUNCTION) * (stubs ? stubs : 1));
			if( jit_support_unwind ) {
				memcpy(jit_support_unwind,ctx->mod->unwind_table,sizeof(RUNTIME_FUNCTION) * stubs);
				if( !stubs || !RtlAddFunctionTable(jit_support_unwind,stubs,(DWORD64)jit_support_code) ) {
					free(jit_support_unwind);
					jit_support_unwind = NULL;
				}
			}
#			endif
			arg_reg_count = ctx->cfg.regs.nargs;
			arg_fp_count = ctx->cfg.floats.nargs;
			call_jit_c2hl = (unsigned char*)jit_support_code + ctx->code_funs.c2hl;
			call_jit_hl2c = (unsigned char*)jit_support_code + ctx->code_funs.hl2c;
#ifdef JIT_CUSTOM_LONGJUMP
			hl_setup.throw_jump = (void(*)(jmp_buf, int))((unsigned char*)jit_support_code + ctx->code_funs.longjump);
#endif
			hl_setup.free_jit_support = hl_jit_free_support;
		}
	}
#	ifdef WIN64_UNWIND_TABLES
	ctx->mod->unwind_table_size = ctx->fdef_index;
#	endif
	hl_setup.get_wrapper = default_wrapper;
	hl_setup.static_call = callback_c2hl;
	return code;
}

void *hl_jit_code( jit_ctx *ctx, hl_module *m, int *codesize, hl_debug_infos **debug, hl_module *previous ) {
	return hl_jit_code_finalize(ctx,m,codesize,debug,previous,true);
}

void *hl_jit_patch_code( jit_ctx *ctx, hl_module *m, int *codesize, hl_debug_infos **debug ) {
	return hl_jit_code_finalize(ctx,m,codesize,debug,NULL,false);
}

#if defined(HL_JIT_DIRECT_PATCHABLE_CALLS) && defined(__aarch64__)
bool hl_jit_patch_entry_jump( void *entry, void *stub ) {
	uint32_t *code = (uint32_t*)entry;
	intptr_t delta = (unsigned char*)stub - (unsigned char*)entry;
	if( ((uintptr_t)entry & 3) || (delta & 3) || delta < -((intptr_t)1 << 27) || delta >= ((intptr_t)1 << 27) ) return false;
	// The entry's NOP, or the B an earlier patch wrote; the longer hl_jit_patch_method sequence is not rewritten here.
	if( *code != 0xD503201Fu && (*code & 0xFC000000u) != 0x14000000u ) return false;
	/* One aligned store replaces one instruction: a thread runs either the NOP (then the old body) or the B. */
	hl_jit_write_begin_range(code,4);
	__atomic_store_n(code,0x14000000u | ((uint32_t)(delta >> 2) & 0x03FFFFFFu),__ATOMIC_SEQ_CST);
	hl_jit_write_end_range(code,4);
	return true;
}
#elif defined(HL_JIT_DIRECT_PATCHABLE_CALLS)
bool hl_jit_patch_entry_jump( void *entry, void *stub ) {
	static const unsigned char nop8[HL_JIT_ENTRY_PAD] = { 0x0F, 0x1F, 0x84, 0, 0, 0, 0, 0 };
	unsigned char *code = (unsigned char*)entry;
	long long delta = (long long)((unsigned char*)stub - (code + 5));
	unsigned long long word;
	if( ((uintptr_t)entry & 7) || delta != (long long)(int)delta ) return false;
	if( code[0] != 0xE9 && memcmp(code,nop8,sizeof(nop8)) ) return false;
	/* jmp rel32 then three int3: a thread is either before the store (executing the nop) or after it (the jmp), and
	   the bytes after the jmp are never reached. */
	word = 0xE9ull | ((unsigned long long)(unsigned int)(int)delta << 8) | 0xCCCCCC0000000000ull;
	hl_jit_write_begin_range(code,8);
#	ifdef _MSC_VER
	_InterlockedExchange64((volatile __int64*)code,(__int64)word);
#	else
	__atomic_store_n((unsigned long long*)code,word,__ATOMIC_SEQ_CST);
#	endif
	hl_jit_write_end_range(code,8);
	return true;
}
#endif

#if !defined(__aarch64__) && !defined(_M_ARM64)
void hl_jit_patch_method( void*fun, void**newt ) {
	unsigned char *code = (unsigned char*)fun;
	unsigned long long target = (unsigned long long)(int_val)newt;
#	ifdef HL_64
	int patch_size = 12;
#	else
	int patch_size = 7;
#	endif
	/* Keep pointers already stored in object prototypes and closures valid by
	   turning the superseded entry into an indirect jump through its stable
	   function slot. JIT function entries are padded sufficiently for this
	   twelve-byte x86-64 sequence. */
	hl_jit_write_begin_range(fun, patch_size);
#	ifdef HL_64
	*code++ = 0x48;
	*code++ = 0xB8;
	*code++ = (unsigned char)target;
	*code++ = (unsigned char)(target >> 8);
	*code++ = (unsigned char)(target >> 16);
	*code++ = (unsigned char)(target >> 24);
	*code++ = (unsigned char)(target >> 32);
	*code++ = (unsigned char)(target >> 40);
	*code++ = (unsigned char)(target >> 48);
	*code++ = (unsigned char)(target >> 56);
#	else
	*code++ = 0xB8;
	*code++ = (unsigned char)target;
	*code++ = (unsigned char)(target >> 8);
	*code++ = (unsigned char)(target >> 16);
	*code++ = (unsigned char)(target >> 24);
#	endif
	*code++ = 0xFF;
	*code++ = 0x20;
	hl_jit_write_end_range(fun, (int)(code - (unsigned char*)fun));
}
#endif
