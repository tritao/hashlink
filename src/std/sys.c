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
#define HL_GC_WRITE_FAMILY "std/sys"
#include <hl.h>
#include "../hlprof.h"

#ifdef HL_CONSOLE
#	include <posix/posix.h>
#endif
#if !defined(HL_CONSOLE) || defined(HL_WIN_DESKTOP)
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <locale.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>

#if defined(HL_WIN)
#	undef _GUID
#	include <windows.h>
#	include <direct.h>
#	include <conio.h>
#	include <fcntl.h>
#	include <io.h>
#	include <psapi.h>
#	define getenv _wgetenv
#	define putenv _wputenv
#	define getcwd(buf,size) (void*)(int_val)GetCurrentDirectoryW(size,buf)
#	define chdir	!SetCurrentDirectoryW
#	define system	_wsystem
#	ifdef __MINGW32__
// msvcrt.dll, which MinGW links, has no _wstat32; the fields read here fit in either layout.
typedef struct _stat64 pstat;
#	define stat		_wstat64
#	else
typedef struct _stat32 pstat;
#	define stat		_wstat32
#	endif
#	define unlink	_wunlink
#	define rename	_wrename
#	define mkdir(path,mode)	_wmkdir(path)
#	define rmdir	_wrmdir
#else
#	include <errno.h>
#	include <unistd.h>
#	include <limits.h>
#	include <sys/time.h>
#	include <dirent.h>
#	include <termios.h>
#	include <sys/times.h>
#	include <sys/wait.h>
#	include <locale.h>
typedef struct stat pstat;
#endif

#endif

#ifdef HL_MAC
#	include <sys/syslimits.h>
#	include <limits.h>
#	include <mach/mach.h>
#	include <mach-o/dyld.h>
#endif

#ifdef HL_ANDROID
#	include <android/log.h>
#	include <pthread.h>
#	ifndef HL_ANDROID_LOG_TAG
#		define HL_ANDROID_LOG_TAG "HashLink"
#	endif
#endif

#ifndef CLK_TCK
#	define CLK_TCK	100
#endif

HL_PRIM hl_setup_t hl_setup = { 0 };

static pchar *pstrdup( const pchar *s, int len ) {
	pchar *ret;
	if( len < 0 ) len = (int)pstrlen(s);
	ret = (pchar*)hl_copy_bytes((vbyte*)s,sizeof(pchar)*(len+1));;
	ret[len] = 0;
	return ret;
}

HL_PRIM bool hl_sys_utf8_path() {
#ifdef HL_UTF8PATH
	return true;
#else
	return false;
#endif
}

HL_PRIM vbyte *hl_sys_string() {
#if defined(HL_CONSOLE)
	return (vbyte*)sys_platform_name();
#elif defined(HL_WIN) || defined(HL_CYGWIN) || defined(HL_MINGW)
	return (vbyte*)USTR("Windows");
#elif defined(HL_BSD)
	return (vbyte*)USTR("BSD");
#elif defined(HL_MAC)
	return (vbyte*)USTR("Mac");
#elif defined(HL_IOS)
	return (vbyte*)USTR("iOS");
#elif defined(HL_TVOS)
	return (vbyte*)USTR("tvOS");
#elif defined(HL_ANDROID)
	return (vbyte*)USTR("Android");
#elif defined(HL_GNUKBSD)
	return (vbyte*)USTR("GNU/kFreeBSD");
#elif defined(HL_LINUX)
	return (vbyte*)USTR("Linux");
#elif defined(HL_EMSCRIPTEN)
	return (vbyte*)USTR("Emscripten");
#else
#error Unknown system string
#endif
}

HL_PRIM vbyte *hl_sys_locale() {
#if defined(HL_WIN_DESKTOP)
	wchar_t loc[LOCALE_NAME_MAX_LENGTH];
	int len = GetSystemDefaultLocaleName(loc,LOCALE_NAME_MAX_LENGTH);
	return len == 0 ? NULL : hl_copy_bytes((vbyte*)loc,(len+1)*2);
#elif defined(HL_CONSOLE)
	return (vbyte*)sys_get_user_lang();
#else
	return (vbyte*)getenv("LANG");
#endif
}

#define PR_WIN_UTF8 1
#define PR_AUTO_FLUSH 2
static int print_flags = -1;

static void init_print_flags() {
	if( print_flags >= 0 ) return;
#if defined(HL_CONSOLE)
	print_flags = PR_AUTO_FLUSH;
#else
#ifdef HL_WIN
	const pchar *override = getenv(L"HL_STDOUT_FLUSH");
	int terminal = _isatty(_fileno(stdout));
#else
	const pchar *override = getenv("HL_STDOUT_FLUSH");
	int terminal = isatty(fileno(stdout));
#endif
	// Leave stdio's terminal line buffering and redirected full buffering intact.
	print_flags = terminal || (override && override[0] == '1' && override[1] == 0) ? PR_AUTO_FLUSH : 0;
#endif
}

HL_PRIM int hl_sys_set_flags( int flags ) {
	return print_flags = flags;
}

#ifdef HL_ANDROID
static pthread_mutex_t android_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static char android_log_buf[3840];
static size_t android_log_len = 0;

static void android_log_flush_locked(void) {
	if( android_log_len == 0 ) return;
	if( android_log_buf[android_log_len - 1] == '\r' ) android_log_len--;
	android_log_buf[android_log_len] = '\0';
	__android_log_print(ANDROID_LOG_INFO, HL_ANDROID_LOG_TAG, "%s", android_log_buf);
	android_log_len = 0;
}

static void android_log_write_utf8(const char *s) {
	if( !s ) return;
	pthread_mutex_lock(&android_log_mutex);
	while( *s ) {
		char c = *s++;
		if( c == '\n' ) {
			android_log_flush_locked();
			continue;
		}
		if( android_log_len >= sizeof(android_log_buf) - 1 ) {
			android_log_flush_locked();
		}
		android_log_buf[android_log_len++] = c;
	}
	pthread_mutex_unlock(&android_log_mutex);
}
#endif

HL_PRIM void hl_sys_print( vbyte *msg ) {
	if( !msg ) return;
	init_print_flags();
#	ifdef HL_ANDROID
	char *utf8 = hl_to_utf8((const uchar*)msg);
	hl_blocking(true);
	android_log_write_utf8(utf8);
	hl_blocking(false);
#	else
	hl_blocking(true);
#	ifdef HL_WIN_DESKTOP
	if( print_flags & PR_WIN_UTF8 ) _setmode(_fileno(stdout),_O_U8TEXT);
#	endif
	uprintf(USTR("%s"),(uchar*)msg);
	if( print_flags & PR_AUTO_FLUSH ) fflush(stdout);
#	ifdef HL_WIN_DESKTOP
	if( print_flags & PR_WIN_UTF8 ) _setmode(_fileno(stdout),_O_TEXT);
#	endif
	hl_blocking(false);
#	endif
}

HL_PRIM void hl_sys_profile_event( int code, vbyte *data, int dataLen ) {
	if( hl_setup.profile_event ) hl_setup.profile_event(code, data, dataLen);
}

HL_PRIM bool hl_sys_profile_recording( void ) {
	// An embedder that installs profile_event without profile_recording keeps receiving every event.
	if( hl_setup.profile_recording == NULL ) return hl_setup.profile_event != NULL;
	return hl_setup.profile_recording();
}

/* Span names are recorded as the UTF-16 the program holds; readers convert them. */
HL_PRIM void hl_sys_profile_span( int code, uchar *name ) {
	if( !hl_prof_on ) return;
	if( code == 0x484C1001 )
		hl_prof_span_begin(name,name ? (int)ustrlen(name) : 0,HL_PROF_UTF16);
	else
		hl_prof_span_end();
}

/* A frame boundary (kind 0) or the start of idle time (kind 1) in frame set frame_set. */
HL_PRIM void hl_sys_profile_frame( int kind, int frame_set ) {
	hl_prof_frame(kind,(unsigned int)frame_set);
}

HL_PRIM void hl_sys_profile_counter( uchar *name, double value ) {
	if( !hl_prof_on ) return;
	hl_prof_counter(name,name ? (int)ustrlen(name) : 0,HL_PROF_UTF16,value);
}

HL_PRIM void hl_sys_exit( int code ) {
	fflush(stdout);
	if( hl_setup.before_exit ) hl_setup.before_exit();
	exit(code);
}

HL_PRIM void hl_sys_vtune_init() {
	if( hl_setup.vtune_init ) hl_setup.vtune_init();
}

HL_PRIM bool hl_sys_load_plugin( vbyte *file ) {
#	ifdef HL_UTF8PATH
	file = (vbyte*)hl_to_utf8((uchar*)file);
#	endif
	return hl_setup.load_plugin && hl_setup.load_plugin((pchar*)file);
}

HL_PRIM vdynamic *hl_sys_resolve_type( hl_type *t, hl_type *gt ) {
	if( hl_setup.resolve_type == NULL )
		return NULL;
	return hl_setup.resolve_type(t,gt);
}

#ifdef HL_DEBUG_REPRO
static double CURT = 0;
#endif

#ifdef HL_WIN
static LARGE_INTEGER qpcFrequency;
#endif

HL_PRIM double hl_sys_time() {
#ifdef HL_DEBUG_REPRO
	CURT += 0.001;
	return CURT;
#endif
#ifdef HL_WIN
	#define EPOCH_DIFF	(134774*24*60*60.0)
	static double time_diff = 0.;
	LARGE_INTEGER time;

	if( qpcFrequency.QuadPart == 0 )
		QueryPerformanceFrequency(&qpcFrequency);
	double freq = (double)qpcFrequency.QuadPart;
	QueryPerformanceCounter(&time);
	if( time_diff == 0 ) {
		FILETIME ft;
		LARGE_INTEGER start_time;
		GetSystemTimeAsFileTime(&ft);
		start_time.LowPart = ft.dwLowDateTime;
		start_time.HighPart = ft.dwHighDateTime;
		time_diff = (((double)start_time.QuadPart) / 10000000.0) - (((double)time.QuadPart) / freq) - EPOCH_DIFF;
	}
	return time_diff + ((double)time.QuadPart) / freq;
#else
	struct timeval tv;
	if( gettimeofday(&tv,NULL) != 0 )
		return 0.;
	return tv.tv_sec + ((double)tv.tv_usec) / 1000000.0;
#endif
}

HL_PRIM int64 hl_sys_timestamp_ms() {
#ifdef HL_WIN
	if( qpcFrequency.QuadPart == 0 )
		QueryPerformanceFrequency(&qpcFrequency);
	LARGE_INTEGER time;
	QueryPerformanceCounter(&time);

	return time.QuadPart * 1000LL / qpcFrequency.QuadPart;
#else
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts)) {
		return 0;
	}

	return ts.tv_sec * 1000 + (ts.tv_nsec / 1000000);
#endif
}

HL_PRIM vbyte *hl_sys_get_env( vbyte *v ) {
	// A copy: setting the variable again may free or reuse the string getenv returns (the Windows C runtime does),
	// and the caller keeps it as a String.
	pchar *value = getenv((pchar*)v);
	return value == NULL ? NULL : (vbyte*)pstrdup(value,-1);
}

HL_PRIM bool hl_sys_put_env( vbyte *e, vbyte *v ) {
#if defined(HL_WIN)
	hl_buffer *b = hl_alloc_buffer();
	hl_buffer_str(b,(uchar*)e);
	hl_buffer_char(b,'=');
	if( v ) hl_buffer_str(b,(uchar*)v);
	return putenv(hl_buffer_content(b,NULL)) == 0;
#else
	if( v == NULL ) return unsetenv((char*)e) == 0;
	return setenv((char*)e,(char*)v,1) == 0;
#endif
}

#ifdef HL_MAC
#	define environ (*_NSGetEnviron())
#endif

#ifdef HL_WIN_DESKTOP
#	undef environ
#	define environ _wenviron
#else
extern pchar **environ;
#endif

HL_PRIM varray *hl_sys_env() {
	varray *a;
	pchar **e = environ;
	pchar **arr;
	int count = 0;
#	ifdef HL_WIN_DESKTOP
	if( e == NULL ) {
		_wgetenv(L"");
		e = environ;
	}
#	endif
	while( *e ) {
		pchar *x = pstrchr(*e,'=');
		if( x == NULL ) {
			e++;
			continue;
		}
		count++;
		e++;
	}
	a = hl_alloc_array(&hlt_bytes,count*2);
	e = environ;
	arr = hl_aptr(a,pchar*);
	while( *e ) {
		pchar *x = pstrchr(*e,'=');
		if( x == NULL ) {
			e++;
			continue;
		}
		// each copy can collect, and the array be old by the store
		pchar *name = pstrdup(*e,(int)(x - *e));
		hl_gc_store_ref(arr++,name,&hlt_bytes);
		pchar *value = pstrdup(x+1,-1);
		hl_gc_store_ref(arr++,value,&hlt_bytes);
		e++;
	}
	return a;
}


HL_PRIM void hl_sys_sleep( double f ) {
	fflush(stdout);
	hl_blocking(true);
#if defined(HL_WIN)
	#if !defined(HL_CONSOLE)
	timeBeginPeriod(1);
	#endif
	Sleep((DWORD)(f * 1000));
	#if !defined(HL_CONSOLE)
	timeEndPeriod(1);
	#endif
#else
	struct timespec t;
	t.tv_sec = (int)f;
	t.tv_nsec = (int)((f - t.tv_sec) * 1e9);
	// A signal (such as the profiler's SIGPROF) interrupts the sleep; it resumes for the time that remained.
	while( nanosleep(&t,&t) != 0 && errno == EINTR ) {}
#endif
	hl_blocking(false);
}

HL_PRIM bool hl_sys_set_time_locale( vbyte *l ) {
#ifdef HL_POSIX
	locale_t lc, old;
	lc = newlocale(LC_TIME_MASK,(char*)l,NULL);
	if( lc == NULL ) return false;
	old = uselocale(lc);
	if( old == NULL ) {
		freelocale(lc);
		return false;
	}
	if( old != LC_GLOBAL_LOCALE )
		freelocale(old);
	return true;
#else
	return setlocale(LC_TIME,(char*)l) != NULL;
#endif
}


HL_PRIM vbyte *hl_sys_get_cwd() {
	pchar buf[256];
	int l;
	if( getcwd(buf,256) == NULL )
		return NULL;
	l = (int)pstrlen(buf);
	if( buf[l-1] != '/' && buf[l-1] != '\\' ) {
		buf[l] = '/';
		buf[l+1] = 0;
	}
	return (vbyte*)pstrdup(buf,-1);
}

HL_PRIM bool hl_sys_set_cwd( vbyte *dir ) {
	return chdir((pchar*)dir) == 0;
}

HL_PRIM bool hl_sys_is64() {
#ifdef HL_64
	return true;
#else
	return false;
#endif
}

HL_PRIM int hl_sys_command( vbyte *cmd ) {
	fflush(stdout);
#if defined(HL_WIN)
	int ret;
	hl_blocking(true);
	ret = system((pchar*)cmd);
	hl_blocking(false);
	return ret;
#else
	int status;
	hl_blocking(true);
#if defined(HL_IOS) || defined(HL_TVOS)
	status = 0;
	hl_error("hl_sys_command() not available on this platform");
#else
	status = system((pchar*)cmd);
#endif
	hl_blocking(false);
	return WEXITSTATUS(status) | (WTERMSIG(status) << 8);
#endif
}

HL_PRIM bool hl_sys_exists( vbyte *path ) {
	pstat st;
	return stat((pchar*)path,&st) == 0;
}

HL_PRIM bool hl_sys_delete( vbyte *path ) {
	return unlink((pchar*)path) == 0;
}

HL_PRIM bool hl_sys_rename( vbyte *path, vbyte *newname ) {
#if defined(HL_WIN)
	// The MSVC _wrename implementation refuses to replace an existing file.
	// Haxe's SettingsStore writes to a temporary file and renames it over the
	// current settings file, so use the Win32 replacement semantics here.
	return MoveFileExW((LPCWSTR)path, (LPCWSTR)newname, MOVEFILE_REPLACE_EXISTING) != 0;
#else
	return rename((pchar*)path,(pchar*)newname) == 0;
#endif
}

HL_PRIM varray *hl_sys_stat( vbyte *path ) {
	pstat s;
	varray *a;
	int *i;
	if( stat((pchar*)path,&s) != 0 )
		return NULL;
	a = hl_alloc_array(&hlt_i32,12);
	i = hl_aptr(a,int);
	*i++ = s.st_gid;
	*i++ = s.st_uid;
	*i++ = s.st_atime;
	*i++ = s.st_mtime;
	*i++ = s.st_ctime;
	*i++ = s.st_size;
	*i++ = s.st_dev;
	*i++ = s.st_ino;
	*i++ = s.st_nlink;
	*i++ = s.st_rdev;
	*i++ = s.st_mode;
	return a;
}

HL_PRIM bool hl_sys_is_dir( vbyte *path ) {
	pstat s;
	if( stat((pchar*)path,&s) != 0 )
		return false;
	return (s.st_mode & S_IFDIR) != 0;
}

HL_PRIM bool hl_sys_create_dir( vbyte *path, int mode ) {
	return mkdir((pchar*)path,mode) == 0;
}

HL_PRIM bool hl_sys_remove_dir( vbyte *path ) {
	return rmdir((pchar*)path) == 0;
}

HL_PRIM int hl_sys_getpid() {
#ifdef HL_WIN
	return GetCurrentProcessId();
#else
	return getpid();
#endif
}

HL_PRIM double hl_sys_cpu_time() {
#if defined(HL_WIN)
	FILETIME unused;
	FILETIME stime;
	FILETIME utime;
	if( !GetProcessTimes(GetCurrentProcess(),&unused,&unused,&stime,&utime) )
		return 0.;
	return ((double)(utime.dwHighDateTime+stime.dwHighDateTime)) * 65.536 * 6.5536 + (((double)utime.dwLowDateTime + (double)stime.dwLowDateTime) / 10000000);
#else
	struct tms t = {0};
	times(&t);
	return ((double)(t.tms_utime + t.tms_stime)) / CLK_TCK;
#endif
}

HL_PRIM double hl_sys_thread_cpu_time() {
#if defined(HL_WIN)
	FILETIME unused;
	FILETIME utime;
	if( !GetThreadTimes(GetCurrentThread(),&unused,&unused,&unused,&utime) )
		return 0.;
	return ((double)utime.dwHighDateTime) * 65.536 * 6.5536 + (((double)utime.dwLowDateTime) / 10000000);
#elif defined(HL_MAC)
	mach_port_t thread = mach_thread_self();
	thread_basic_info_data_t info;
	mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
	kern_return_t result = thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count);
	mach_port_deallocate(mach_task_self(), thread);
	if( result != KERN_SUCCESS )
		return 0.;
	return info.user_time.seconds + info.user_time.microseconds * 1e-6 + info.system_time.seconds + info.system_time.microseconds * 1e-6;
#elif defined(HL_CONSOLE)
	hl_error("sys_thread_cpu_time not implemented on this platform");
	return 0.;
#else
	struct timespec t;
	if( clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t) )
		return 0.;
	return t.tv_sec + t.tv_nsec * 1e-9;
#endif
}

HL_PRIM varray *hl_sys_read_dir( vbyte *_path ) {
	pchar *path = (pchar*)_path;
	int count = 0;
	int pos = 0;
	varray *a = NULL;
	pchar **current = NULL;

#ifdef HL_WIN
	WIN32_FIND_DATAW d;
	HANDLE handle;
	hl_buffer *b = hl_alloc_buffer();
	int len = (int)pstrlen(path);
	hl_buffer_str(b,path);
	if( len && path[len-1] != '/' && path[len-1] != '\\' )
		hl_buffer_str(b,USTR("/*.*"));
	else
		hl_buffer_str(b,USTR("*.*"));
	path = hl_buffer_content(b,NULL);
	handle = FindFirstFileW(path,&d);
	if( handle == INVALID_HANDLE_VALUE )
		return NULL;
	while( true ) {
		// skip magic dirs
		if( d.cFileName[0] != '.' || (d.cFileName[1] != 0 && (d.cFileName[1] != '.' || d.cFileName[2] != 0)) ) {
			if( pos == count ) {
				int ncount = count == 0 ? 16 : count * 2;
				varray *narr = hl_alloc_array(&hlt_bytes,ncount);
				pchar **ncur = hl_aptr(narr,pchar*);
				memcpy(ncur,current,count*sizeof(void*));
				current = ncur;
				a = narr;
				count = ncount;
			}
			pchar *name = pstrdup(d.cFileName,-1); // can collect, and the array be old by the store
			hl_gc_store_ref(&current[pos++],name,&hlt_bytes);
		}
		if( !FindNextFileW(handle,&d) )
			break;
	}
	FindClose(handle);
#else
	DIR *d;
	struct dirent *e;
	d = opendir(path);
	if( d == NULL )
		return NULL;
	while( true ) {
		e = readdir(d);
		if( e == NULL )
			break;
		// skip magic dirs
		if( e->d_name[0] == '.' && (e->d_name[1] == 0 || (e->d_name[1] == '.' && e->d_name[2] == 0)) )
			continue;
		if( pos == count ) {
			int ncount = count == 0 ? 16 : count * 2;
			varray *narr = hl_alloc_array(&hlt_bytes,ncount);
			pchar **ncur = hl_aptr(narr,pchar*);
			memcpy(ncur,current,count*sizeof(void*));
			current = ncur;
			a = narr;
			count = ncount;
		}
		pchar *name = pstrdup(e->d_name,-1); // can collect, and the array be old by the store
		hl_gc_store_ref(&current[pos++],name,&hlt_bytes);
	}
	closedir(d);
#endif
	if( a == NULL ) a = hl_alloc_array(&hlt_bytes,0);
	a->size = pos;
	return a;
}

HL_PRIM vbyte *hl_sys_full_path( vbyte *path ) {
#if defined(HL_WIN)
	pchar out[MAX_PATH+1];
	int len, i, last;
	HANDLE handle;
	WIN32_FIND_DATA data;
	const char sep = '\\';
	if( GetFullPathNameW((pchar*)path,MAX_PATH+1,out,NULL) == 0 )
		return NULL;
	len = (int)ustrlen(out);
	i = 0;

	if (len >= 2 && out[1] == ':') {
		// convert drive letter to uppercase
		if (out[0] >= 'a' && out[0] <= 'z')
			out[0] += (pchar)('A' - 'a');
		if (len >= 3 && out[2] == sep)
			i = 3;
		else
			i = 2;
	}

	last = i;

	while (i < len) {
		// skip until separator
		while (i < len && out[i] != sep)
			i++;

		// temporarily strip string to last found component
		out[i] = 0;

		// get actual file/dir name with proper case
		if ((handle = FindFirstFileW(out, &data)) != INVALID_HANDLE_VALUE) {
			// replace the component with proper case
			memcpy(out + last, data.cFileName, i - last);
			FindClose(handle);
		}

		// if we're not at the end, restore the path
		if (i < len)
			out[i] = sep;

		// advance
		i++;
		last = i;
	}
	return (vbyte*)pstrdup(out,len);
#else
	pchar buf[PATH_MAX];
	if( realpath((pchar*)path,buf) == NULL )
		return NULL;
	return (vbyte*)pstrdup(buf,-1);
#endif
}

HL_PRIM vbyte *hl_sys_exe_path() {
#if defined(HL_WIN)
	pchar path[MAX_PATH];
	if( GetModuleFileNameW(NULL,path,MAX_PATH) == 0 )
		return NULL;
	return (vbyte*)pstrdup(path,-1);
#elif defined(HL_MAC)
	pchar path[PATH_MAX+1];
	uint32_t path_len = PATH_MAX;
	if( _NSGetExecutablePath(path, &path_len) )
		return NULL;
	return (vbyte*)pstrdup(path,-1);
#elif defined(HL_CONSOLE)
	return sys_exe_path();
#else
	pchar path[PATH_MAX];
	int length = readlink("/proc/self/exe", path, sizeof(path));
	if( length < 0 ) {
		const pchar *p = getenv("_");
		if( p != NULL )
			return (vbyte*)pstrdup(p,-1);
		return NULL;
	}
	path[length] = '\0';
	return (vbyte*)pstrdup(path,-1);
#endif
}

HL_PRIM double hl_sys_process_memory() {
#if defined(HL_WIN_DESKTOP)
	PROCESS_MEMORY_COUNTERS inf;
	GetProcessMemoryInfo(GetCurrentProcess(),&inf,sizeof(inf));
	return (double)inf.WorkingSetSize;
#elif defined(HL_CONSOLE)
	return sys_process_memory();
#else
	return 0.;
#endif
}

HL_PRIM int hl_sys_get_char( bool b ) {
	fflush(stdout);
#	if defined(HL_WIN_DESKTOP)
	return b?getche():getch();
#	elif defined(HL_CONSOLE)
	return -1;
#	else
	// took some time to figure out how to do that
	// without relying on ncurses, which clear the
	// terminal on initscr()
	int c;
	struct termios term, old;
	tcgetattr(fileno(stdin), &old);
	term = old;
	cfmakeraw(&term);
	tcsetattr(fileno(stdin), 0, &term);
	c = getchar();
	tcsetattr(fileno(stdin), 0, &old);
	if( b ) fputc(c,stdout);
	return c;
#	endif
}

HL_PRIM varray *hl_sys_args() {
	varray *a = hl_alloc_array(&hlt_bytes,hl_setup.sys_nargs);
	int i;
	for(i=0;i<hl_setup.sys_nargs;i++)
		hl_aptr(a,pchar*)[i] = hl_setup.sys_args[i];
	return a;
}

HL_PRIM void hl_sys_init() {
	init_print_flags();
#ifdef HL_WIN
	QueryPerformanceFrequency(&qpcFrequency);
#endif
}

HL_PRIM vbyte *hl_sys_hl_file() {
	return (vbyte*)hl_setup.file_path;
}

HL_PRIM bool hl_sys_check_reload( vbyte *debug_alt_file ) {
	return hl_setup.reload_check != NULL && hl_setup.reload_check(debug_alt_file);
}

HL_PRIM bool hl_sys_has_debugger() {
	return hl_setup.is_debugger_attached;
}

#ifndef HL_MOBILE
const char *hl_sys_special( const char *key ) {
	 hl_error("Unknown sys_special key");
	 return NULL;
}
DEFINE_PRIM(_BYTES, sys_special, _BYTES);
#endif

DEFINE_PRIM(_BYTES, sys_hl_file, _NO_ARG);
DEFINE_PRIM(_BOOL, sys_utf8_path, _NO_ARG);
DEFINE_PRIM(_BYTES, sys_string, _NO_ARG);
DEFINE_PRIM(_BYTES, sys_locale, _NO_ARG);
DEFINE_PRIM(_VOID, sys_print, _BYTES);
DEFINE_PRIM_NORETURN(_VOID, sys_exit, _I32);
DEFINE_PRIM(_F64, sys_time, _NO_ARG);
DEFINE_PRIM(_I64, sys_timestamp_ms, _NO_ARG);
DEFINE_PRIM(_BYTES, sys_get_env, _BYTES);
DEFINE_PRIM(_BOOL, sys_put_env, _BYTES _BYTES);
DEFINE_PRIM(_ARR, sys_env, _NO_ARG);
DEFINE_PRIM(_VOID, sys_sleep, _F64);
DEFINE_PRIM(_BOOL, sys_set_time_locale, _BYTES);
DEFINE_PRIM(_BYTES, sys_get_cwd, _NO_ARG);
DEFINE_PRIM(_BOOL, sys_set_cwd, _BYTES);
DEFINE_PRIM(_BOOL, sys_is64, _NO_ARG);
DEFINE_PRIM(_I32, sys_command, _BYTES);
DEFINE_PRIM(_BOOL, sys_exists, _BYTES);
DEFINE_PRIM(_BOOL, sys_delete, _BYTES);
DEFINE_PRIM(_BOOL, sys_rename, _BYTES _BYTES);
DEFINE_PRIM(_ARR, sys_stat, _BYTES);
DEFINE_PRIM(_BOOL, sys_is_dir, _BYTES);
DEFINE_PRIM(_BOOL, sys_create_dir, _BYTES _I32);
DEFINE_PRIM(_BOOL, sys_remove_dir, _BYTES);
DEFINE_PRIM(_F64, sys_cpu_time, _NO_ARG);
DEFINE_PRIM(_F64, sys_thread_cpu_time, _NO_ARG);
DEFINE_PRIM(_ARR, sys_read_dir, _BYTES);
DEFINE_PRIM(_BYTES, sys_full_path, _BYTES);
DEFINE_PRIM(_BYTES, sys_exe_path, _NO_ARG);
DEFINE_PRIM(_F64, sys_process_memory, _NO_ARG);
DEFINE_PRIM(_I32, sys_get_char, _BOOL);
DEFINE_PRIM(_ARR, sys_args, _NO_ARG);
DEFINE_PRIM(_I32, sys_getpid, _NO_ARG);
DEFINE_PRIM(_BOOL, sys_check_reload, _BYTES);
DEFINE_PRIM(_VOID, sys_profile_event, _I32 _BYTES _I32);
DEFINE_PRIM(_VOID, sys_profile_span, _I32 _BYTES);
DEFINE_PRIM(_VOID, sys_profile_frame, _I32 _I32);
DEFINE_PRIM(_VOID, sys_profile_counter, _BYTES _F64);
DEFINE_PRIM(_VOID, sys_vtune_init, _NO_ARG);
DEFINE_PRIM(_I32, sys_set_flags, _I32);
DEFINE_PRIM(_BOOL, sys_has_debugger, _NO_ARG);
DEFINE_PRIM(_BOOL, sys_load_plugin, _BYTES);
DEFINE_PRIM(_DYN, sys_resolve_type, _TYPE _TYPE);
