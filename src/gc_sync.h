/*
 * Copyright (C)2015-2026 Haxe Foundation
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
#ifndef GC_SYNC_H
#define GC_SYNC_H

/*
 * Lightweight OS-native mutex/condvar primitives and worker-thread bootstrap
 * for GC internals (parallel marker, background sweeper, concurrent marker).
 *
 * GC internals cannot use GC-allocated hl_mutex/hl_condition objects. Keeping
 * the Win32/POSIX/single-thread wrappers in one header removes duplicated
 * platform branches across gc.c and gc_concurrent.c and guarantees every GC
 * worker opts out of profiler pool waits before emitting thread-name events.
 */

#ifdef HL_THREADS

#ifdef HL_WIN
typedef CRITICAL_SECTION gc_mutex_t;
typedef CONDITION_VARIABLE gc_cond_t;
typedef ULONGLONG gc_deadline_t;
#define GC_MUTEX_INIT {0}
#define GC_COND_INIT {0}
static inline void gc_mutex_init( gc_mutex_t *m ) { InitializeCriticalSection(m); }
static inline void gc_cond_init( gc_cond_t *c ) { InitializeConditionVariable(c); }
static inline void gc_mutex_lock( gc_mutex_t *m ) { EnterCriticalSection(m); }
static inline void gc_mutex_unlock( gc_mutex_t *m ) { LeaveCriticalSection(m); }
static inline void gc_cond_wait( gc_cond_t *c, gc_mutex_t *m ) { SleepConditionVariableCS(c, m, INFINITE); }
static inline void gc_cond_signal( gc_cond_t *c ) { WakeConditionVariable(c); }
static inline void gc_cond_broadcast( gc_cond_t *c ) { WakeAllConditionVariable(c); }
static inline bool gc_cond_timedwait_ms( gc_cond_t *c, gc_mutex_t *m, unsigned int ms ) {
	return !SleepConditionVariableCS(c, m, (DWORD)ms) && GetLastError() == ERROR_TIMEOUT;
}
static inline gc_deadline_t gc_deadline_after_sec( double sec ) {
	return GetTickCount64() + (ULONGLONG)(sec * 1000.0);
}
static inline bool gc_cond_timedwait_until( gc_cond_t *c, gc_mutex_t *m, gc_deadline_t deadline ) {
	ULONGLONG now = GetTickCount64();
	if( now >= deadline ) return true;
	return !SleepConditionVariableCS(c, m, (DWORD)(deadline - now)) && GetLastError() == ERROR_TIMEOUT;
}
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
typedef pthread_mutex_t gc_mutex_t;
typedef pthread_cond_t gc_cond_t;
typedef struct timespec gc_deadline_t;
#define GC_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
#define GC_COND_INIT PTHREAD_COND_INITIALIZER
static inline void gc_mutex_init( gc_mutex_t *m ) { (void)m; }
static inline void gc_cond_init( gc_cond_t *c ) { (void)c; }
static inline void gc_mutex_lock( gc_mutex_t *m ) { pthread_mutex_lock(m); }
static inline void gc_mutex_unlock( gc_mutex_t *m ) { pthread_mutex_unlock(m); }
static inline void gc_cond_wait( gc_cond_t *c, gc_mutex_t *m ) { pthread_cond_wait(c, m); }
static inline void gc_cond_signal( gc_cond_t *c ) { pthread_cond_signal(c); }
static inline void gc_cond_broadcast( gc_cond_t *c ) { pthread_cond_broadcast(c); }
static inline bool gc_cond_timedwait_ms( gc_cond_t *c, gc_mutex_t *m, unsigned int ms ) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += (time_t)(ms / 1000u);
	ts.tv_nsec += (long)((ms % 1000u) * 1000000u);
	if( ts.tv_nsec >= 1000000000L ) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
	return pthread_cond_timedwait(c, m, &ts) == ETIMEDOUT;
}
static inline gc_deadline_t gc_deadline_after_sec( double sec ) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	time_t secs = (time_t)sec;
	long nsecs = (long)((sec - (double)secs) * 1e9);
	ts.tv_sec += secs;
	ts.tv_nsec += nsecs;
	if( ts.tv_nsec >= 1000000000L ) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
	return ts;
}
static inline bool gc_cond_timedwait_until( gc_cond_t *c, gc_mutex_t *m, gc_deadline_t deadline ) {
	return pthread_cond_timedwait(c, m, &deadline) == ETIMEDOUT;
}
#endif

/*
 * Must be called at entry of every GC worker thread before any profiler/event
 * call: lazily-spawned workers can start while the collector holds the GC lock
 * and the profiler consumer is waiting on that lock, so hl_prof_no_wait(true)
 * must precede hl_thread_set_name().
 */
static inline void hl_gc_worker_thread_init( const char *name ) {
	hl_prof_no_wait(true);
	hl_thread_set_name(hl_thread_current(), name);
}

#else

typedef struct { int unused; } gc_mutex_t;
typedef struct { int unused; } gc_cond_t;
typedef int gc_deadline_t;
#define GC_MUTEX_INIT {0}
#define GC_COND_INIT {0}
static inline void gc_mutex_init( gc_mutex_t *m ) { (void)m; }
static inline void gc_cond_init( gc_cond_t *c ) { (void)c; }
static inline void gc_mutex_lock( gc_mutex_t *m ) { (void)m; }
static inline void gc_mutex_unlock( gc_mutex_t *m ) { (void)m; }
static inline void gc_cond_wait( gc_cond_t *c, gc_mutex_t *m ) { (void)c; (void)m; }
static inline void gc_cond_signal( gc_cond_t *c ) { (void)c; }
static inline void gc_cond_broadcast( gc_cond_t *c ) { (void)c; }
static inline bool gc_cond_timedwait_ms( gc_cond_t *c, gc_mutex_t *m, unsigned int ms ) {
	(void)c; (void)m; (void)ms;
	return false;
}
static inline gc_deadline_t gc_deadline_after_sec( double sec ) { (void)sec; return 0; }
static inline bool gc_cond_timedwait_until( gc_cond_t *c, gc_mutex_t *m, gc_deadline_t deadline ) {
	(void)c; (void)m; (void)deadline;
	return false;
}
static inline void hl_gc_worker_thread_init( const char *name ) { (void)name; }

#endif /* HL_THREADS */

#endif /* GC_SYNC_H */
