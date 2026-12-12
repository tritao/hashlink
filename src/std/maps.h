#ifndef _MVALUE_LAYOUT
#ifdef _MNO_EXPORTS
#define _MVALUE_LAYOUT hlt_i32
#else
#define _MVALUE_LAYOUT hlt_dyn
#endif
#endif

/*
	Where an entry's value lives, and how the values block is allocated. By default the value is in `values`, which the
	collector scans as pointers. A map of scalar values (_MSCALAR) keeps them where no pointer scan reads them: in a values
	block without pointers, or in `entries` when `values` also holds the key.
*/
#ifdef _MVALUES_NOPTR
#define _MVAL_ARR(m) ((t_value*)(m)->values)
#else
// Pointer-bearing map values are typed hlt_array_storage (leading hl_type* word, then all pointer slots).
#define _MVAL_ARR(m) ((t_value*)((hl_type**)(m)->values + 1))
#endif
#ifndef _MVALUE
#define _MVALUE(m,c) _MVAL_ARR(m)[c].value
#endif

/*
	Entries live in insertion order in `entries`/`values`, appended at `nused`. Each hash cell heads a chain
	through `nexts`. A removed entry stays in place as a tombstone (`nexts[c] == _MDEAD`) until the next
	rebuild compacts the storage, so iteration order is insertion order and never depends on the hash.
*/

#undef t_map
#undef t_entry
#undef t_value
#undef t_key
#define t_key _MKEY_TYPE
#define t_map _MNAME(_map)
#define t_entry _MNAME(_entry)
#define t_value _MNAME(_value)
#define _MLIMIT 128
#define _MDEAD (-2)
#define _MSMALL(m) ((m)->maxentries < _MLIMIT)
#define _MINDEX(m,ckey) (_MSMALL(m) ? (int)((signed char*)(m)->cells)[ckey] : ((int*)(m)->cells)[ckey])
#define _MNEXT(m,c) (_MSMALL(m) ? (int)((signed char*)(m)->nexts)[c] : ((int*)(m)->nexts)[c])
#define _MSETINDEX(m,ckey,v) if( _MSMALL(m) ) ((signed char*)(m)->cells)[ckey] = (signed char)(v); else ((int*)(m)->cells)[ckey] = (v)
#define _MSETNEXT(m,c,v) if( _MSMALL(m) ) ((signed char*)(m)->nexts)[c] = (signed char)(v); else ((int*)(m)->nexts)[c] = (v)
#define _MLIVE(m,c) (_MNEXT(m,c) != _MDEAD)
#ifndef _MREHASH
#define _MREHASH(m,c) _MNAME(hash)(_MKEY(m,c))
#endif
/*
	A probe carries the key, its hash and its length. Only string keys have a length: `_MKLEN` measures it once per
	operation, `_MHASHN` hashes with it and `_MMATCH`/`_MSET` may read it as `klen`. Other keys leave it 0.
*/
#ifndef _MKLEN
#define _MKLEN(key) 0
#endif
#ifndef _MHASHN
#define _MHASHN(key,klen) _MNAME(hash)(key)
#endif
#ifdef _MNO_EXPORTS
#define _MSTATIC
#else
#define _MSTATIC static
#endif

typedef struct {
	hl_type *t;
	void *cells;
	void *nexts;
	t_entry *entries;
	void *values;
	int ncells;
	int nentries;	// live entries
	int nused;		// entries and tombstones, in insertion order
	int maxentries;
	hl_map_walk *walk;	// the record loops over the map walk with, from the first loop (maps.c)
} t_map;

static void *_MNAME(alloc_values)( int maxentries, void *home ) {
#ifdef _MVALUES_NOPTR
	return hl_gc_alloc_gen_owner(&hlt_bytes,maxentries * sizeof(t_value),MEM_KIND_NOPTR | MEM_ZERO,home);
#else
	hl_type **storage = (hl_type**)hl_gc_alloc_gen_owner(&hlt_array_storage,sizeof(hl_type*) + maxentries * sizeof(t_value),MEM_KIND_DYNAMIC | MEM_ZERO,home);
	*storage = &hlt_array_storage;
	return storage;
#endif
}

#ifndef _MNO_EXPORTS
HL_PRIM
#endif
t_map *_MNAME(alloc)() {
	t_map *m = (t_map*)hl_gc_alloc_gen(&hlt_map,sizeof(t_map),MEM_KIND_DYNAMIC | MEM_ZERO);
	m->t = &hlt_map;
	return m;
}

// The entry holding `key`, or -1.
static int _MNAME(probe_index)( t_map *m, t_key key, unsigned int hash, int klen ) {
	int c, ckey;
	(void)klen;
	if( !m->values ) return -1;
	ckey = (int)(hash & (unsigned)(m->ncells - 1));
	c = _MINDEX(m,ckey);
	while( c >= 0 ) {
		if( _MMATCH(c) )
			return c;
		c = _MNEXT(m,c);
	}
	return -1;
}

static _MVAL_TYPE *_MNAME(probe_find)( t_map *m, t_key key, unsigned int hash, int klen ) {
	int c = _MNAME(probe_index)(m,key,hash,klen);
	return c < 0 ? NULL : &_MVALUE(m,c);
}

_MSTATIC _MVAL_TYPE *_MNAME(find)( t_map *m, t_key key ) {
	int klen = _MKLEN(key);
	return _MNAME(probe_find)(m,key,_MHASHN(key,klen),klen);
}

// Moves the live entries, in order, into storage for `maxentries` entries and relinks the chains.
static void _MNAME(rebuild)( t_map *m, int maxentries ) {
	t_map old = *m, *o = &old;
	int n = 0, c;
	int ncells = 8;
	while( ncells < maxentries ) ncells <<= 1;

	int ksize = maxentries < _MLIMIT ? 1 : sizeof(int);
	// A loop may be walking the map: the positions this rebuild drops let it find its place again.
	hl_map_walk *moved = m->walk && o->nused > o->nentries ? m->walk : NULL;
	hl_map_walk *successor = moved ? hl_map_walk_moved(moved,o->nused - o->nentries) : NULL;
	int ndrops = 0;
	// The storage goes where the map is.
	void *home = hl_gc_owner_of(m);
	int csize = (ncells + maxentries) * ksize;
#ifdef _MNO_ENTRIES
	int total = csize;
#else
	int eoff = (csize + 7) & ~7;
	int total = eoff + maxentries * (int)sizeof(t_entry);
#endif
	// Same-capacity compaction only moves entries towards the front (n <= c).
	bool reuse = maxentries == o->maxentries;
	if( reuse ) {
		// A concurrent marker may still need the old contents, including the tail we clear below.
		hl_gc_before_write(_MVAL_ARR(m),maxentries * sizeof(t_value));
	} else {
		hl_gc_store_ref(&m->values,_MNAME(alloc_values)(maxentries,home),&hlt_bytes);
		hl_gc_store_ref(&m->cells,hl_gc_alloc_gen_owner(&hlt_bytes,total,MEM_KIND_NOPTR,home),&hlt_bytes);
	}
	m->nexts = (signed char*)m->cells + ncells * ksize;
#ifdef _MNO_ENTRIES
	m->entries = NULL;
#else
	m->entries = (t_entry*)((signed char*)m->cells + eoff);
#endif
	m->ncells = ncells;
	m->maxentries = maxentries;
	memset(m->cells,0xFF,ncells * ksize);
	for(c=0;c<o->nused;c++) {
		if( !_MLIVE(o,c) ) {
			if( moved ) hl_map_walk_drop(moved,ndrops++,c);
			continue;
		}
		unsigned int hash = _MREHASH(o,c);
		int ckey = (int)(hash & (unsigned)(ncells - 1));
#ifndef _MNO_ENTRIES
		memmove((char*)m->entries + n * sizeof(t_entry),(char*)o->entries + c * sizeof(t_entry),sizeof(t_entry));
#endif
		_MVAL_ARR(m)[n] = _MVAL_ARR(o)[c];
		_MSETNEXT(m,n,_MINDEX(m,ckey));
		_MSETINDEX(m,ckey,n);
		n++;
	}
	// Clear vacated slots so the collector does not retain stale references.
	if( reuse )
		memset(_MVAL_ARR(m)+n,0,(maxentries-n)*sizeof(t_value));
	hl_gc_record_write(_MVAL_ARR(m),maxentries * sizeof(t_value));
	m->nused = n;
	m->nentries = n;
	if( successor ) hl_gc_store_ref(&m->walk,successor,&hlt_bytes);
}

// Called when every slot is used: compacts if enough are tombstones, grows otherwise.
static void _MNAME(make_room)( t_map *m ) {
	int max = m->maxentries;
	if( max == 0 )
		max = H_SIZE_INIT;
	else if( m->nentries * 4 > max * 3 )
		max = ((max * 3) + 1) >> 1;
	_MNAME(rebuild)(m,max);
}

static void _MNAME(probe_set)( t_map *m, t_key key, unsigned int hash, int klen, _MVAL_TYPE value ) {
	int c, ckey;
	(void)klen;
	if( m->values ) {
		ckey = (int)(hash & (unsigned)(m->ncells - 1));
		c = _MINDEX(m,ckey);
		while( c >= 0 ) {
			if( _MMATCH(c) ) {
				hl_gc_copy_values(&_MVALUE(m,c),&value,sizeof(value),&_MVALUE_LAYOUT);
				return;
			}
			c = _MNEXT(m,c);
		}
	}
	if( m->nused == m->maxentries )
		_MNAME(make_room)(m);
	ckey = (int)(hash & (unsigned)(m->ncells - 1));
	c = m->nused++;
	_MSET(c);
	_MSETNEXT(m,c,_MINDEX(m,ckey));
	_MSETINDEX(m,ckey,c);
	hl_gc_copy_values(&_MVALUE(m,c),&value,sizeof(value),&_MVALUE_LAYOUT);
	m->nentries++;
}

_MSTATIC void _MNAME(set_impl)( t_map *m, t_key key, _MVAL_TYPE value ) {
	int klen = _MKLEN(key);
	_MNAME(probe_set)(m,key,_MHASHN(key,klen),klen,value);
}

static bool _MNAME(probe_remove)( t_map *m, t_key key, unsigned int hash, int klen ) {
	int c, prev = -1, ckey;
	(void)klen;
	if( !m->cells ) return false;
	ckey = (int)(hash & (unsigned)(m->ncells - 1));
	c = _MINDEX(m,ckey);
	while( c >= 0 ) {
		if( _MMATCH(c) ) {
			int next = _MNEXT(m,c);
			if( prev >= 0 ) {
				_MSETNEXT(m,prev,next);
			} else {
				_MSETINDEX(m,ckey,next);
			}
			_MSETNEXT(m,c,_MDEAD);
			m->nentries--;
			_MERASE(c);
			hl_gc_clear_values(&_MVALUE(m,c),sizeof(_MVAL_TYPE),&_MVALUE_LAYOUT);
			return true;
		}
		prev = c;
		c = _MNEXT(m,c);
	}
	return false;
}

#ifndef _MNO_EXPORTS

HL_PRIM void _MNAME(set)( t_map *m, t_key key, _MVAL_TYPE value ) {
	_MNAME(set_impl)(m,_MNAME(filter)(key),value);
}

HL_PRIM bool _MNAME(exists)( t_map *m, t_key key ) {
	return _MNAME(find)(m,_MNAME(filter)(key)) != NULL;
}

#ifndef _MSCALAR
HL_PRIM vdynamic* _MNAME(get)( t_map *m, t_key key ) {
	vdynamic **v = _MNAME(find)(m,_MNAME(filter)(key));
	if( v == NULL ) return NULL;
	return *v;
}
#else
/*
	A lookup that boxes nothing: the entry holding `key` (-1 when there is none), then the value of an entry so found,
	valid until the map next changes.
*/
HL_PRIM int _MNAME(index)( t_map *m, t_key key ) {
	int klen;
	key = _MNAME(filter)(key);
	klen = _MKLEN(key);
	return _MNAME(probe_index)(m,key,_MHASHN(key,klen),klen);
}

HL_PRIM _MVAL_TYPE _MNAME(value)( t_map *m, int c ) {
	return _MVALUE(m,c);
}
#endif

HL_PRIM bool _MNAME(remove)( t_map *m, t_key key ) {
	int klen;
	key = _MNAME(filter)(key);
	klen = _MKLEN(key);
	return _MNAME(probe_remove)(m,key,_MHASHN(key,klen),klen);
}

HL_PRIM varray* _MNAME(keys)( t_map *m ) {
	varray *a = hl_alloc_array(&hlt_key,m->nentries);
	t_key *keys = hl_aptr(a,t_key);
	int p = 0;
	int c;
	for(c=0;c<m->nused;c++) {
		if( !_MLIVE(m,c) ) continue;
		t_key key = _MKEY(m,c);
		hl_gc_copy_values(&keys[p++],&key,sizeof(key),&hlt_key);
	}
	return a;
}

#ifndef _MSCALAR
HL_PRIM varray* _MNAME(values)( t_map *m ) {
	varray *a = hl_alloc_array(&hlt_dyn,m->nentries);
	vdynamic **values = hl_aptr(a,vdynamic*);
	int p = 0;
	int c;
	for(c=0;c<m->nused;c++) {
		if( !_MLIVE(m,c) ) continue;
		hl_gc_store_ref(&values[p++],_MVALUE(m,c),&hlt_dyn);
	}
	return a;
}
#else
// The values as an array of `t`, the scalar type they were stored from (hl_map_scalar_read).
HL_PRIM varray* _MNAME(values)( t_map *m, hl_type *t ) {
	varray *a = hl_alloc_array(t,m->nentries);
	int size = hl_type_size(t);
	int p = 0;
	int c;
	for(c=0;c<m->nused;c++) {
		if( !_MLIVE(m,c) ) continue;
		hl_map_scalar_read(hl_aptr(a,vbyte) + (p++) * size,_MVALUE(m,c),t);
	}
	return a;
}
#endif

// Maps that are cleared and refilled every frame would otherwise regrow through the whole size ladder each time,
// so a cleared map of moderate size keeps its storage and only forgets its entries.
#define _MCLEAR_KEEP_ENTRIES 65536

HL_PRIM void _MNAME(clear)( t_map *m ) {
	if( m->walk ) hl_gc_store_ref(&m->walk,hl_map_walk_cleared(m->walk),&hlt_bytes);
	if( m->values && m->maxentries <= _MCLEAR_KEEP_ENTRIES ) {
		int ksize = _MSMALL(m) ? 1 : sizeof(int);
		memset(m->cells,0xFF,m->ncells * ksize);
#ifndef _MNO_ENTRIES
		memset(m->entries,0,m->maxentries * sizeof(t_entry));
#endif
		hl_gc_clear_values(_MVAL_ARR(m),m->maxentries * sizeof(t_value),&hlt_bytes);
		m->nentries = 0;
		m->nused = 0;
		return;
	}
	hl_map_walk *walk = m->walk;
	hl_gc_clear_values(&m->cells,sizeof(t_map) - offsetof(t_map,cells),&hlt_bytes);
	hl_gc_store_ref(&m->walk,walk,&hlt_bytes);
}

// A structural copy: same entries in the same order, tombstones included, no rehash. No loop walks the copy yet.
HL_PRIM t_map *_MNAME(copy)( t_map *m ) {
	t_map *c = (t_map*)hl_gc_alloc_gen(&hlt_map,sizeof(t_map),MEM_KIND_DYNAMIC | MEM_ZERO);
	*c = *m;
	c->t = &hlt_map;
	c->walk = NULL;
	hl_gc_record_write(c,sizeof(t_map));
	if( !m->values )
		return c;
	int ksize = _MSMALL(m) ? 1 : sizeof(int);
	int csize = (m->ncells + m->maxentries) * ksize;
#ifdef _MNO_ENTRIES
	int total = csize;
#else
	int eoff = (csize + 7) & ~7;
	int total = eoff + m->maxentries * (int)sizeof(t_entry);
#endif
	hl_gc_store_ref(&c->values,_MNAME(alloc_values)(m->maxentries,NULL),&hlt_bytes);
	memcpy(_MVAL_ARR(c),_MVAL_ARR(m),m->maxentries * sizeof(t_value));
	hl_gc_record_write(_MVAL_ARR(c),m->maxentries * sizeof(t_value));
	hl_gc_store_ref(&c->cells,hl_gc_alloc_noptr(total),&hlt_bytes);
	c->nexts = (signed char*)c->cells + m->ncells * ksize;
#ifdef _MNO_ENTRIES
	c->entries = NULL;
#else
	c->entries = (t_entry*)((signed char*)c->cells + eoff);
#endif
	memcpy(c->cells,m->cells,total);
	return c;
}

/*
	A loop over the map walks its entries where they are (maps.c): it takes the map's walk record and the end of the
	entries, then `next` gives each live entry before `end`, read with `key` and `value`. `next` gives -1 when none is
	left, and -2 when entries moved since `walk` was taken: the loop translates its position and end through the record.
*/
HL_PRIM hl_map_walk *_MNAME(walk)( t_map *m ) {
	if( !m->walk ) hl_gc_store_ref(&m->walk,hl_map_walk_alloc(),&hlt_bytes);
	return m->walk;
}

HL_PRIM int _MNAME(end)( t_map *m ) {
	return m->nused;
}

HL_PRIM int _MNAME(next)( t_map *m, hl_map_walk *walk, int from, int end ) {
	if( walk != m->walk ) return -2;
	for(;from<end;from++)
		if( _MLIVE(m,from) ) return from;
	return -1;
}

HL_PRIM t_key _MNAME(key)( t_map *m, int c ) {
	return _MKEY(m,c);
}

#ifndef _MSCALAR
HL_PRIM vdynamic *_MNAME(value)( t_map *m, int c ) {
	return _MVALUE(m,c);
}
#endif

HL_PRIM int _MNAME(size)( t_map *m ) {
	return m->nentries;
}


#endif

#undef hlt_key
#undef _MKEY_TYPE
#undef _MNAME
#undef _MMATCH
#undef _MKEY
#undef _MSET
#undef _MERASE
#undef _MREHASH
#undef _MOLD_KEY
#undef _MINDEX
#undef _MNEXT
#undef _MSETINDEX
#undef _MSETNEXT
#undef _MLIVE
#undef _MSMALL
#undef _MDEAD
#undef _MSTATIC
#undef _MKLEN
#undef _MHASHN

#undef _MVALUE_LAYOUT
#undef _MVALUE
#undef _MVAL_ARR
#undef _MVALUES_NOPTR
#undef _MSCALAR
#undef _MNO_ENTRIES
