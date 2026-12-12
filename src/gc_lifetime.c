/*
   Included by gc.c only in a dedicated HL_GC_LIFETIME build. No allocation
   buffers: even JIT allocations come through the locked allocator. Track
   fixed classes in the nonmoving collector. Metadata lives outside the heap.
   Emit deltas for completed full collections, never a partial final interval.
*/
#ifdef HL_GC_LINES
# error Lifetime profiling requires fixed pages
#endif

typedef struct lifetime_site {
	struct lifetime_site *next;
	void *frames[2];
	int kind, size, id;
	long long allocated, first, second, live, mixed_dead, mixed_live, mixed_old;
	double slack;
} lifetime_site;

typedef struct lifetime_slot {
	lifetime_site *site;
	unsigned char age;
} lifetime_slot;

static lifetime_site *lifetime_table[16384];
static int lifetime_sites, lifetime_collection;
static FILE *lifetime_log;

static void lifetime_init( void ) {
	const char *path = getenv("HL_GC_LIFETIME_FILE");
	if( !path || !(lifetime_log = fopen(path,"w")) )
		hl_fatal("Set HL_GC_LIFETIME_FILE to a writable profile path");
	fprintf(lifetime_log,"HL-LIFETIME\t1\n");
}

static lifetime_site *lifetime_lookup( int kind, int size ) {
	void *frames[2] = {NULL,NULL};
	if( hl_get_thread() && hl_setup.capture_stack && hl_setup.resolve_symbol )
		hl_setup.capture_stack(frames,2);
	unsigned int hash = gc_census_hash(NULL,frames,2) ^ (unsigned int)(size + kind);
	lifetime_site **head = &lifetime_table[hash % 16384];
	for( lifetime_site *s = *head; s; s = s->next )
		if( s->kind == kind && s->size == size && s->frames[0] == frames[0] && s->frames[1] == frames[1] )
			return s;
	lifetime_site *s = (lifetime_site*)calloc(1,sizeof(*s));
	if( !s ) out_of_memory("lifetime site");
	memcpy(s->frames,frames,sizeof(frames));
	s->kind = kind;
	s->size = size;
	s->id = ++lifetime_sites;
	s->next = *head;
	*head = s;
	fprintf(lifetime_log,"S\t%d\t%d\t%d",s->id,kind,size);
	for(int i=0;i<2;i++) {
		fputc('\t',lifetime_log);
		if( frames[i] ) gc_census_write_frame(lifetime_log,frames[i]);
		else fputs("\"?\"",lifetime_log);
	}
	fputc('\n',lifetime_log);
	return s;
}

static void lifetime_record( void *ptr ) {
	gc_pheader *ph = GC_GET_PAGE(ptr);
	int part = gc_allocator_page_part(ph);
	if( part >= GC_FIXED_PARTS ) return;
	if( !ph->lifetime ) {
		ph->lifetime = (lifetime_slot*)calloc(ph->block_count,sizeof(lifetime_slot));
		if( !ph->lifetime ) out_of_memory("lifetime slots");
	}
	int bid = gc_allocator_get_block_id(ph,ptr);
	if( bid < 0 ) hl_fatal("Invalid lifetime slot");
	lifetime_slot *slot = &ph->lifetime[bid];
	slot->site = lifetime_lookup(ph->page_kind,GC_SIZES[part]);
	slot->site->allocated++;
	slot->age = 0;
}

static void lifetime_page( gc_pheader *ph ) {
	int live = 0, dead_new = 0;
	int first = gc_allocator_first_block(ph);
	for(int i=first;i<ph->block_count;i++) {
		lifetime_slot *slot = &ph->lifetime[i];
		if( !slot->site ) continue;
		if( ph->bmp[i>>3] & (1<<(i&7)) ) {
			live++;
		} else if( !slot->age ) dead_new++;
	}
	// Charge slack once, in proportion to live bytes on this fixed-size page.
	for(int i=first;i<ph->block_count;i++) {
		lifetime_slot *slot = &ph->lifetime[i];
		lifetime_site *s = slot->site;
		if( !s ) continue;
		if( !(ph->bmp[i>>3] & (1<<(i&7))) ) {
			if( !slot->age && live ) s->mixed_dead++;
			slot->site = NULL;
			continue;
		}
		s->live++;
		s->slack += (double)ph->page_size / live - s->size;
		if( dead_new ) {
			s->mixed_live++;
			if( slot->age ) s->mixed_old++;
		}
		if( slot->age == 0 ) s->first++;
		if( slot->age == 1 ) s->second++;
		if( slot->age < 2 ) slot->age++;
	}
}

static void lifetime_after_mark( void ) {
	GC_EACH_PAGE(ph)
		if( ph->lifetime ) lifetime_page(ph);
	for(int i=0;i<16384;i++)
		for( lifetime_site *s = lifetime_table[i]; s; s = s->next ) {
			if( !s->allocated && !s->live ) continue;
			fprintf(lifetime_log,"D\t%d\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\t%lld\t%.0f\n",
				s->id,s->allocated,s->first,s->second,s->live,s->mixed_dead,s->mixed_live,s->mixed_old,s->slack);
			s->allocated = s->first = s->second = s->live = s->mixed_dead = s->mixed_live = s->mixed_old = 0;
			s->slack = 0;
		}
	fprintf(lifetime_log,"C\t%d\n",++lifetime_collection);
	if( fflush(lifetime_log) || ferror(lifetime_log) ) hl_fatal("Lifetime profile write failed");
}
