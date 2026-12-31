/*
	The part of a backend's constant pool and relocations that lets several threads compile a module's functions. Each
	thread compiles a run of consecutive functions into a jit_ctx of its own, from offset 0, and hl_codegen_join adds the
	runs to the module's code in order. The result is what compiling the functions one after another makes, byte for byte:
	the pool allocates again, in the same order, what each run allocated.

	Included by a backend after its code_ctx, which has the fields used here. The backend defines JIT_FUN_REF, the number of
	ints that describe a reference to a function (the first is its position), and near_ref_move, which corrects a reference
	to the code of hl_codegen_init made as if the run started at offset 0, when it starts at `base`.
*/

// What a run allocated in the constant pool, listed in code_ctx.const_log as CONST_LOG ints: position, size, alignment and
// whether it is a value to share.
#define CONST_LOG 4

static int const_reserve( code_ctx *ctx, int size, int align, bool shared ) {
	hl_alloc *alloc = &ctx->jit->galloc;
	int k = align ? byte_count(ctx->const_table) & (align - 1) : 0;
	// Cleared, so that the code does not depend on what the memory held before.
	if( k ) memset(byte_reserve_impl(alloc,&ctx->const_table,align - k),0,align - k);
	int pos = byte_count(ctx->const_table);
	if( size ) memset(byte_reserve_impl(alloc,&ctx->const_table,size),0,size);
	if( ctx->jit->relocatable ) {
		int *log = int_arr_reserve_impl(alloc,&ctx->const_log,CONST_LOG);
		log[0] = pos;
		log[1] = size;
		log[2] = align;
		log[3] = shared;
	}
	return pos;
}

static int reserve_const_segment( code_ctx *ctx, int size, int align ) {
	return const_reserve(ctx,size,align,false);
}

/** The position of a 64-bit value in the constant pool, where each has one. */
static int const_value( code_ctx *ctx, uint64 value ) {
	int pos = value_map_find(ctx->const_table_lookup,value);
	if( pos < 0 ) {
		pos = const_reserve(ctx,8,8,true);
		*(uint64*)byte_addr(ctx->const_table,pos) = value;
		value_map_add_impl(&ctx->jit->galloc,&ctx->const_table_lookup,value,pos);
	}
	return pos;
}

/** Lets `jit` compile functions that will be joined to those of `main`, whose hl_codegen_init code they refer to. */
void hl_codegen_share( jit_ctx *jit, jit_ctx *main ) {
	jit->relocatable = true;
	jit->code_funs = main->code_funs;
	jit->code->null_access_pos = main->code->null_access_pos;
	jit->code->null_field_pos = main->code->null_field_pos;
	jit->code->array_bounds_pos = main->code->array_bounds_pos;
#ifdef JIT_ALLOC_STUBS
	jit->code->alloc_slow_pos = main->code->alloc_slow_pos;
	jit->code->box_slow_pos = main->code->box_slow_pos;
#endif
}

/** Adds what a run refers to to `jit`, for code that will start at `base`. `output` is the run's code. */
void hl_codegen_join( jit_ctx *jit, code_ctx *run, unsigned char *output, int base ) {
	code_ctx *ctx = jit->code;
	hl_alloc *alloc = &jit->galloc;
	int i, k;
	// Every allocation is a multiple of 8 bytes at a multiple of 8.
	int *moved = (int*)malloc(sizeof(int) * ((byte_count(run->const_table) >> 3) + 1));
	if( moved == NULL ) jit_error("Out of memory");
	for(i=0;i<int_arr_count(run->const_log);i+=CONST_LOG) {
		int *log = int_arr_addr(run->const_log,i);
		unsigned char *data = byte_addr(run->const_table,log[0]);
		int pos;
		if( log[3] )
			pos = const_value(ctx,*(uint64*)data);
		else {
			pos = reserve_const_segment(ctx,log[1],log[2]);
			memcpy(byte_addr(ctx->const_table,pos),data,log[1]);
		}
		for(k=0;k<log[1];k+=8) moved[(log[0] + k) >> 3] = pos + k;
	}
	int count = int_arr_count(run->funs);
	int *refs = int_arr_reserve_impl(alloc,&ctx->funs,count);
	for(i=0;i<count;i++) refs[i] = int_arr_get(run->funs,i) + (i % JIT_FUN_REF ? 0 : base);
	count = int_arr_count(run->const_refs);
	refs = int_arr_reserve_impl(alloc,&ctx->const_refs,count);
	for(i=0;i<count;i+=2) {
		refs[i] = int_arr_get(run->const_refs,i) + base;
		refs[i+1] = moved[int_arr_get(run->const_refs,i+1) >> 3];
	}
	count = int_arr_count(run->const_addr);
	refs = int_arr_reserve_impl(alloc,&ctx->const_addr,count);
	for(i=0;i<count;i+=2) {
		refs[i] = moved[int_arr_get(run->const_addr,i) >> 3];
		refs[i+1] = int_arr_get(run->const_addr,i+1) + base;
	}
	for(i=0;i<int_arr_count(run->near_refs);i++) near_ref_move(output + int_arr_get(run->near_refs,i),base);
	free(moved);
}

/** Frees a code_ctx; its lists are in the memory of the jit_ctx it was made for (galloc). */
void hl_codegen_release( code_ctx *ctx ) {
	free(ctx->pos_map);
	free(ctx);
}

void hl_codegen_free( jit_ctx *jit ) {
	hl_codegen_release(jit->code);
	jit->code = NULL;
}

int hl_codegen_const_size( jit_ctx *jit ) {
	return byte_count(jit->code->const_table);
}

static bool same_ints( int_arr a, int_arr b ) {
	return a.cur == b.cur && (a.cur == 0 || memcmp(a.values,b.values,sizeof(int) * a.cur) == 0);
}

/** Whether two compilations of a module made the same constants and references, before hl_codegen_flush_consts. */
bool hl_codegen_same( jit_ctx *a, jit_ctx *b ) {
	code_ctx *x = a->code, *y = b->code;
	int size = byte_count(x->const_table);
	return size == byte_count(y->const_table) && (size == 0 || memcmp(x->const_table.values,y->const_table.values,size) == 0)
		&& same_ints(x->funs,y->funs) && same_ints(x->const_refs,y->const_refs) && same_ints(x->const_addr,y->const_addr);
}
