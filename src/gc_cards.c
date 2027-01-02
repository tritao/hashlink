/* Included by gc.c. The card barrier a collection of the young blocks alone needs, and its checker. Neither changes
 * what a major collection frees.
 *
 * HL_GC_CARDS=1 turns the write barrier on for the whole run: a store through gc_write.h, or one the JIT emits, sets
 * a byte for each 512-byte card it writes to. A card byte only goes from 0 to 1 between two collections, by a plain
 * store, so the barrier needs no atomic operation and exists on every platform and in debug builds.
 *
 * HL_GC_CARDS_VERIFY=1 checks the barrier at every major collection, after the mark. A block that was live at the
 * last collection and holds a pointer to a block allocated since must hold it in a dirty card: a collection of the
 * young blocks would otherwise never look at it, and free a live block. Each such word is a store that went round
 * the barrier. Old means marked at the last collection and not handed out since; young, handed out since. A block
 * whose words hash as they did at the last collection is not looked at: no store has changed it. A word pointing to a
 * block that is neither old nor young is garbage a stale word kept marked, and is counted as stale. Misses are
 * reported by the type of the block that holds the word, the word's index and what it points to, to stderr or to the
 * file HL_GC_CARDS_FILE names (a %p in it is the process id):
 *     GC-CARDS-MISS,collection=N,page_kind=P,kind=K,type=NAME,word=W,size=BYTES,target_page_kind=P,target_kind=K,
 *         target_type=NAME,count=C
 * and HL_GC_CARDS_VERIFY=2 makes the first one fatal. A word of a block the mark scans without a layout counts when
 * it holds the address of a young block, whether or not it is a pointer, as it does for the mark.
 *
 * HL_GC_STRESS=N runs a major collection every N allocations, with inline allocation off, so that the windows
 * between an allocation and a store, a few instructions wide, meet a collection.
 */

#define GC_CARD_BITS 9

typedef struct {
	unsigned char *cards;
	int cards_count;
	// the marks of the last collection: the page's old blocks
	unsigned char *prev;
	int prev_blocks;
	// the blocks handed out since the last collection, and a hash of each old block's words then, with the checker on
	unsigned char *taken;
	uint64 *hash;
} gc_cards_page;

typedef struct {
	hl_type *type;
	int page_kind;
	int word;
	// the block's size: a raw block has no type to tell it by
	int size;
	// what the word points to: its page's kind, and its type when the page holds typed blocks
	int target_page_kind;
	hl_type *target_type;
	int64 count;
} gc_cards_miss;

#define GC_CARDS_MISSES 256

static int gc_cards_verify;
// HL_GC_CARDS_TEST_DROP: the family of stores whose barrier records nothing, or `all` (gc_write.h)
static const char *gc_cards_test_drop;
static FILE *gc_cards_out;
static gc_cards_miss gc_cards_misses[GC_CARDS_MISSES];
static int gc_cards_miss_count;
static int64 gc_cards_miss_total, gc_cards_miss_dropped, gc_cards_checked_words, gc_cards_stale_words;
static int64 gc_stress_every, gc_stress_left;

GC_COLD static FILE *gc_cards_open( const char *path ) {
	const char *pid = path ? strstr(path,"%p") : NULL;
	if( pid && strlen(path) < 900 ) {
		char name[1024];
#		ifdef HL_WIN
		int id = (int)GetCurrentProcessId();
#		else
		int id = (int)getpid();
#		endif
		snprintf(name,sizeof(name),"%.*s%d%s",(int)(pid - path),path,id,pid + 2);
		return fopen(name,"w");
	}
	return path && *path ? fopen(path,"w") : NULL;
}

// The command line, so a miss in a run of many processes can be traced to its program.
GC_COLD static void gc_cards_print_process( FILE *out, const char *tag ) {
#	ifdef __linux__
	FILE *f = fopen("/proc/self/cmdline","rb");
	if( !f ) return;
	char line[2048];
	size_t n = fread(line,1,sizeof(line) - 1,f);
	fclose(f);
	for(size_t i=0;i<n;i++)
		if( line[i] == 0 || line[i] == '\n' || line[i] == ',' ) line[i] = ' ';
	line[n] = 0;
	fprintf(out,"%s,cmd=%s\n",tag,line);
#	endif
}

GC_COLD static void gc_cards_init( void ) {
	const char *cards = gc_getenv("HL_GC_CARDS");
	const char *verify = gc_getenv("HL_GC_CARDS_VERIFY");
	const char *stress = gc_getenv("HL_GC_STRESS");
	gc_cards_verify = verify ? atoi(verify) : 0;
	gc_cards_enabled = gc_cards_verify > 0 || (cards && strcmp(cards,"1") == 0);
	if( stress && atoll(stress) > 0 ) {
		gc_stress_every = gc_stress_left = atoll(stress);
		gc_flags |= GC_STRESS;
		gc_flags_changed();
	}
	if( !gc_cards_enabled ) return;
	gc_cards_test_drop = getenv("HL_GC_CARDS_TEST_DROP");
	if( gc_measure_level >= 2 )
		hl_fatal("HL_GC_CARDS uses the write barrier, which HL_GC_MEASURE=2 also owns");
	if( gc_cards_verify ) {
		gc_cards_out = gc_cards_open(getenv("HL_GC_CARDS_FILE"));
		if( !gc_cards_out ) gc_cards_out = stderr;
		gc_cards_print_process(gc_cards_out,"GC-CARDS-PROCESS");
	}
	hl_gc_write_barrier_active = 1;
}

static void gc_cards_free_page( gc_pheader *ph ) {
	gc_cards_page *c = (gc_cards_page*)ph->cards;
	if( !c ) return;
	free(c->cards);
	free(c->prev);
	free(c->taken);
	free(c->hash);
	free(c);
	ph->cards = NULL;
}

/* The barrier, on any thread and with no lock. A page gets its cards with the world stopped, at the first collection
 * it lives through: before that it holds no old block, and a store into a young block needs no card. */
static void gc_cards_record( void *address, size_t bytes ) {
#	if defined(__GNUC__)
	gc_pheader **level = gc_measure_load(&GC_GET_LEVEL1(address));
	gc_pheader *ph = gc_measure_load(&level[(gc_hash(address)>>GC_MASK_BITS)&GC_LEVEL1_MASK]);
#	else
	gc_pheader *ph = GC_GET_PAGE(address);
#	endif
	if( !ph || !INPAGE(address,ph) ) return;
	gc_cards_page *c = (gc_cards_page*)ph->cards;
	if( !c ) return;
	size_t offset = (size_t)((unsigned char*)address - ph->base);
	size_t last = offset + bytes - 1;
	if( last >= (size_t)ph->page_size ) last = (size_t)ph->page_size - 1;
	unsigned char *cards = c->cards;
	for(size_t card = offset >> GC_CARD_BITS; card <= last >> GC_CARD_BITS; card++)
		if( !cards[card] ) cards[card] = 1;
}

GC_COLD static void gc_cards_miss_add( gc_pheader *ph, hl_type *type, int word, int size, gc_pheader *target, void *value ) {
	gc_cards_miss_total++;
	if( word > 64 ) word = 64; // the elements of an array are one place
	hl_type *target_type = target->page_kind == MEM_KIND_DYNAMIC ? *(hl_type**)value : NULL;
	if( !gc_plausible_type(target_type) ) target_type = NULL;
	for(int i=0;i<gc_cards_miss_count;i++) {
		gc_cards_miss *m = &gc_cards_misses[i];
		if( m->type == type && m->word == word && m->page_kind == ph->page_kind && m->size == size
			&& m->target_page_kind == target->page_kind && m->target_type == target_type ) {
			m->count++;
			return;
		}
	}
	if( gc_cards_miss_count == GC_CARDS_MISSES ) {
		gc_cards_miss_dropped++;
		return;
	}
	gc_cards_miss *m = &gc_cards_misses[gc_cards_miss_count++];
	m->type = type;
	m->page_kind = ph->page_kind;
	m->word = word;
	m->size = size;
	m->target_page_kind = target->page_kind;
	m->target_type = target_type;
	m->count = 1;
}

static bool gc_cards_was_marked( gc_pheader *ph, int bid ) {
	gc_cards_page *c = (gc_cards_page*)ph->cards;
	return c && c->prev && bid < c->prev_blocks && (c->prev[bid>>3] & (1<<(bid&7))) != 0;
}

// Whether the block was handed out since the last collection; every block of a page made since is.
static bool gc_cards_was_taken( gc_pheader *ph, int bid ) {
	gc_cards_page *c = (gc_cards_page*)ph->cards;
	return !c || !c->taken || bid >= c->prev_blocks || (c->taken[bid>>3] & (1<<(bid&7))) != 0;
}

/* Called by the allocator, under its lock, for each run of blocks it hands out: a block handed out since the last
 * collection is new, whatever that collection's marks say of the free block it was. A conservative word can mark a free
 * block, and hl_gc_free_block frees a marked one; the stores that fill the new block need no card. */
static void gc_cards_taken( gc_pheader *ph, int bid, int count ) {
	if( !gc_cards_verify ) return;
	gc_cards_page *c = (gc_cards_page*)ph->cards;
	if( !c || !c->prev ) return;
	if( bid + count > c->prev_blocks ) count = c->prev_blocks - bid;
	if( count <= 0 ) return;
	gc_bits_clear(c->prev,bid,count);
	for(int b=bid;b<bid+count;b++) c->taken[b>>3] |= 1<<(b&7);
}

static uint64 gc_cards_hash_block( gc_pheader *ph, int bid ) {
	void **words = (void**)gc_allocator_block(ph,bid);
	int count = gc_allocator_block_bytes(ph,bid) / HL_WSIZE;
	uint64 h = 0xcbf29ce484222325ULL;
	for(int i=0;i<count;i++) h = (h ^ (uint64)(int_val)words[i]) * 0x100000001b3ULL;
	return h;
}

// The words of an old block that survived, as gc_flush_mark reads them.
GC_COLD static void gc_cards_check_block( gc_pheader *ph, int bid ) {
	gc_cards_page *c = (gc_cards_page*)ph->cards;
	void **block = (void**)(gc_allocator_block(ph,bid));
	void **start = block;
	int bytes = gc_allocator_block_bytes(ph,bid);
	int nwords = bytes / HL_WSIZE;
	unsigned int *mark_bits = NULL;
	hl_type *type = NULL;
	int pos = 0;
	if( ph->page_kind == MEM_KIND_DYNAMIC ) {
		type = *(hl_type**)block;
		if( !type ) return;
		if( type->mark_bits && type->kind != HFUN ) {
			mark_bits = type->mark_bits;
			if( type->kind == HENUM ) {
				mark_bits += ((venum*)block)->index;
				block += 2;
				nwords -= 2;
			} else {
				block++;
				pos++;
			}
		} else if( type == &hlt_array_storage ) {
			block++;
			pos++;
		} else if( type->kind == HFUN ) {
			vclosure *cl = (vclosure*)block;
			if( !cl->hasValue ) return;
			mark_bits = cl->hasValue == 2 ? gc_closure_wrap_mark_bits : gc_closure_val_mark_bits;
			if( cl->hasValue != 2 ) nwords = (int)(sizeof(vclosure) / HL_WSIZE);
			block++;
			pos++;
		} else if( type->kind == HBYTES || type->kind == HDYN || type->kind == HTYPE || type->kind == HREF || type->kind == HABSTRACT || type->kind == HNULL || type->kind == HMETHOD ) {
			mark_bits = gc_box_mark_bits;
			nwords = (int)(sizeof(vdynamic) / HL_WSIZE);
			block++;
			pos++;
		}
	}
	for(;pos<nwords;pos++,block++) {
		if( mark_bits && (mark_bits[pos >> 5] & (1 << (pos&31))) == 0 ) continue;
		void *v = *block;
		if( !v ) continue;
		gc_pheader *target = GC_GET_PAGE(v);
		if( !target || !INPAGE(v,target) ) continue;
		int tid = gc_allocator_get_block_id(target,v);
		if( tid < 0 || (target->bmp[tid>>3] & (1<<(tid&7))) == 0 ) continue;
		gc_cards_checked_words++;
		if( gc_cards_was_marked(target,tid) ) continue;
		size_t card = (size_t)((unsigned char*)block - ph->base) >> GC_CARD_BITS;
		if( c->cards[card] ) continue;
		/* A block neither live at the last collection nor handed out since is garbage that a stale word marked: no
		 * store since can have put it there, and the word is as stale as the one that marked it. */
		if( !gc_cards_was_taken(target,tid) ) {
			gc_cards_stale_words++;
			continue;
		}
		gc_cards_miss_add(ph,type,(int)(block - start),bytes,target,v);
	}
}

GC_COLD static void gc_cards_type_name( hl_type *t, char *out, int size ) {
	const uchar *name = NULL;
	if( t && (t->kind == HOBJ || t->kind == HSTRUCT) && t->obj ) name = t->obj->name;
	else if( t && t->kind == HENUM && t->tenum ) name = t->tenum->name;
	else if( t && t->kind == HABSTRACT ) name = t->abs_name;
	int i = 0;
	if( name )
		for(;name[i] && i < size - 1;i++)
			out[i] = name[i] < 127 && name[i] > 32 && name[i] != ',' ? (char)name[i] : '?';
	out[i] = 0;
}

/* With the world stopped, after the mark and before anything is finalized or freed. */
GC_COLD static void gc_cards_after_mark( void ) {
	if( !gc_cards_enabled ) return;
	if( gc_cards_verify ) {
		gc_cards_miss_count = 0;
		gc_cards_miss_total = gc_cards_miss_dropped = gc_cards_checked_words = gc_cards_stale_words = 0;
		GC_EACH_PAGE(ph) {
			gc_cards_page *c = (gc_cards_page*)ph->cards;
			if( !c || !c->prev || !MEM_HAS_PTR(ph->page_kind) ) continue;
			for(int bid=gc_allocator_first_block(ph);bid<ph->block_count && bid<c->prev_blocks;bid++) {
				if( (c->prev[bid>>3] & (1<<(bid&7))) == 0 || (ph->bmp[bid>>3] & (1<<(bid&7))) == 0 ) continue;
				if( !gc_allocator_block_bytes(ph,bid) ) continue;
				// a block no store has changed since cannot hold one that missed its card
				if( c->hash && gc_cards_hash_block(ph,bid) == c->hash[bid] ) continue;
				gc_cards_check_block(ph,bid);
			}
		}
		for(int i=0;i<gc_cards_miss_count;i++) {
			gc_cards_miss *m = &gc_cards_misses[i];
			char name[128], target[128];
			gc_cards_type_name(m->type,name,sizeof(name));
			gc_cards_type_name(m->target_type,target,sizeof(target));
			fprintf(gc_cards_out,"GC-CARDS-MISS,collection=%d,page_kind=%d,kind=%d,type=%s,word=%d,size=%d,target_page_kind=%d,target_kind=%d,target_type=%s,count=%lld\n",
				gc_stats.mark_count + 1,m->page_kind,m->type ? (int)m->type->kind : -1,name,m->word,m->size,
				m->target_page_kind,m->target_type ? (int)m->target_type->kind : -1,target,(long long)m->count);
		}
		fprintf(gc_cards_out,"GC-CARDS,collection=%d,checked=%lld,missed=%lld,places=%d,places_dropped=%lld,stale=%lld\n",
			gc_stats.mark_count + 1,(long long)gc_cards_checked_words,(long long)gc_cards_miss_total,gc_cards_miss_count,
			(long long)gc_cards_miss_dropped,(long long)gc_cards_stale_words);
		fflush(gc_cards_out);
		if( gc_cards_verify >= 2 && gc_cards_miss_total ) hl_fatal("A pointer store went round the write barrier (GC-CARDS-MISS)");
	}
	// this collection's marks are the old blocks of the next, with every card clean
	GC_EACH_PAGE(ph) {
		gc_cards_page *c = (gc_cards_page*)ph->cards;
		int blocks = ph->block_count, bytes = (blocks + 7) >> 3;
		int count = (ph->page_size + (1 << GC_CARD_BITS) - 1) >> GC_CARD_BITS;
		if( !c ) {
			c = (gc_cards_page*)calloc(1,sizeof(gc_cards_page));
			if( !c ) out_of_memory("cards");
		}
		if( c->prev_blocks != blocks ) {
			free(c->prev);
			free(c->taken);
			free(c->hash);
			c->prev = (unsigned char*)malloc(bytes);
			c->taken = gc_cards_verify ? (unsigned char*)malloc(bytes) : NULL;
			c->hash = gc_cards_verify && MEM_HAS_PTR(ph->page_kind) ? (uint64*)malloc(sizeof(uint64) * blocks) : NULL;
			if( !c->prev || (gc_cards_verify && (!c->taken || (MEM_HAS_PTR(ph->page_kind) && !c->hash))) ) out_of_memory("cards");
			c->prev_blocks = blocks;
		}
		if( c->taken ) memset(c->taken,0,bytes);
		if( c->cards_count != count ) {
			free(c->cards);
			c->cards = (unsigned char*)malloc(count);
			if( !c->cards ) out_of_memory("cards");
			c->cards_count = count;
		}
		memcpy(c->prev,ph->bmp,bytes);
		if( c->hash )
			for(int bid=gc_allocator_first_block(ph);bid<blocks;bid++)
				if( (c->prev[bid>>3] & (1<<(bid&7))) && gc_allocator_block_bytes(ph,bid) ) c->hash[bid] = gc_cards_hash_block(ph,bid);
		memset(c->cards,0,count);
		ph->cards = c;
	}
}

HL_API bool hl_gc_write_barrier_dropped( const char *family ) {
	return gc_cards_test_drop && (strcmp(gc_cards_test_drop,"all") == 0 || (family && strcmp(gc_cards_test_drop,family) == 0));
}

// Called where an allocation takes the collector's lock.
static bool gc_stress_due( void ) {
	if( !gc_stress_every ) return false;
	if( --gc_stress_left > 0 ) return false;
	gc_stress_left = gc_stress_every;
	return true;
}
