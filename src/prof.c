/*
 * HashLink profiler recorder. See hlprof.h, and docs/PROFILER.md in Haxeon for the design.
 *
 * Every thread writes records into its own chunk with plain stores and publishes its write position with a release store.
 * The consumer reads positions with acquire loads, so neither side takes a lock to record or drain. The only atomic
 * read-modify-write a producer makes is taking a chunk from the pool, once per HL_PROF_CHUNK_SIZE bytes.
 */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "hlprof.h"
#include "profile_events.h"

#ifdef HL_WIN
#	undef _GUID
#	include <windows.h>
#else
#	include <pthread.h>
#	include <sched.h>
#	include <time.h>
#	include <unistd.h>
#	include <sys/mman.h>
#	ifdef __linux__
#		include <sys/syscall.h>
#	endif
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#	define PROF_X86
#	ifdef _MSC_VER
#		include <intrin.h>
#	else
#		include <cpuid.h>
#		include <x86intrin.h>
#	endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#	define PROF_ARM64
#	ifdef _MSC_VER
#		include <intrin.h>
#	endif
#endif

HL_PRIM int hl_thread_id();

/* ---- atomics ---------------------------------------------------------------------------------------------------- */

#if defined(_MSC_VER) && !defined(__clang__)
#	if defined(PROF_X86)
	/* x86 orders loads and stores as acquire/release already; only the compiler must not reorder around them. */
#		define LOAD_ACQUIRE_PTR(p) prof_load_ptr((void *volatile*)(p))
#		define STORE_RELEASE_PTR(p,v) do { _ReadWriteBarrier(); *(void *volatile*)(p) = (v); } while(0)
#		define LOAD_ACQUIRE_INT(p) prof_load_int((volatile int*)(p))
#		define STORE_RELEASE_INT(p,v) do { _ReadWriteBarrier(); *(volatile int*)(p) = (v); } while(0)
static __forceinline void *prof_load_ptr( void *volatile *p ) { void *v = *p; _ReadWriteBarrier(); return v; }
static __forceinline int prof_load_int( volatile int *p ) { int v = *p; _ReadWriteBarrier(); return v; }
#	else
#		define LOAD_ACQUIRE_PTR(p) ((void*)__ldar64((unsigned __int64 volatile*)(p)))
#		define STORE_RELEASE_PTR(p,v) __stlr64((unsigned __int64 volatile*)(p),(unsigned __int64)(v))
#		define LOAD_ACQUIRE_INT(p) ((int)__ldar32((unsigned __int32 volatile*)(p)))
#		define STORE_RELEASE_INT(p,v) __stlr32((unsigned __int32 volatile*)(p),(unsigned __int32)(v))
#	endif
#	define CAS64(p,expected,desired) (_InterlockedCompareExchange64((volatile __int64*)(p),(__int64)(desired),(__int64)(expected)) == (__int64)(expected))
#	define FETCH_ADD32(p,v) _InterlockedExchangeAdd((volatile long*)(p),(long)(v))
#	define FETCH_ADD64(p,v) _InterlockedExchangeAdd64((volatile __int64*)(p),(__int64)(v))
#	define EXCHANGE_INT(p,v) _InterlockedExchange((volatile long*)(p),(long)(v))
#	define FORCE_INLINE __forceinline
#	define NO_INLINE __declspec(noinline)
#	define COMPILER_BARRIER() _ReadWriteBarrier()
#	define FULL_FENCE() MemoryBarrier()
#else
#	define LOAD_ACQUIRE_PTR(p) __atomic_load_n((void**)(p),__ATOMIC_ACQUIRE)
#	define STORE_RELEASE_PTR(p,v) __atomic_store_n((void**)(p),(void*)(v),__ATOMIC_RELEASE)
#	define LOAD_ACQUIRE_INT(p) __atomic_load_n((int*)(p),__ATOMIC_ACQUIRE)
#	define STORE_RELEASE_INT(p,v) __atomic_store_n((int*)(p),(v),__ATOMIC_RELEASE)
static inline bool prof_cas64( volatile unsigned long long *p, unsigned long long expected, unsigned long long desired ) {
	return __atomic_compare_exchange_n(p,&expected,desired,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
#	define CAS64(p,expected,desired) prof_cas64((p),(expected),(desired))
#	define FETCH_ADD32(p,v) __atomic_fetch_add((p),(v),__ATOMIC_RELAXED)
#	define FETCH_ADD64(p,v) __atomic_fetch_add((p),(v),__ATOMIC_RELAXED)
#	define EXCHANGE_INT(p,v) __atomic_exchange_n((int*)(p),(v),__ATOMIC_SEQ_CST)
#	define FORCE_INLINE inline __attribute__((always_inline))
#	define NO_INLINE __attribute__((noinline))
#	define COMPILER_BARRIER() __atomic_signal_fence(__ATOMIC_SEQ_CST)
#	define FULL_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif

/* ---- clock ------------------------------------------------------------------------------------------------------ */

static int tick_kind;
static bool use_tsc;
static unsigned long long nominal_hz;
static unsigned long long base_ticks;
#ifdef HL_WIN
static unsigned long long qpc_frequency;
#endif

HL_PRIM unsigned long long hl_prof_monotonic_ns( void ) {
#ifdef HL_WIN
	LARGE_INTEGER counter;
	unsigned long long value;
	QueryPerformanceCounter(&counter);
	value = (unsigned long long)counter.QuadPart;
	return value / qpc_frequency * 1000000000ULL + value % qpc_frequency * 1000000000ULL / qpc_frequency;
#else
	struct timespec now;
#	ifdef CLOCK_MONOTONIC_RAW
	clock_gettime(CLOCK_MONOTONIC_RAW,&now);
#	else
	clock_gettime(CLOCK_MONOTONIC,&now);
#	endif
	return (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec;
#endif
}

static unsigned long long slow_ticks( void ) {
#if defined(PROF_ARM64) && defined(_MSC_VER)
	return (unsigned long long)_ReadStatusReg(ARM64_CNTVCT);
#elif defined(PROF_ARM64)
	unsigned long long value;
	__asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(value));
	return value;
#elif defined(HL_WIN)
	LARGE_INTEGER counter;
	QueryPerformanceCounter(&counter);
	return (unsigned long long)counter.QuadPart;
#else
	return hl_prof_monotonic_ns();
#endif
}

static FORCE_INLINE unsigned long long now_ticks( void ) {
#ifdef PROF_X86
	if( use_tsc ) return __rdtsc();
#endif
	return slow_ticks();
}

HL_PRIM unsigned long long hl_prof_ticks( void ) {
	return now_ticks();
}

static bool invariant_tsc( void ) {
#if defined(PROF_X86) && defined(_MSC_VER)
	int info[4];
	__cpuid(info,0x80000000);
	if( (unsigned int)info[0] < 0x80000007 ) return false;
	__cpuid(info,0x80000007);
	return (info[3] & (1 << 8)) != 0;
#elif defined(PROF_X86)
	unsigned int a, b, c, d;
	if( __get_cpuid_max(0x80000000,NULL) < 0x80000007 || !__get_cpuid(0x80000007,&a,&b,&c,&d) ) return false;
	return (d & (1 << 8)) != 0;
#else
	return false;
#endif
}

static void clock_init( void ) {
	if( tick_kind ) return;
#ifdef HL_WIN
	{
		LARGE_INTEGER frequency;
		QueryPerformanceFrequency(&frequency);
		qpc_frequency = (unsigned long long)frequency.QuadPart;
	}
#endif
	use_tsc = invariant_tsc();
	if( use_tsc ) {
		/* Only informative: readers convert ticks with the session's clock pairs. */
		unsigned long long ns0 = hl_prof_monotonic_ns(), t0 = now_ticks(), ns1;
		do ns1 = hl_prof_monotonic_ns(); while( ns1 - ns0 < 2000000 );
		nominal_hz = (now_ticks() - t0) * 1000000000ULL / (ns1 - ns0);
		tick_kind = HL_PROF_TICKS_TSC;
	} else {
#if defined(PROF_ARM64) && defined(_MSC_VER)
		nominal_hz = (unsigned long long)_ReadStatusReg(ARM64_CNTFRQ_EL0);
		tick_kind = HL_PROF_TICKS_CNTVCT;
#elif defined(PROF_ARM64)
		__asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(nominal_hz));
		tick_kind = HL_PROF_TICKS_CNTVCT;
#elif defined(HL_WIN)
		nominal_hz = qpc_frequency;
		tick_kind = HL_PROF_TICKS_QPC;
#else
		nominal_hz = 1000000000ULL;
		tick_kind = HL_PROF_TICKS_NS;
#endif
	}
}

HL_PRIM int hl_prof_tick_kind( void ) { clock_init(); return tick_kind; }
HL_PRIM unsigned long long hl_prof_nominal_hz( void ) { clock_init(); return nominal_hz; }
HL_PRIM unsigned long long hl_prof_base_ticks( void ) { return base_ticks; }

/* ---- chunk pool ------------------------------------------------------------------------------------------------- */

typedef struct {
	volatile int finished;      // set with release once size and next are final
	unsigned int size;          // bytes written, valid once finished
	int next;                   // the chunk the thread continued in, valid once finished
	int free_next;              // free list link
} prof_chunk;

static unsigned char *pool;
static prof_chunk *chunks;
static int chunk_count;
/* The free list head: tag << 32 | (index + 1), 0 when empty. The tag changes on every push and pop, against ABA. */
static volatile unsigned long long free_head;
static volatile long chunks_free;

static FORCE_INLINE unsigned char *chunk_data( int index ) {
	return pool + (size_t)index * HL_PROF_CHUNK_SIZE;
}

static int pool_pop( void ) {
	unsigned long long head, next;
	int index;
	do {
		head = free_head;
		if( (unsigned int)head == 0 ) return -1;
		index = (int)(unsigned int)head - 1;
		next = ((head >> 32) + 1) << 32 | (unsigned int)(chunks[index].free_next + 1);
	} while( !CAS64(&free_head,head,next) );
	FETCH_ADD32(&chunks_free,-1);
	return index;
}

static void pool_push( int index ) {
	unsigned long long head, next;
	do {
		head = free_head;
		chunks[index].free_next = (int)(unsigned int)head - 1;
		next = ((head >> 32) + 1) << 32 | (unsigned int)(index + 1);
	} while( !CAS64(&free_head,head,next) );
	FETCH_ADD32(&chunks_free,1);
}

static void pool_reset( void ) {
	free_head = 0;
	chunks_free = 0;
	for(int i=chunk_count-1;i>=0;i--) {
		chunks[i].finished = 0;
		pool_push(i);
	}
}

static bool pool_allocate( unsigned int pool_mib ) {
	int count = (int)(((unsigned long long)pool_mib << 20) / HL_PROF_CHUNK_SIZE);
	if( count < 16 ) count = 16;
	if( pool && count <= chunk_count ) return true;
	/* The pool lives as long as the process, so a record still being written when a session stops lands in valid memory.
	   A bigger session replaces it while no session records. */
	if( pool ) {
#ifdef HL_WIN
		VirtualFree(pool,0,MEM_RELEASE);
#else
		munmap(pool,(size_t)chunk_count * HL_PROF_CHUNK_SIZE);
#endif
		free(chunks);
		pool = NULL;
		chunks = NULL;
		chunk_count = 0;
	}
#ifdef HL_WIN
	pool = (unsigned char*)VirtualAlloc(NULL,(size_t)count * HL_PROF_CHUNK_SIZE,MEM_RESERVE | MEM_COMMIT,PAGE_READWRITE);
#else
	pool = (unsigned char*)mmap(NULL,(size_t)count * HL_PROF_CHUNK_SIZE,PROT_READ | PROT_WRITE,MAP_PRIVATE | MAP_ANONYMOUS,-1,0);
	if( pool == MAP_FAILED ) pool = NULL;
#endif
	chunks = (prof_chunk*)calloc((size_t)count,sizeof(prof_chunk));
	if( pool == NULL || chunks == NULL ) {
		free(chunks);
		chunks = NULL;
		pool = NULL;
		return false;
	}
	chunk_count = count;
	return true;
}

/* ---- thread states ---------------------------------------------------------------------------------------------- */

/* Calls dropped for being short, counted per key until the thread writes them as a PROFILE_EVENT_DROPPED_CALLS event. */
#define DROPPED_SLOTS 256
#define DROPPED_PROBES 8
typedef struct {
	unsigned long long key;
	unsigned int count;
} prof_dropped;

typedef struct prof_thread prof_thread;
struct prof_thread {
	/* Written by the producer. pos is published with release; the rest is the producer's own. Records are written at cur.
	   pos lags it over held, the run of ENTER records at the end that a short exit may still take back, and catches up
	   when anything after them is kept. */
	unsigned char *volatile pos;
	unsigned char *cur;
	unsigned char *held;
	int held_recording;         // recording_changes when the held run began: a pause in between keeps it
	unsigned char *end;
	int chunk;
	unsigned int session;
	unsigned int tid;
	volatile int first_chunk;   // the session's first chunk, published before pos moves into it
	volatile int exited;
	/* ENTER records minus EXIT records over the thread's life, across sessions, so a depth saved by a try before
	   recording started still measures what a throw skipped after it started. */
	int depth;
	/* Nonzero while the thread writes a record, for a stop to wait on before it touches the thread's state. Only the
	   thread changes it; a count, so a signal handler recording on the thread leaves it as it found it. */
	volatile int writing;
	int dropped_used;
	prof_dropped dropped[DROPPED_SLOTS];
	char producer_padding[64];
	/* Written by the consumer. */
	int read_chunk;
	unsigned int read_offset;
	prof_thread *next;
};

static HL_THREAD_VAR prof_thread *prof_current;
static prof_thread *threads;
static unsigned int session_id;
static volatile unsigned long long stall_count;
static volatile unsigned long long stall_ticks;
static unsigned long long drained_bytes;
static volatile unsigned long long lost_records;
/* Nonzero while the calling thread must not wait for the consumer to free a chunk (see hl_prof_no_wait). */
static HL_THREAD_VAR int no_wait_depth;
/* Calls shorter than this are dropped as they exit (0 keeps every call). Set from min_call_ns when a session starts. */
static unsigned int min_call_ns;
static unsigned long long min_call_ticks;
static volatile int recording_changes;

HL_PRIM volatile int hl_prof_on = 0;

#ifdef HL_WIN
static SRWLOCK registry_lock = SRWLOCK_INIT;
#	define REGISTRY_LOCK() AcquireSRWLockExclusive(&registry_lock)
#	define REGISTRY_UNLOCK() ReleaseSRWLockExclusive(&registry_lock)
#else
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
#	define REGISTRY_LOCK() pthread_mutex_lock(&registry_lock)
#	define REGISTRY_UNLOCK() pthread_mutex_unlock(&registry_lock)
#endif

static void thread_reset( prof_thread *t ) {
	t->pos = NULL;
	t->cur = NULL;
	t->held = NULL;
	t->end = NULL;
	t->dropped_used = 0;
	memset(t->dropped,0,sizeof(t->dropped));
	t->chunk = -1;
	t->first_chunk = -1;
	t->read_chunk = -1;
	t->read_offset = 0;
	t->session = session_id;
}

static void thread_exited( prof_thread *t );

/* A thread the runtime does not know about (a native thread recording through _penter or a boundary hook) never calls
   hl_prof_thread_exit: the system tells the profiler when it exits instead, so its state and chunk are not kept forever. */
#ifdef HL_WIN
static DWORD exit_slot = FLS_OUT_OF_INDEXES;
static BOOLEAN (NTAPI *dll_shutdown_in_progress)( void );
/* During process shutdown the consumer may have been killed holding the registry lock: the state is left, as the process
   is going away. */
static void WINAPI on_thread_exit( void *t ) {
	if( t && !(dll_shutdown_in_progress && dll_shutdown_in_progress()) ) thread_exited((prof_thread*)t);
}
#	define WATCH_EXIT(t) do { if( exit_slot == FLS_OUT_OF_INDEXES ) { \
			*(FARPROC*)&dll_shutdown_in_progress = GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"RtlDllShutdownInProgress"); \
			exit_slot = FlsAlloc(on_thread_exit); } \
		if( exit_slot != FLS_OUT_OF_INDEXES ) FlsSetValue(exit_slot,(t)); } while(0)
#	define UNWATCH_EXIT() do { if( exit_slot != FLS_OUT_OF_INDEXES ) FlsSetValue(exit_slot,NULL); } while(0)
#else
static pthread_key_t exit_key;
static bool exit_key_ready;
static void on_thread_exit( void *t ) { if( t ) thread_exited((prof_thread*)t); }
#	define WATCH_EXIT(t) do { if( !exit_key_ready ) exit_key_ready = pthread_key_create(&exit_key,on_thread_exit) == 0; \
		if( exit_key_ready ) pthread_setspecific(exit_key,(t)); } while(0)
#	define UNWATCH_EXIT() do { if( exit_key_ready ) pthread_setspecific(exit_key,NULL); } while(0)
#endif

/* The calling thread's state for the current session: created on the thread's first record, reset when a new session
   begins. Slow path only. */
static prof_thread *thread_state( void ) {
	prof_thread *t = prof_current;
	if( t && t->session == session_id ) return t;
	REGISTRY_LOCK();
	if( t == NULL ) {
		t = (prof_thread*)calloc(1,sizeof(prof_thread));
		if( t == NULL ) { REGISTRY_UNLOCK(); return NULL; }
		t->tid = (unsigned int)hl_thread_id();
		t->next = threads;
		threads = t;
		prof_current = t;
		WATCH_EXIT(t);
	}
	if( t->session != session_id ) thread_reset(t);
	REGISTRY_UNLOCK();
	return t;
}

static void yield_thread( void ) {
#ifdef HL_WIN
	SwitchToThread();
#else
	sched_yield();
#endif
}

/* Moves the thread to a fresh chunk with room for bytes. When the pool is empty the thread waits for the consumer and the
   wait is recorded as a STALL; without wait, or once recording stopped, the record is lost and NULL returned. */
static unsigned char *next_chunk( prof_thread *t, unsigned int bytes, bool wait ) {
	unsigned long long stall_started = 0;
	unsigned char *p;
	int index = pool_pop();
	if( bytes + 16 > HL_PROF_CHUNK_SIZE ) return NULL;
	while( index < 0 ) {
		if( !wait || !hl_prof_on ) {
			if( stall_started ) hl_blocking(false);
			FETCH_ADD64(&lost_records,1);
			return NULL;
		}
		if( !stall_started ) {
			stall_started = now_ticks();
			/* The consumer may wait for a collection before it frees a chunk, and a collection waits for every thread that
			   does not block: a stalled thread blocks, as it touches only the pool until it has a chunk. */
			hl_blocking(true);
		}
		yield_thread();
		index = pool_pop();
	}
	if( stall_started ) hl_blocking(false);
	/* The finished chunk keeps any held ENTER records: they can no longer be taken back. */
	t->held = NULL;
	if( t->chunk >= 0 ) {
		prof_chunk *old = chunks + t->chunk;
		old->size = (unsigned int)(t->cur - chunk_data(t->chunk));
		old->next = index;
		STORE_RELEASE_INT(&old->finished,1);
	} else
		STORE_RELEASE_INT(&t->first_chunk,index);
	chunks[index].finished = 0;
	t->chunk = index;
	p = chunk_data(index);
	t->end = p + HL_PROF_CHUNK_SIZE;
	if( stall_started ) {
		unsigned long long ended = now_ticks();
		((unsigned long long*)p)[0] = ((unsigned long long)HL_PROF_STALL << 56) | ((stall_started - base_ticks) & HL_PROF_TICK_MASK);
		((unsigned long long*)p)[1] = (ended - base_ticks) & HL_PROF_TICK_MASK;
		p += 16;
		FETCH_ADD64(&stall_count,1);
		FETCH_ADD64(&stall_ticks,ended - stall_started);
	}
	t->cur = p;
	STORE_RELEASE_PTR(&t->pos,p);
	return p;
}

/* Room for a record of bytes (a multiple of 8) on t, the calling thread between writer_begin and writer_end, or NULL. */
static FORCE_INLINE unsigned char *reserve( prof_thread *t, unsigned int bytes ) {
	unsigned char *p = t->cur;
	/* A chunk is never filled to its last byte, so a published position always lies inside its own chunk; a position at
	   the end would equal the start of the chunk after it in the pool. */
	if( p == NULL || (size_t)(t->end - p) <= bytes ) p = next_chunk(t,bytes,no_wait_depth == 0);
	return p;
}

/* Set when the platform has no process-wide barrier (see process_barrier): each writer then fences instead. */
static int writer_fence;

/* The calling thread's state, marked as writing a record, or NULL when not recording. The mark comes before the check
   of hl_prof_on: a stop turns recording off, makes every thread pass a barrier, then waits for the marks, so a writer
   either sees recording off or is waited for (see hl_prof_stop). Pair with writer_end. */
static FORCE_INLINE prof_thread *writer_begin( void ) {
	prof_thread *t = prof_current;
	if( t == NULL || t->session != session_id ) {
		t = thread_state();
		if( t == NULL ) return NULL;
	}
	t->writing++;
	if( writer_fence ) FULL_FENCE(); else COMPILER_BARRIER();
	if( !hl_prof_on ) {
		STORE_RELEASE_INT(&t->writing,t->writing - 1);
		return NULL;
	}
	return t;
}

/* Publishes the end of the thread's writing with release, so a stop that sees it sees the records too. */
static FORCE_INLINE void writer_end( prof_thread *t ) {
	STORE_RELEASE_INT(&t->writing,t->writing - 1);
}

static FORCE_INLINE unsigned long long head( int kind ) {
	return ((unsigned long long)kind << 56) | ((now_ticks() - base_ticks) & HL_PROF_TICK_MASK);
}

/* Keeps the record at p, and with it every ENTER record held before it. */
#define COMMIT(t,p,bytes) do { (t)->cur = (p) + (bytes); (t)->held = NULL; STORE_RELEASE_PTR(&(t)->pos,(t)->cur); } while(0)

/* ---- dropped calls ---------------------------------------------------------------------------------------------- */

/* Writes the thread's dropped-call counts as one PROFILE_EVENT_DROPPED_CALLS event (entries of u64 key, u32 count, u32 0)
   and clears them. The producer calls it, or another thread once the producer can no longer write (stop, thread exit),
   which must not wait for a chunk. */
static void write_dropped( prof_thread *t, bool wait ) {
	unsigned int length = (unsigned int)t->dropped_used * 16, bytes = 16 + length, n = 0;
	unsigned char *p;
	if( !t->dropped_used ) return;
	p = t->cur;
	if( p == NULL || (size_t)(t->end - p) <= bytes ) p = next_chunk(t,bytes,wait);
	if( p != NULL ) {
		((unsigned long long*)p)[0] = head(HL_PROF_EVENT);
		((unsigned long long*)p)[1] = (unsigned long long)PROFILE_EVENT_DROPPED_CALLS | ((unsigned long long)length << 32);
		for(int i=0;i<DROPPED_SLOTS;i++) {
			prof_dropped *d = t->dropped + i;
			if( !d->key ) continue;
			((unsigned long long*)(p + 16))[n * 2] = d->key;
			((unsigned long long*)(p + 16))[n * 2 + 1] = d->count;
			n++;
		}
		COMMIT(t,p,bytes);
	}
	memset(t->dropped,0,sizeof(t->dropped));
	t->dropped_used = 0;
}

static void count_dropped( prof_thread *t, unsigned long long key ) {
	unsigned int slot = (unsigned int)((key * 0x9E3779B97F4A7C15ULL) >> 56);
	prof_dropped *free_slot = NULL;
	for(int probe=0;probe<DROPPED_PROBES;probe++) {
		prof_dropped *d = t->dropped + ((slot + probe) & (DROPPED_SLOTS - 1));
		if( d->key == key ) {
			if( ++d->count == 0xFFFFFFFFu ) write_dropped(t,no_wait_depth == 0);
			return;
		}
		if( d->key == 0 ) { free_slot = d; break; }
	}
	if( free_slot == NULL ) {
		write_dropped(t,no_wait_depth == 0);
		free_slot = t->dropped + slot;
	}
	free_slot->key = key;
	free_slot->count = 1;
	t->dropped_used++;
}

/* Publishes what the thread holds back and writes its dropped-call counts, once it no longer records. Never waits: it runs
   with the registry locked, which the consumer needs to free a chunk. */
static void release_thread( prof_thread *t ) {
	write_dropped(t,false);
	if( t->held ) {
		t->held = NULL;
		STORE_RELEASE_PTR(&t->pos,t->cur);
	}
}

/* ---- writers ---------------------------------------------------------------------------------------------------- */

/* An ENTER record. With a minimum call duration it is held back, unless keep: a call that may block keeps it, and
   publishes the run held before it, so a thread waiting there shows its open calls while it waits rather than when it
   next records. */
static FORCE_INLINE void write_enter( unsigned long long key, bool keep ) {
	prof_thread *t;
	unsigned char *p;
	if( !hl_prof_on || no_wait_depth || (t = writer_begin()) == NULL ) return;
	if( (p = reserve(t,16)) != NULL ) {
		((unsigned long long*)p)[0] = head(HL_PROF_ENTER);
		((unsigned long long*)p)[1] = key;
		t->depth++;
		if( min_call_ticks && !keep ) {
			/* Held back: if the call turns out short, its exit takes this record back. */
			if( t->held == NULL ) {
				t->held = p;
				t->held_recording = recording_changes;
			}
			t->cur = p + 16;
		} else
			COMMIT(t,p,16);
	}
	writer_end(t);
}

HL_PRIM void hl_prof_enter( unsigned long long key ) {
	write_enter(key,false);
}

HL_PRIM void hl_prof_exit( void ) {
	prof_thread *t;
	unsigned char *p;
	unsigned long long now;
	if( !hl_prof_on || no_wait_depth || (t = writer_begin()) == NULL ) return;
	now = now_ticks();
	/* With a run held, the innermost open call's ENTER is its last record. A short call is dropped by taking it back. */
	if( t->held != NULL && t->held_recording == recording_changes ) {
		unsigned long long *enter = (unsigned long long*)(t->cur - 16);
		if( (((now - base_ticks) & HL_PROF_TICK_MASK) - (enter[0] & HL_PROF_TICK_MASK)) < min_call_ticks ) {
			unsigned long long key = enter[1];
			t->cur -= 16;
			if( t->cur == t->held ) t->held = NULL;
			t->depth--;
			count_dropped(t,key);
			writer_end(t);
			return;
		}
	}
	if( (p = reserve(t,8)) != NULL ) {
		((unsigned long long*)p)[0] = ((unsigned long long)HL_PROF_EXIT << 56) | ((now - base_ticks) & HL_PROF_TICK_MASK);
		t->depth--;
		COMMIT(t,p,8);
	}
	writer_end(t);
}

/* ---- native call keys ----------------------------------------------------------------------------------------------
   The first time a session sees a native key it is queued, for the consumer to name (hl_profile_name_native_keys). */

#define NATIVE_KEYS (1 << 16)
#define NATIVE_PROBES 32
static volatile unsigned long long native_keys[NATIVE_KEYS];
static volatile unsigned long long native_queue[NATIVE_KEYS];
static volatile long long native_queue_head;
static long long native_queue_tail;

static void native_key_seen( unsigned long long key ) {
	unsigned int slot = (unsigned int)((key * 0x9E3779B97F4A7C15ULL) >> 48);
	for(int probe=0;probe<NATIVE_PROBES;probe++) {
		volatile unsigned long long *entry = &native_keys[(slot + probe) & (NATIVE_KEYS - 1)];
		unsigned long long current = *entry;
		if( current == key ) return;
		if( current == 0 ) {
			if( CAS64(entry,0ULL,key) ) {
				long long index = (long long)FETCH_ADD64(&native_queue_head,1);
				/* A full queue loses the key's name, not the call: the consumer is far behind. */
				if( index - native_queue_tail < NATIVE_KEYS ) native_queue[index & (NATIVE_KEYS - 1)] = key;
				return;
			}
			if( *entry == key ) return;
		}
	}
	/* The set is full around this slot: the key stays unnamed. */
}

HL_PRIM void hl_prof_enter_native( unsigned long long key ) {
	if( !hl_prof_on ) return;
	native_key_seen(key);
	write_enter(key,false);
}

HL_PRIM void hl_prof_enter_blocking( unsigned long long key ) {
	if( !hl_prof_on ) return;
	native_key_seen(key);
	write_enter(key,true);
}

HL_PRIM int hl_prof_native_keys_take( unsigned long long *keys, int max ) {
	int count = 0;
	while( count < max && native_queue_tail < native_queue_head ) {
		volatile unsigned long long *entry = &native_queue[native_queue_tail & (NATIVE_KEYS - 1)];
		unsigned long long key = *entry;
		/* Claimed but not stored yet. */
		if( key == 0 ) break;
		*entry = 0;
		native_queue_tail++;
		keys[count++] = key;
	}
	return count;
}

HL_PRIM void hl_prof_native_keys_reset( void ) {
	memset((void*)native_keys,0,sizeof(native_keys));
	memset((void*)native_queue,0,sizeof(native_queue));
	native_queue_head = native_queue_tail = 0;
}

HL_PRIM int hl_prof_depth( void ) {
	prof_thread *t = prof_current;
	return t ? t->depth : 0;
}

HL_PRIM void hl_prof_unwind( int depth ) {
	prof_thread *t = prof_current;
	unsigned char *p;
	int skipped;
	if( t == NULL || t->depth <= depth ) return;
	skipped = t->depth - depth;
	t->depth = depth;
	if( !hl_prof_on || (t = writer_begin()) == NULL ) return;
	if( (p = reserve(t,16)) != NULL ) {
		((unsigned long long*)p)[0] = head(HL_PROF_UNWIND);
		((unsigned long long*)p)[1] = (unsigned long long)skipped;
		COMMIT(t,p,16);
	}
	writer_end(t);
}

/* Probes the compiler inserts into instrumented Haxe functions. The key is the probe's return address: it lies in the
   calling function's code, which the symbol metadata names, and each live revision has code of its own. */
#if defined(_MSC_VER)
#	define PROF_RETURN_ADDRESS() _ReturnAddress()
#else
#	define PROF_RETURN_ADDRESS() __builtin_return_address(0)
#endif

HL_PRIM void hl_prof_call_enter( void ) {
	if( hl_prof_on ) hl_prof_enter((unsigned long long)(uintptr_t)PROF_RETURN_ADDRESS());
}

HL_PRIM void hl_prof_call_exit( void ) {
	if( hl_prof_on ) hl_prof_exit();
}

HL_PRIM int hl_prof_call_depth( void ) {
	return hl_prof_depth();
}

HL_PRIM void hl_prof_call_unwind( int depth ) {
	hl_prof_unwind(depth);
}

DEFINE_PRIM(_VOID, prof_call_enter, _NO_ARG);
DEFINE_PRIM(_VOID, prof_call_exit, _NO_ARG);
DEFINE_PRIM(_I32, prof_call_depth, _NO_ARG);
DEFINE_PRIM(_VOID, prof_call_unwind, _I32);

#define PAD8(n) (((n) + 7u) & ~7u)
#define MAX_NAME_UNITS 1024

/* Out of line, so the callers' check of hl_prof_on stays a load and a branch with recording off. */
static NO_INLINE void write_named( int kind, const void *name, int units, int encoding, const double *value ) {
	prof_thread *t;
	unsigned char *p;
	unsigned int size, words, bytes;
	if( units < 0 ) units = 0;
	if( units > MAX_NAME_UNITS ) units = MAX_NAME_UNITS;
	size = (unsigned int)units * (encoding == HL_PROF_UTF16 ? 2u : 1u);
	words = value ? 3 : 2;
	bytes = words * 8 + PAD8(size);
	if( (t = writer_begin()) == NULL ) return;
	if( (p = reserve(t,bytes)) != NULL ) {
		((unsigned long long*)p)[0] = head(kind);
		if( value ) memcpy(p + 8,value,8);
		((unsigned long long*)p)[words - 1] = (unsigned long long)(unsigned int)units | ((unsigned long long)(unsigned int)encoding << 32);
		if( size ) memcpy(p + words * 8,name,size);
		COMMIT(t,p,bytes);
	}
	writer_end(t);
}

HL_PRIM void hl_prof_span_begin( const void *name, int units, int encoding ) {
	if( !hl_prof_on ) return;
	write_named(HL_PROF_SPAN_BEGIN,name,units,encoding,NULL);
}

HL_PRIM void hl_prof_span_end( void ) {
	prof_thread *t;
	unsigned char *p;
	if( !hl_prof_on || (t = writer_begin()) == NULL ) return;
	if( (p = reserve(t,8)) != NULL ) {
		((unsigned long long*)p)[0] = head(HL_PROF_SPAN_END);
		COMMIT(t,p,8);
	}
	writer_end(t);
}

HL_PRIM void hl_prof_frame( int kind, unsigned int frame_set ) {
	prof_thread *t;
	unsigned char *p;
	if( !hl_prof_on || (t = writer_begin()) == NULL ) return;
	if( (p = reserve(t,16)) != NULL ) {
		((unsigned long long*)p)[0] = head(kind ? HL_PROF_FRAME_IDLE : HL_PROF_FRAME_MARK);
		((unsigned long long*)p)[1] = frame_set;
		COMMIT(t,p,16);
		/* A frame's dropped calls are counted within it. */
		write_dropped(t,no_wait_depth == 0);
	}
	writer_end(t);
}

HL_PRIM void hl_prof_counter( const void *name, int units, int encoding, double value ) {
	if( !hl_prof_on ) return;
	write_named(HL_PROF_COUNTER,name,units,encoding,&value);
}

HL_PRIM void hl_prof_event( unsigned int id, const void *payload, unsigned int length ) {
	prof_thread *t;
	unsigned char *p;
	unsigned int bytes;
	if( !hl_prof_on || length > HL_PROF_CHUNK_SIZE - 64 ) return;
	bytes = 16 + PAD8(length);
	if( (t = writer_begin()) == NULL ) return;
	if( (p = reserve(t,bytes)) != NULL ) {
		((unsigned long long*)p)[0] = head(HL_PROF_EVENT);
		((unsigned long long*)p)[1] = (unsigned long long)id | ((unsigned long long)length << 32);
		if( length ) memcpy(p + 16,payload,length);
		COMMIT(t,p,bytes);
	}
	writer_end(t);
}

HL_PRIM void hl_prof_sample( unsigned int tid, int flags, void **frames, int count, unsigned long long ticks ) {
	prof_thread *t;
	unsigned char *p;
	unsigned int bytes;
	if( !hl_prof_on || count < 0 ) return;
	if( count > 0xFFFF ) count = 0xFFFF;
	bytes = 16 + (unsigned int)count * 8;
	if( bytes > HL_PROF_CHUNK_SIZE - 64 || (t = writer_begin()) == NULL ) return;
	if( (p = reserve(t,bytes)) != NULL ) {
		((unsigned long long*)p)[0] = ((unsigned long long)HL_PROF_SAMPLE << 56) | ((ticks - base_ticks) & HL_PROF_TICK_MASK);
		((unsigned long long*)p)[1] = (unsigned long long)tid | ((unsigned long long)(unsigned int)count << 32) | ((unsigned long long)(flags & 0xFF) << 48);
		for(int i=0;i<count;i++) ((unsigned long long*)p)[2 + i] = (unsigned long long)(uintptr_t)frames[i];
		COMMIT(t,p,bytes);
	}
	writer_end(t);
}

/* ---- session ---------------------------------------------------------------------------------------------------- */

/* A session is open from hl_prof_start to hl_prof_stop; it records while hl_prof_on is set, which pausing clears. */
static volatile int session_open;
static volatile long recording_toggle;

HL_PRIM void hl_prof_set_min_call_ns( unsigned int ns ) {
	min_call_ns = ns;
}

HL_PRIM void hl_prof_no_wait( bool on ) {
	no_wait_depth += on ? 1 : -1;
}

HL_PRIM bool hl_prof_may_wait( void ) {
	return no_wait_depth == 0;
}

/* One pause, resume or stop at a time: so the RECORDING events alternate, and a resume cannot turn recording back on
   after a stop. */
static void toggle_lock( void ) {
#ifdef _MSC_VER
	while( _InterlockedCompareExchange(&recording_toggle,1,0) != 0 ) yield_thread();
#else
	while( !__sync_bool_compare_and_swap(&recording_toggle,0,1) ) yield_thread();
#endif
}

static void toggle_unlock( void ) {
	STORE_RELEASE_INT(&recording_toggle,0);
}

#ifndef HL_WIN
/* The child of a fork has only the forking thread: the consumer that drains the pool and the threads that held records
   or the registry are gone. It cannot record, as a full pool would never be freed and its writers would wait for it
   forever, so it stops recording and forgets the session. The threads' states stay as they are: a session the child
   starts later begins a new generation, and they are reset by it. */
static void prof_fork_child( void ) {
	pthread_mutex_init(&registry_lock,NULL);
	recording_toggle = 0;
	session_open = 0;
	hl_prof_on = 0;
}

static void prof_fork_register( void ) {
	static int registered;
	if( registered ) return;
	registered = 1;
	pthread_atfork(NULL,NULL,prof_fork_child);
}
#else
static void prof_fork_register( void ) {}
#endif

/* Startup phases: the runtime's work before the program's entry point, which a session started then replays as one
   PROFILE_EVENT_STARTUP event. Open until the entry point closes them; the first session started meanwhile takes them
   and begins its clock at the first phase. */
#define STARTUP_PHASES 8
typedef struct { const char *name; unsigned long long ticks; } startup_phase;
static startup_phase startup_phases[STARTUP_PHASES];
static int startup_count;
static bool startup_closed;
static unsigned int startup_tid;

HL_PRIM void hl_prof_startup_phase( const char *name ) {
	REGISTRY_LOCK();
	if( name == NULL ) startup_closed = true;
	else if( !startup_closed && startup_count < STARTUP_PHASES ) {
		if( startup_count == 0 ) {
			clock_init();
			startup_tid = (unsigned int)hl_thread_id();
		}
		startup_phases[startup_count].name = name;
		startup_phases[startup_count].ticks = now_ticks();
		startup_count++;
	}
	REGISTRY_UNLOCK();
}

/* Writes the startup phases, each ending where the next begins and the last where the session started. */
static void write_startup( unsigned long long started ) {
	unsigned char payload[8 + STARTUP_PHASES * (24 + 64)];
	unsigned int length = 8;
	for(int i=0;i<startup_count;i++) {
		unsigned long long begin = startup_phases[i].ticks - base_ticks;
		unsigned long long end = (i + 1 < startup_count ? startup_phases[i + 1].ticks : started) - base_ticks;
		unsigned int n = (unsigned int)strlen(startup_phases[i].name);
		if( n > 64 ) n = 64;
		memcpy(payload + length,&begin,8);
		memcpy(payload + length + 8,&end,8);
		memcpy(payload + length + 16,&n,4);
		memset(payload + length + 20,0,4);
		memcpy(payload + length + 24,startup_phases[i].name,n);
		length += 24 + ((n + 7) & ~7u);
	}
	memcpy(payload,&startup_tid,4);
	memcpy(payload + 4,&startup_count,4);
	hl_prof_event(PROFILE_EVENT_STARTUP,payload,length);
}

/* A process-wide barrier: once it returns, every thread of the process has passed a full fence, so a writer's mark before
   it is seen and its check of hl_prof_on after it sees recording off. Windows always has one. Linux has one from 4.14 with
   membarrier, registered once; elsewhere, or when that fails, writers fence for themselves (writer_fence). */
#if defined(__linux__) && defined(SYS_membarrier)
#	define MEMBARRIER_CMD_PRIVATE_EXPEDITED_ (1 << 3)
#	define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_ (1 << 4)
static int membarrier_state; // 0 untried, 1 registered, -1 unavailable
#endif

static void process_barrier_init( void ) {
#if defined(__linux__) && defined(SYS_membarrier)
	if( membarrier_state == 0 )
		membarrier_state = syscall(SYS_membarrier,MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_,0) == 0 ? 1 : -1;
	writer_fence = membarrier_state < 0;
#elif !defined(HL_WIN)
	writer_fence = 1;
#endif
}

/* Linux registers a process with one thread at once, and one with more only after an RCU grace period, 10 to 20 ms: a
   program that may be profiled registers before it starts threads, so that its first session does not wait. */
HL_PRIM void hl_prof_prepare( void ) {
	process_barrier_init();
}

static void process_barrier( void ) {
#ifdef HL_WIN
	FlushProcessWriteBuffers();
#elif defined(__linux__) && defined(SYS_membarrier)
	if( membarrier_state > 0 ) syscall(SYS_membarrier,MEMBARRIER_CMD_PRIVATE_EXPEDITED_,0);
#endif
}

HL_PRIM bool hl_prof_start( unsigned int pool_mib ) {
	bool startup;
	unsigned long long started = 0;
	if( session_open ) return false;
	clock_init();
	process_barrier_init();
	prof_fork_register();
	min_call_ticks = 0;
	if( min_call_ns ) {
		min_call_ticks = (unsigned long long)((double)min_call_ns * (double)nominal_hz / 1e9);
		if( min_call_ticks == 0 ) min_call_ticks = 1;
	}
	if( pool_mib == 0 ) pool_mib = 64;
	if( !pool_allocate(pool_mib) ) return false;
	REGISTRY_LOCK();
	pool_reset();
	session_id++;
	stall_count = 0;
	stall_ticks = 0;
	drained_bytes = 0;
	lost_records = 0;
	base_ticks = now_ticks();
	startup = !startup_closed && startup_count > 0;
	if( startup ) {
		startup_closed = true;
		started = base_ticks;
		base_ticks = startup_phases[0].ticks;
	}
	REGISTRY_UNLOCK();
	session_open = 1;
	STORE_RELEASE_INT(&hl_prof_on,1);
	if( startup ) write_startup(started);
	return true;
}

HL_PRIM bool hl_prof_set_recording( bool on ) {
	unsigned char payload[4] = { 0, 0, 0, 0 };
	bool ok = true;
	toggle_lock();
	if( !session_open ) ok = false;
	else if( on != (hl_prof_on != 0) ) {
		if( !on ) {
			hl_prof_event(PROFILE_EVENT_RECORDING,payload,4);
			STORE_RELEASE_INT(&hl_prof_on,0);
		} else {
			payload[0] = 1;
			/* A full fence, so the check below cannot read the session open while this store waits behind it: a stop
			   closing the session meanwhile then turns recording off after it. */
			EXCHANGE_INT(&hl_prof_on,1);
			/* A stop closed the session meanwhile: it may have turned recording off already. */
			if( !LOAD_ACQUIRE_INT(&session_open) ) {
				STORE_RELEASE_INT(&hl_prof_on,0);
				toggle_unlock();
				return false;
			}
			hl_prof_event(PROFILE_EVENT_RECORDING,payload,4);
		}
		recording_changes++;
	}
	toggle_unlock();
	return ok;
}

HL_PRIM int hl_prof_recording_changes( void ) {
	return recording_changes;
}

HL_PRIM bool hl_prof_session_open( void ) {
	return session_open != 0;
}

/* haxeon.ProfileRecording: starts or pauses recording from the program. Returns false when no session is open. */
HL_PRIM bool hl_prof_recording_set( bool on ) {
	return hl_prof_set_recording(on);
}

HL_PRIM bool hl_prof_recording_get( void ) {
	return hl_prof_on != 0;
}

DEFINE_PRIM(_BOOL, prof_recording_set, _BOOL);
DEFINE_PRIM(_BOOL, prof_recording_get, _NO_ARG);

/* Waits until no thread of the session is writing a record. The registry stays unlocked while it waits, as a writer may
   need it, and the thread blocks for the GC: a writer leaving a stall waits for a collection to end. */
static void wait_writers( void ) {
	prof_thread *t;
	bool busy;
	hl_blocking(true);
	do {
		busy = false;
		REGISTRY_LOCK();
		for(t=threads;t;t=t->next)
			if( t->session == session_id && !t->exited && LOAD_ACQUIRE_INT(&t->writing) ) {
				busy = true;
				break;
			}
		REGISTRY_UNLOCK();
		if( busy ) yield_thread();
	} while( busy );
	hl_blocking(false);
}

HL_PRIM void hl_prof_stop( void ) {
	prof_thread *t;
	if( !session_open ) return;
	/* Closed and off before taking the toggle: a pause or resume holding it may be waiting for a chunk, and gives up once
	   recording is off. A resume that had already passed its check turns recording off again after seeing the session
	   closed. */
	STORE_RELEASE_INT(&session_open,0);
	STORE_RELEASE_INT(&hl_prof_on,0);
	toggle_lock();
	STORE_RELEASE_INT(&hl_prof_on,0);
	/* A producer that saw recording on may still be writing its record: after the barrier, every writer either sees
	   recording off or shows its mark (writer_begin), so waiting for the marks waits for every record in flight. */
	process_barrier();
	wait_writers();
	/* The producers no longer write: publish what they hold back, for the final drain. */
	REGISTRY_LOCK();
	for(t=threads;t;t=t->next)
		if( t->session == session_id && !t->exited ) release_thread(t);
	REGISTRY_UNLOCK();
	toggle_unlock();
}

/* Hands a thread's new records to fn. Consumer only, with the registry locked. */
static unsigned long long drain_thread( prof_thread *t, hl_prof_segment_fn fn, void *context ) {
	unsigned long long total = 0;
	if( t->session != session_id ) return 0;
	if( t->read_chunk < 0 ) {
		int first = LOAD_ACQUIRE_INT(&t->first_chunk);
		if( first < 0 ) return 0;
		t->read_chunk = first;
		t->read_offset = 0;
	}
	while( true ) {
		unsigned char *base = chunk_data(t->read_chunk);
		unsigned char *pos = (unsigned char*)LOAD_ACQUIRE_PTR(&t->pos);
		if( pos >= base && pos < base + HL_PROF_CHUNK_SIZE ) {
			unsigned int end = (unsigned int)(pos - base);
			if( end > t->read_offset ) {
				fn(context,t->tid,base + t->read_offset,end - t->read_offset);
				total += end - t->read_offset;
				t->read_offset = end;
			}
			return total;
		}
		/* The producer has moved on: this chunk is finished. */
		prof_chunk *c = chunks + t->read_chunk;
		if( !LOAD_ACQUIRE_INT(&c->finished) ) return total;
		if( c->size > t->read_offset ) {
			fn(context,t->tid,base + t->read_offset,c->size - t->read_offset);
			total += c->size - t->read_offset;
		}
		{
			int next = c->next;
			pool_push(t->read_chunk);
			t->read_chunk = next;
			t->read_offset = 0;
		}
	}
}

HL_PRIM unsigned long long hl_prof_drain( hl_prof_segment_fn fn, void *context ) {
	unsigned long long total = 0;
	prof_thread *t, **link;
	REGISTRY_LOCK();
	link = &threads;
	while( (t = *link) != NULL ) {
		total += drain_thread(t,fn,context);
		if( LOAD_ACQUIRE_INT(&t->exited) ) {
			/* Its last records were drained above: return its chunk and forget it. */
			if( t->session == session_id && t->chunk >= 0 ) pool_push(t->chunk);
			*link = t->next;
			free(t);
			continue;
		}
		link = &t->next;
	}
	drained_bytes += total;
	REGISTRY_UNLOCK();
	return total;
}

HL_PRIM void hl_prof_get_stats( hl_prof_stats *stats ) {
	stats->chunk_count = chunk_count;
	stats->chunks_in_use = chunk_count - (int)chunks_free;
	stats->stalls = stall_count;
	stats->stall_ticks = stall_ticks;
	stats->drained_bytes = drained_bytes;
	stats->lost_records = lost_records;
}

HL_PRIM int hl_prof_thread_ids( unsigned int *tids, int max ) {
	prof_thread *t;
	int count = 0;
	REGISTRY_LOCK();
	for(t=threads;t && count < max;t=t->next)
		if( t->session == session_id && !t->exited ) tids[count++] = t->tid;
	REGISTRY_UNLOCK();
	return count;
}

HL_PRIM void hl_prof_thread_exit( void ) {
	prof_thread *t = prof_current;
	if( t == NULL ) return;
	UNWATCH_EXIT();
	thread_exited(t);
}

static void thread_exited( prof_thread *t ) {
	prof_current = NULL;
	REGISTRY_LOCK();
	if( t->session == session_id && t->chunk >= 0 ) {
		/* The consumer drains what is left, then frees it: also while paused, and after a stop until the final drain. */
		release_thread(t);
		STORE_RELEASE_INT(&t->exited,1);
	} else {
		prof_thread **link = &threads;
		while( *link && *link != t ) link = &(*link)->next;
		if( *link ) *link = t->next;
		free(t);
	}
	REGISTRY_UNLOCK();
}
