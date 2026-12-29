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
#include <hl.h>
#include <jit.h>
#include "hlsystem.h"
#include "hlprof.h"

#ifdef HL_WIN
#	include <locale.h>
typedef uchar pchar;
#define pprintf(str,file)	uprintf(USTR(str),file)
#define pfopen(file,ext) _wfopen(file,USTR(ext))
#define pcompare wcscmp
#define ptoi(s)	wcstol(s,NULL,10)
#define PSTR(x) USTR(x)
#else
#	include <sys/stat.h>
typedef char pchar;
#define pprintf printf
#define pfopen fopen
#define pcompare strcmp
#define ptoi atoi
#define PSTR(x) x
#endif

#if defined(HL_WIN_DESKTOP) && defined(HL_DX12_AGILITY_VERSION)
__declspec(dllexport) extern const UINT D3D12SDKVersion = HL_DX12_AGILITY_VERSION;
__declspec(dllexport) extern const char* D3D12SDKPath = u8"./D3D12/";
#endif

typedef struct {
	pchar *file;
	hl_code *code;
	hl_module *m;
	vdynamic *ret;
	int file_time;
} main_context;

static int pfiletime( pchar *file )	{
#if defined(HL_WIN) && defined(__MINGW32__)
	// msvcrt.dll, which MinGW links, has no _wstat32.
	struct _stat64 st;
	_wstat64(file,&st);
	return (int)st.st_mtime;
#elif defined(HL_WIN)
	struct _stat32 st;
	_wstat32(file,&st);
	return (int)st.st_mtime;
#else
	struct stat st;
	stat(file,&st);
	return (int)st.st_mtime;
#endif
}

static hl_code *load_code( const pchar *file, char **error_msg, bool print_errors ) {
	hl_code *code;
	FILE *f = pfopen(file,"rb");
	int pos, size;
	char *fdata;
	if( f == NULL ) {
		if( print_errors ) pprintf("File not found '%s'\n",file);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	size = (int)ftell(f);
	fseek(f, 0, SEEK_SET);
	fdata = (char*)malloc(size);
	pos = 0;
	while( pos < size ) {
		int r = (int)fread(fdata + pos, 1, size-pos, f);
		if( r <= 0 ) {
			if( print_errors ) pprintf("Failed to read '%s'\n",file);
			return NULL;
		}
		pos += r;
	}
	fclose(f);
	code = hl_code_read((unsigned char*)fdata, size, error_msg);
	free(fdata);
	return code;
}

static main_context* main_ctx = NULL;

static bool check_reload( vbyte *alt_file ) {
	main_context* m = main_ctx;
	pchar* file = alt_file ? (pchar*)alt_file : m->file;
	int time = pfiletime(file);
	bool changed;
	if( time == m->file_time )
		return false;
	char *error_msg = NULL;
	hl_code *code = load_code(file, &error_msg, false);
	if( code == NULL )
		return false;
	changed = hl_module_patch(m->m, code);
	m->file_time = time;
	hl_code_free_function_data(code);
	return changed;
}

static bool load_plugin( pchar *file ) {
	char *error_msg = NULL;
	hl_code *code = load_code(file, &error_msg, false);
	if( code == NULL )
		return false;
	int i;
	for(i=0;i<code->ntypes;i++) {
		hl_type *t1 = code->types + i;
		if( t1->kind != HOBJ && t1->kind != HSTRUCT ) continue;
		hl_type *t2 = hl_module_resolve_type(main_ctx->m, t1, false);
		// ensure that cast will work between types !
		if( t2 ) t1->obj->name = t2->obj->name;
	}
	hl_module *m = hl_module_alloc(code);
	if( m == NULL ) {
		hl_code_destroy(code);
		return false;
	}
	if( !hl_module_init(m,0) ) {
		hl_module_free_shutdown(m);
		hl_code_destroy(code);
		return false;
	}
	hl_code_free_function_data(code);
	vclosure cl;
	cl.t = m->code->functions[m->functions_indexes[m->code->entrypoint]].type;
	cl.fun = m->functions_ptrs[m->code->entrypoint];
	cl.hasValue = 0;
 	hl_dyn_call(&cl,NULL,0);
	return true;
}

static vdynamic *resolve_type( hl_type *t, hl_type *gt ) {
	hl_type *t2 = hl_module_resolve_type(main_ctx->m, t, true);
	if( t2 == NULL || (t2->kind != HOBJ && t2->kind != HSTRUCT))
		return NULL;
	hl_module_context *m = t->obj->m;
	hl_module_context *m2 = t2->obj->m;
	hl_type *gt2 = hl_module_resolve_type(main_ctx->m, gt, true);
	// patch bindings (constructor, etc.)
	int i;
	for(i=0;i<gt->obj->nbindings;i++) {
		int mid1 = gt->obj->bindings[(i<<1)|1];
		int mid2 = gt2->obj->bindings[(i<<1)|1];
		void *fun1 = m->functions_ptrs[mid1];
		void **fun2 = &m2->functions_ptrs[mid2];
		hl_jit_patch_method(fun1,fun2);
	}
	// patch methods
	for(i=0;i<t->obj->nproto;i++) {
		int mid1 = t->obj->proto[i].findex;
		int mid2 = t2->obj->proto[i].findex;
		void *fun1 = m->functions_ptrs[mid1];
		void **fun2 = &m2->functions_ptrs[mid2];
		hl_jit_patch_method(fun1,fun2);
	}
	return (vdynamic*)*t2->obj->global_value;
}

#ifdef HL_VCC
// this allows some runtime detection to switch to high performance mode
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
#endif

#if defined(HL_LINUX) || defined(HL_MAC)
#include <signal.h>
#include <stdint.h>
#include <unistd.h>
#ifdef HL_MAC
// ucontext_t alone: <ucontext.h> also declares the deprecated context routines and refuses to build without _XOPEN_SOURCE.
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#ifdef HL_LINUX
#include <fcntl.h>
#endif

#define HL_CRASH_STACK_SIZE (64 * 1024)

HL_THREAD_STATIC_VAR unsigned char crash_stack[HL_CRASH_STACK_SIZE];
HL_THREAD_STATIC_VAR bool crash_stack_installed = false;
static volatile sig_atomic_t handling_signal = 0;

static char *append_text( char *out, const char *text, size_t length ) {
	while( length-- ) *out++ = *text++;
	return out;
}

static size_t text_length( const char *text ) {
	const char *start = text;
	while( *text ) text++;
	return (size_t)(text - start);
}

static char *append_uint( char *out, unsigned int value ) {
	char digits[16];
	int count = 0;
	do {
		digits[count++] = (char)('0' + value % 10);
		value /= 10;
	} while( value );
	while( count ) *out++ = digits[--count];
	return out;
}

static char *append_pointer( char *out, const void *pointer ) {
	static const char hex[] = "0123456789abcdef";
	uintptr_t value = (uintptr_t)pointer;
	int shift = (int)(sizeof(value) * 8) - 4;
	*out++ = '0';
	*out++ = 'x';
	while( shift > 0 && ((value >> shift) & 15) == 0 ) shift -= 4;
	for(; shift >= 0; shift -= 4)
		*out++ = hex[(value >> shift) & 15];
	return out;
}

static const char *signal_name( int signum ) {
	switch( signum ) {
	case SIGSEGV: return "SIGSEGV";
	case SIGBUS: return "SIGBUS";
	case SIGILL: return "SIGILL";
	case SIGFPE: return "SIGFPE";
	case SIGABRT: return "SIGABRT";
	default: return "UNKNOWN";
	}
}

#ifdef HL_LINUX
static int crash_memory_fd = -1;
#endif

/* Prints the frame at `pc` and says whether it did: it does only for compiled (JIT) code, whose location resolves. */
static bool print_crash_frame( void *pc, bool return_address ) {
	char symbol[768], line[832], *out = line;
	// Return addresses point just past the call, whereas the interrupted PC names the faulting instruction.
	int length = hl_module_resolve_crash_location(return_address ? (char*)pc - 1 : pc,symbol,sizeof(symbol));
	if( length == 0 ) return false;
	out = append_text(out,"  Called from ",14);
	out = append_text(out,symbol,(size_t)length);
	*out++ = '\n';
	ssize_t written = write(STDERR_FILENO,line,(size_t)(out - line));
	(void)written;
	return true;
}

/* Reads the frame record (saved frame pointer, return address) at `fp` when it lies on the thread's stack above `sp`.
   /proc/self/mem returns an error for an unmapped frame instead of recursively faulting, including on the guard page. */
static bool read_crash_record( void **fp, void *sp, void *stack_top, void *record[2] ) {
	uintptr_t frame = (uintptr_t)fp, top = (uintptr_t)stack_top;
	if( frame < (uintptr_t)sp || top < 2 * sizeof(void*) || frame > top - 2 * sizeof(void*) || (frame & (sizeof(void*)-1)) != 0 )
		return false;
#ifdef HL_LINUX
	return crash_memory_fd >= 0 && pread(crash_memory_fd,record,2 * sizeof(void*),(off_t)frame) == 2 * sizeof(void*);
#else
	record[0] = fp[0]; record[1] = fp[1];
	return true;
#endif
}

static void print_crash_stack( void *context ) {
	void *pc = NULL, *sp = NULL, **fp = NULL, *lr = NULL;
	ucontext_t *uc = (ucontext_t*)context;
	hl_thread_info *thread = hl_get_thread();
	if( uc == NULL ) return;
#if defined(HL_LINUX) && defined(__x86_64__)
	pc = (void*)uc->uc_mcontext.gregs[REG_RIP];
	sp = (void*)uc->uc_mcontext.gregs[REG_RSP];
	fp = (void**)uc->uc_mcontext.gregs[REG_RBP];
#elif defined(HL_LINUX) && defined(__aarch64__)
	pc = (void*)uc->uc_mcontext.pc;
	sp = (void*)uc->uc_mcontext.sp;
	fp = (void**)uc->uc_mcontext.regs[29];
	lr = (void*)uc->uc_mcontext.regs[30];
#elif defined(HL_MAC) && defined(__x86_64__)
	pc = (void*)uc->uc_mcontext->__ss.__rip;
	sp = (void*)uc->uc_mcontext->__ss.__rsp;
	fp = (void**)uc->uc_mcontext->__ss.__rbp;
#elif defined(HL_MAC) && defined(__aarch64__)
	pc = (void*)uc->uc_mcontext->__ss.__pc;
	sp = (void*)uc->uc_mcontext->__ss.__sp;
	fp = (void**)uc->uc_mcontext->__ss.__fp;
	lr = (void*)uc->uc_mcontext->__ss.__lr;
#endif
	bool compiled = print_crash_frame(pc,false);
	if( thread == NULL || sp == NULL || thread->stack_top == NULL ) return;
	void *record[2];
	/* An AArch64 call leaves its return address in LR, not on the stack. Native code that faulted before saving a frame
	   record (a leaf usually never saves one, even with frame pointers) leaves its caller only there: report LR first,
	   unless the first frame record already holds it. In compiled code LR may be stale, so only native code reads it. */
	if( !compiled && lr != NULL && !(read_crash_record(fp,sp,thread->stack_top,record) && record[1] == lr) )
		print_crash_frame(lr,true);
	// Bound the walk; each read is bounded by read_crash_record.
	for(int depth=0;depth<128;depth++) {
		if( !read_crash_record(fp,sp,thread->stack_top,record) ) break;
		print_crash_frame(record[1],true);
		if( (uintptr_t)record[0] <= (uintptr_t)fp ) break;
		fp = (void**)record[0];
	}
}

/* Whether kill(), sigqueue() or the like sent the signal rather than a fault. Linux gives those a code of zero or below,
   macOS SI_USER or SI_QUEUE, both positive. On Apple Silicon macOS gives every SIGSEGV and SIGBUS a fault code, sent or
   not; there a fault is one whose exception syndrome is an instruction or data abort. */
static bool sent_externally( int signum, const siginfo_t *info, void *context ) {
	if( info->si_code <= 0 || info->si_code == SI_USER || info->si_code == SI_QUEUE ) return true;
#if defined(HL_MAC) && defined(__aarch64__)
	if( (signum == SIGSEGV || signum == SIGBUS) && context != NULL ) {
		unsigned int exception_class = (((ucontext_t*)context)->uc_mcontext->__es.__esr >> 26) & 0x3F;
		return exception_class != 0x20 && exception_class != 0x21 && exception_class != 0x24 && exception_class != 0x25;
	}
#endif
	return false;
}

static void handle_signal( int signum, siginfo_t *info, void *context ) {
	static const char prefix[] = "HashLink fatal error: ";
	static const char signal_prefix[] = " (signal ";
	static const char address[] = ") at ";
	static const char external[] = ", sent externally";
	static const char pid_prefix[] = ", pid ";
#ifdef HL_LINUX
	static const char core_hint[] = "Inspect a retained core with: coredumpctl debug ";
#endif
	char message[256], *out = message;

	if( handling_signal ) {
		raise(signum);
		return;
	}
	handling_signal = 1;
	// Best effort: stdio is not async-signal-safe. Avoid waiting on another
	// thread's stdout lock when the process is already fatally damaged.
	if( ftrylockfile(stdout) == 0 ) {
		fflush(stdout);
		funlockfile(stdout);
	}
	out = append_text(out,prefix,sizeof(prefix) - 1);
	{
		const char *name = signal_name(signum);
		out = append_text(out,name,text_length(name));
	}
	out = append_text(out,signal_prefix,sizeof(signal_prefix) - 1);
	out = append_uint(out,(unsigned int)signum);
	if( info != NULL && !sent_externally(signum,info,context) ) {
		out = append_text(out,address,sizeof(address) - 1);
		out = append_pointer(out,info->si_addr);
	} else {
		*out++ = ')';
		out = append_text(out,external,sizeof(external) - 1);
	}
	out = append_text(out,pid_prefix,sizeof(pid_prefix) - 1);
	out = append_uint(out,(unsigned int)getpid());
	*out++ = '\n';
#ifdef HL_LINUX
	out = append_text(out,core_hint,sizeof(core_hint) - 1);
	out = append_uint(out,(unsigned int)getpid());
	*out++ = '\n';
#endif
	{
		ssize_t written = write(STDERR_FILENO,message,(size_t)(out - message));
		(void)written;
	}

	print_crash_stack(context);
	raise(signum);
}

static void install_crash_stack() {
	stack_t current = {0}, stack = {0};
	if( sigaltstack(NULL,&current) != 0 || (current.ss_flags & SS_DISABLE) == 0 ) return;
	stack.ss_sp = crash_stack;
	stack.ss_size = sizeof(crash_stack);
	if( sigaltstack(&stack,NULL) == 0 ) crash_stack_installed = true;
}

static void uninstall_crash_stack() {
	stack_t current = {0}, stack = {0};
	if( !crash_stack_installed ) return;
	crash_stack_installed = false;
	if( sigaltstack(NULL,&current) != 0 || current.ss_sp != crash_stack ) return;
	stack.ss_flags = SS_DISABLE;
	sigaltstack(&stack,NULL);
}

static void setup_handler() {
	struct sigaction act = {0};
#ifdef HL_LINUX
	crash_memory_fd = open("/proc/self/mem",O_RDONLY | O_CLOEXEC);
#endif
	install_crash_stack();
	hl_setup.thread_registered = install_crash_stack;
	hl_setup.thread_unregistered = uninstall_crash_stack;
	act.sa_sigaction = handle_signal;
	act.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
	sigemptyset(&act.sa_mask);
	signal(SIGPIPE, SIG_IGN);
	sigaction(SIGSEGV,&act,NULL);
	sigaction(SIGBUS,&act,NULL);
	sigaction(SIGILL,&act,NULL);
	sigaction(SIGFPE,&act,NULL);
	sigaction(SIGABRT,&act,NULL);
}
#else
static void setup_handler() {
}
#endif

#ifdef HL_WIN
int wmain(int argc, pchar *argv[]) {
#else
int main(int argc, pchar *argv[]) {
#endif
	static vclosure cl;
	pchar *file = NULL;
	char *error_msg = NULL;
	int debug_port = -1;
	int diagnostics_port = -1;
	bool diagnostics_public = false;
	bool diagnostics_wait = false;
	bool debug_wait = false;
	bool debug_opt = false;
	bool hot_reload = false;
	bool dump = false;
	int profile_count = -1;
	main_context ctx;
	bool isExc = false;
	int first_boot_arg = -1;
#ifdef HL_WIN_DESKTOP
	// A library that does not load, or a crash, fails the process instead of waiting on a dialog nobody may see (a test
	// run, a build). Processes hl starts inherit the mode, so they do not wait on one either.
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#endif
	argv++;
	argc--;

	while( argc ) {
		pchar *arg = *argv++;
		argc--;
		if( pcompare(arg,PSTR("--debug")) == 0 ) {
			if( argc-- == 0 ) break;
			debug_port = ptoi(*argv++);
			continue;
		}
		if( pcompare(arg,PSTR("--debug-wait")) == 0 ) {
			debug_wait = true;
			continue;
		}
		if( pcompare(arg,PSTR("--diagnostics")) == 0 ) {
			if( argc-- == 0 ) break;
			diagnostics_port = ptoi(*argv++);
			continue;
		}
		if( pcompare(arg,PSTR("--diagnostics-public")) == 0 ) {
			diagnostics_public = true;
			continue;
		}
		if( pcompare(arg,PSTR("--diagnostics-wait")) == 0 ) {
			diagnostics_wait = true;
			continue;
		}
		if( pcompare(arg,PSTR("--debug-opt")) == 0 ) {
			debug_opt = true;
			continue;
		}
		if( pcompare(arg,PSTR("--version")) == 0 ) {
			printf("%d.%d.%d",HL_VERSION>>16,(HL_VERSION>>8)&0xFF,HL_VERSION&0xFF);
			return 0;
		}
#		ifdef HL_DEBUG
		if( pcompare(arg,PSTR("--dump")) == 0 ) {
			dump = true;
			continue;
		}
#		endif
		if( pcompare(arg,PSTR("--hot-reload")) == 0 ) {
			hot_reload = true;
			continue;
		}
		if( pcompare(arg,PSTR("--profile")) == 0 ) {
			if( argc-- == 0 ) break;
			profile_count = ptoi(*argv++);
			continue;
		}
		if( pcompare(arg,PSTR("--gc-concurrent-mark")) == 0 ) {
			hl_setup.gc_concurrent_mark = true;
			continue;
		}
		if( pcompare(arg,PSTR("--gc-full-only")) == 0 ) {
			hl_setup.gc_full_only = true;
			continue;
		}
		if( *arg == '-' || *arg == '+' ) {
			if( first_boot_arg < 0 ) first_boot_arg = argc + 1;
			// skip value
			if( argc && **argv != '+' && **argv != '-' ) {
				argc--;
				argv++;
			}
			continue;
		}
		file = arg;
		break;
	}
	if( file == NULL ) {
		FILE *fchk;
		file = PSTR("hlboot.dat");
		fchk = pfopen(file,"rb");
		if( fchk == NULL ) {
			printf("HL/JIT %d.%d.%d (c)2015-2026 Haxe Foundation\n  Usage : hl [--debug <port>] [--debug-wait] [--diagnostics <port>] [--diagnostics-public] [--diagnostics-wait] [--gc-concurrent-mark] [--gc-full-only] <file>\n",HL_VERSION>>16,(HL_VERSION>>8)&0xFF,HL_VERSION&0xFF);
#			ifdef HL_DEBUG
			printf("  Debug : hl --dump <file> to dump the jit code without running it\n");
#			endif
			return 1;
		}
		fclose(fchk);
		if( first_boot_arg >= 0 ) {
			argv -= first_boot_arg;
			argc = first_boot_arg;
		}
	}
	if( diagnostics_wait && diagnostics_port <= 0 ) {
		fprintf(stderr,"--diagnostics-wait requires --diagnostics <port>\n");
		return 1;
	}
	// A diagnostics session can show the runtime's startup: a session started before the entry point records these phases.
#	define STARTUP_PHASE(name) if( diagnostics_port > 0 ) hl_prof_startup_phase(name)
	STARTUP_PHASE("Initialize the runtime");
	hl_global_init();
	hl_setup.file_path = file;
	hl_setup.sys_args = (pchar**)argv;
	hl_setup.sys_nargs = argc;
	hl_sys_init();
	hl_prof_boundary_install();
	hl_register_thread(&ctx);
	setup_handler();
	main_ctx = &ctx;
	ctx.file = file;
	STARTUP_PHASE("Load bytecode");
	ctx.code = load_code(file, &error_msg, true);
	if( ctx.code == NULL ) {
		if( error_msg ) printf("%s\n", error_msg);
		return 1;
	}
	STARTUP_PHASE("Compile and link the module (JIT, native libraries)");
	ctx.m = hl_module_alloc(ctx.code);
	if( ctx.m == NULL ) {
		hl_code_destroy(ctx.code);
		return 2;
	}
	if( !hl_module_init(ctx.m,(hot_reload?HL_MODULE_HOT_RELOAD:0) | (dump?HL_MODULE_DUMP:0) | (debug_port > 0 && !debug_opt?HL_MODULE_DEBUG:0)) ) {
		hl_module_free_shutdown(ctx.m);
		hl_code_destroy(ctx.code);
		return 3;
	}
	if( hot_reload ) {
		ctx.file_time = pfiletime(ctx.file);
		hl_setup.reload_check = check_reload;
	}
	hl_setup.load_plugin = load_plugin;
	hl_setup.resolve_type = resolve_type;
	hl_code_free_function_data(ctx.code);
	if( dump ) {
		// the code has been dumped while jitting, don't run it
		hl_module_free_shutdown(ctx.m);
		hl_code_destroy(ctx.code);
		hl_global_free();
		return 0;
	}
	if( debug_port > 0 && !hl_module_debug(ctx.m,debug_port,debug_wait) ) {
		fprintf(stderr,"Could not start debugger on port %d\n",debug_port);
		return 4;
	}
	cl.t = ctx.code->functions[ctx.m->functions_indexes[ctx.m->code->entrypoint]].type;
	cl.fun = ctx.m->functions_ptrs[ctx.m->code->entrypoint];
	cl.hasValue = 0;
	STARTUP_PHASE("Start diagnostics");
	hl_profile_setup(profile_count);
	if( diagnostics_port > 0 && !hl_diagnostics_start(diagnostics_port,diagnostics_public) ) {
		fprintf(stderr,"Could not start diagnostics on port %d\n",diagnostics_port);
		hl_profile_end();
		return 5;
	}
	if( diagnostics_wait ) {
		STARTUP_PHASE("Wait for the profiler");
		hl_profile_wait_for_start();
	}
	STARTUP_PHASE(NULL);
	ctx.ret = hl_dyn_call_safe(&cl,NULL,0,&isExc);
	fflush(stdout);
	hl_profile_drain();
	hl_diagnostics_stop();
	hl_profile_end();
	if( isExc ) {
		hl_print_uncaught_exception(ctx.ret);
		// The HL debugger already stopped where it was thrown (break_on_trap): a native debugger has had no stop yet.
		if( !hl_setup.is_debugger_attached )
			hl_debug_break();
#ifdef HL_THREADS
		hl_gc_major();
#else
		hl_global_free();
#endif
		return 1;
	}
#ifdef HL_THREADS
	// other threads may still be running and crash if globals are freed, so only run a gc here
	hl_gc_major();
#else
	hl_module_free_shutdown(ctx.m);
	hl_code_destroy(ctx.code);
	hl_global_free();
#endif
	return 0;
}

