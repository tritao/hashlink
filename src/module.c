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
#include <hlmodule.h>

#include <jit.h>
#include "jit_gdb.h"

#ifdef HL_WIN
#	undef _GUID
#	include <windows.h>
EXTERN_C IMAGE_DOS_HEADER __ImageBase;
static void *hl_dlopen( const char *name, int flags ) {
	HMODULE module;
	int length;
	wchar_t *wide;
	DWORD error;
	(void)flags;
	if( name == NULL ) return (void*)(HMODULE)&__ImageBase;
	/* Haxe library names are UTF-8; use the wide Win32 loader so a module
	   next to a non-ASCII checkout remains loadable. */
	length = MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,name,-1,NULL,0);
	if( length == 0 ) return NULL;
	wide = (wchar_t*)malloc((size_t)length * sizeof(wchar_t));
	if( wide == NULL ) {
		SetLastError(ERROR_NOT_ENOUGH_MEMORY);
		return NULL;
	}
	if( MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,name,-1,wide,length) == 0 ) {
		error = GetLastError();
		free(wide);
		SetLastError(error);
		return NULL;
	}
	module = LoadLibraryExW(wide,NULL,(DWORD)flags);
	if( module == NULL ) {
		error = GetLastError();
		free(wide);
		SetLastError(error);
	} else {
		free(wide);
	}
	return (void*)module;
}
#	define dlopen(l,p)		hl_dlopen((l),0)
#	define dlsym(h,n)		GetProcAddress((HANDLE)h,n)
static const char *dlerror( void ) {
	static char message[256];
	DWORD error = GetLastError();
	DWORD length = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,NULL,error,0,message,sizeof(message),NULL);
	if( length == 0 ) return "unknown Windows loader error";
	while( length > 0 && (message[length - 1] == '\r' || message[length - 1] == '\n') ) message[--length] = 0;
	return message;
}
#else
#	include <dlfcn.h>
#endif

#define HOT_RELOAD_EXTRA_GLOBALS	4096

HL_API void hl_prim_not_loaded( const uchar *err );
HL_API void hl_sys_sleep( double t );

static hl_module **cur_modules = NULL;
static int modules_count = 0;
static hl_module *string_type_owner = NULL;
static unsigned long long next_diagnostics_id = 1;
static hl_mutex *modules_lock = NULL;

static hl_type *module_find_string_type( hl_module *m ) {
	if( m == NULL || m->code == NULL ) return NULL;
	for(int i=0;i<m->code->ntypes;i++)
		if( hl_is_string_type(m->code->types + i) )
			return m->code->types + i;
	return NULL;
}

static void module_refresh_string_type_locked( void ) {
	// Preserve a process-lifetime String type registered outside module loading.
	if( hl_string_type != NULL && string_type_owner == NULL )
		return;
	hl_module *selected = NULL;
	hl_type *selected_type = NULL;
	// Prefer a non-patchable host module: it lives for the process and never blocks child retirement.
	for(int i=0;i<modules_count;i++) {
		hl_module *m = cur_modules[i];
		if( m->patchable || m->retiring ) continue;
		hl_type *t = module_find_string_type(m);
		if( t != NULL ) {
			selected = m;
			selected_type = t;
			break;
		}
	}
	// Otherwise pick the newest live patchable module so reloads allocate against the replacement module.
	if( selected_type == NULL ) {
		for(int i=modules_count-1;i>=0;i--) {
			hl_module *m = cur_modules[i];
			if( m->retiring ) continue;
			hl_type *t = module_find_string_type(m);
			if( t != NULL ) {
				selected = m;
				selected_type = t;
				break;
			}
		}
	}
	string_type_owner = selected;
	hl_string_type = selected_type;
}

#if defined(HL_LINUX) || defined(HL_MAC)
// Signal readers never wait for a thread interrupted while changing the registry.
static unsigned char crash_registry_busy;
void hl_module_crash_write_lock(void) {
	while( __atomic_test_and_set(&crash_registry_busy,__ATOMIC_ACQUIRE) ) {}
}
void hl_module_crash_write_unlock(void) {
	__atomic_clear(&crash_registry_busy,__ATOMIC_RELEASE);
}
#else
void hl_module_crash_write_lock(void) {}
void hl_module_crash_write_unlock(void) {}
#endif

static void module_registry_free() {
	if( modules_lock == NULL ) return;
	hl_remove_root(&modules_lock);
	hl_mutex_free(modules_lock);
	modules_lock = NULL;
}

static void module_registry_init() {
#if defined(__GNUC__)
	if( __atomic_load_n(&modules_lock, __ATOMIC_ACQUIRE) != NULL ) return;
#else
	if( hl_atomic_load_ptr((void**)&modules_lock) != NULL ) return;
#endif
	hl_global_lock(true);
	if( modules_lock == NULL ) {
		hl_mutex *lock = hl_mutex_alloc(false);
		hl_add_root(&modules_lock);
		hl_setup.free_module_registry = module_registry_free;
#if defined(__GNUC__)
		__atomic_store_n(&modules_lock, lock, __ATOMIC_RELEASE);
#else
		hl_atomic_store_ptr((void**)&modules_lock, lock);
#endif
	}
	hl_global_lock(false);
}

static bool module_resolve_pos( hl_module *m, void *addr, hl_function **function, int *fpos ) {
	int code_pos = ((int)(int_val)((unsigned char*)addr - (unsigned char*)m->jit_code));
	int min, max;
	hl_debug_infos *dbg;
	hl_function *fdebug;
	if( m->jit_debug == NULL )
		return false;
	// lookup function from code pos
	min = 0;
	max = m->code->nfunctions;
	while( min < max ) {
		int mid = (min + max) >> 1;
		hl_debug_infos *p = m->jit_debug + mid;
		if( p->start <= code_pos )
			min = mid + 1;
		else
			max = mid;
	}
	if( min == 0 )
		return false; // hl_callback
	do {
		min--;
		dbg = m->jit_debug + min;
		fdebug = m->code->functions + min;
	} while( !dbg->offsets && min > 0 );
	if( !dbg->offsets || fdebug->nops == 0 ) return false;
	// lookup inside function
	min = 0;
	max = fdebug->nops;
	code_pos -= dbg->start;
	while( min < max ) {
		int mid = (min + max) >> 1;
		int offset = dbg->large ? ((int*)dbg->offsets)[mid] : ((unsigned short*)dbg->offsets)[mid];
		if( offset < code_pos )
			min = mid + 1;
		else
			max = mid;
	}
	if( min == 0 )
		min = 1; // function prologue maps to its first opcode
	*function = fdebug;
	*fpos = min - 1;
	return true;
}

static bool module_resolve_address( hl_module *m, void *addr, hl_function **function, int *opcode ) {
	if( addr >= m->jit_code && addr < (void*)((char*)m->jit_code + m->codesize) )
		return module_resolve_pos(m,addr,function,opcode);
	return hl_module_patch_resolve_pos(m,addr,function,opcode);
}

static bool module_contains_address( hl_module *m, void *addr ) {
	if( addr >= m->jit_code && addr < (void*)((char*)m->jit_code + m->codesize) ) return true;
	return hl_module_patch_contains_address(m,addr);
}

static bool module_contains_trace_address( hl_module *m, void *addr ) {
	unsigned char *code = m->jit_code;
	int code_size = m->codesize;
	if( hl_module_patch_contains_address(m,addr) ) return true;
	if( m->jit_debug ) {
		int start = m->jit_debug[0].start;
		code += start;
		code_size -= start;
	}
	return addr >= (void*)code && addr < (void*)(code + code_size);
}

/*
	Whether `ret`, an address in m's code, follows a call instruction, as a live return address always does. A stack scan
	meets words left by calls that have returned and spilled values that point into code; most do not follow a call.
	(Adapted from upstream is_call_site.)
*/
static bool module_is_call_return( hl_module *m, void *ret ) {
	unsigned char *p = (unsigned char*)ret;
#if defined(__x86_64__) || defined(_M_X64)
	if( !module_contains_address(m,p - 8) ) return false;
	if( p[-5] == 0xE8 ) return true; // call rel32
	for(int k=2;k<=7;k++) {
		int reg = (p[-k + 1] >> 3) & 7;
		if( p[-k] == 0xFF && (reg == 2 || reg == 3) ) return true; // call r/m
	}
	return false;
#elif defined(__aarch64__) || defined(_M_ARM64)
	unsigned int ins;
	if( ((uintptr_t)ret & 3) || !module_contains_address(m,p - 4) ) return false;
	ins = ((unsigned int*)ret)[-1];
	return (ins & 0xFC000000) == 0x94000000 || (ins & 0xFFFFFC1F) == 0xD63F0000; // BL imm26, BLR Xn
#else
	return true;
#endif
}

hl_module **hl_module_registry_snapshot( int *count ) {
	hl_module **modules;
	if( count == NULL ) return NULL;
	module_registry_init();
	hl_mutex_acquire(modules_lock);
	*count = modules_count;
	modules = modules_count == 0 ? NULL : (hl_module**)malloc(sizeof(hl_module*) * modules_count);
	if( modules_count > 0 && modules == NULL ) {
		hl_mutex_release(modules_lock);
		*count = 0;
		return NULL;
	}
	for(int i=0;i<modules_count;i++) {
		modules[i] = cur_modules[i];
		modules[i]->registry_readers++;
	}
	hl_mutex_release(modules_lock);
	return modules;
}

void hl_module_registry_snapshot_free( hl_module **modules, int count ) {
	if( modules == NULL ) return;
	hl_mutex_acquire(modules_lock);
	for(int i=0;i<count;i++) modules[i]->registry_readers--;
	hl_mutex_release(modules_lock);
	free(modules);
}

static uchar *module_resolve_symbol_snapshot( hl_module **modules, int module_count, void *addr, uchar *out, int *outSize, int **r_debug_addr, int *r_position ) {
	int *debug_addr;
	int file, line;
	int pos = 0;
	int fpos;
	hl_function *fdebug;
	const char *qualified;
	int i;
	hl_module *m = NULL;
	for(i=0;i<module_count;i++) {
		m = modules[i];
		if( module_contains_address(m,addr) ) break;
	}
	if( i == module_count )
		return NULL;
	if( !module_resolve_address(m,addr,&fdebug,&fpos) )
		return NULL;
	qualified = hl_code_function_name(m->code,fdebug);
	// `*outSize` counts the terminator, which hl_from_utf8 writes after its `outLen` characters, so it gets one less than
	// the room left (usprintf stops one short itself): a name longer than the buffer is cut, not written past it.
	// extract debug info
	if( !m->code->hasdebug || fdebug->debug == NULL || !hl_function_position(m->code,fdebug,fpos&0xFFFF,&file,&line) ) {
		if( !out || *outSize <= 0 ) return NULL;
		int size = *outSize;
		if( qualified ) {
			pos += hl_from_utf8(out + pos,size - pos - 1,qualified);
			pos += usprintf(out + pos,size - pos,USTR("(opcode:%d)"),fpos);
		} else if( fdebug->obj )
			pos += usprintf(out,size - pos,USTR("%s.%s(opcode:%d)"),fdebug->obj->name,fdebug->field.name,fpos);
		else
			pos += usprintf(out,size - pos,USTR("fun$%d(opcode:%d)"),fdebug->findex,fpos);
		*outSize = pos;
		return out;
	}
	debug_addr = fdebug->debug + ((fpos&0xFFFF) * 2);
	if( r_debug_addr ) {
		*r_debug_addr = debug_addr;
		if( r_position ) {
			r_position[0] = file;
			r_position[1] = line;
		}
		if( debug_addr[0] < 0 ) return NULL; // already cached
	}
	if( !out || *outSize <= 0 )
		return NULL;
	int size = *outSize;
	if( qualified ) {
		pos += hl_from_utf8(out + pos,size - pos - 1,qualified);
		pos += usprintf(out + pos,size - pos,USTR("("));
	} else if( fdebug->obj )
		pos += usprintf(out,size - pos,USTR("%s.%s("),fdebug->obj->name,fdebug->field.name);
	else if( fdebug->field.ref )
		pos += usprintf(out,size - pos,USTR("%s.~%s.%d("),fdebug->field.ref->obj->name, fdebug->field.ref->field.name, fdebug->ref);
	else
		pos += usprintf(out,size - pos,USTR("fun$%d("),fdebug->findex);
	pos += hl_from_utf8(out + pos,size - pos - 1,m->code->debugfiles[file]);
	pos += usprintf(out + pos, size - pos, USTR(":%d)"), line);
	*outSize = pos;
	return out;
}

uchar *hl_module_resolve_symbol_full( void *addr, uchar *out, int *outSize, int **r_debug_addr, int *r_position ) {
	int count;
	hl_module **modules = hl_module_registry_snapshot(&count);
	uchar *result = module_resolve_symbol_snapshot(modules,count,addr,out,outSize,r_debug_addr,r_position);
	hl_module_registry_snapshot_free(modules,count);
	return result;
}

const char *hl_module_resolve_jit_location( void *addr ) {
	static char result[512];
	int count, fpos;
	hl_module **modules = hl_module_registry_snapshot(&count);
	for(int i=0;i<count;i++) {
		hl_module *m = modules[i];
		if( !module_contains_address(m,addr) )
			continue;
		{
			hl_function *fun = NULL;
			if( module_resolve_address(m,addr,&fun,&fpos) ) {
				int opcode = fpos >= 0 && fpos < fun->nops && fun->ops != NULL
					? fun->ops[fpos].op : -1;
				const char *opcode_name = opcode >= 0 ? hl_op_name(opcode) : "unknown";
				const char *qualified = hl_code_function_name(m->code,fun);
				if( qualified )
					snprintf(result,sizeof(result),"%s [function=%d opcode=%d instruction=%s(%d)]",qualified,fun->findex,fpos,opcode_name,opcode);
				else if( fun->obj ) {
					char object_name[192], field_name[192];
					snprintf(object_name,sizeof(object_name),"%s",hl_to_utf8(fun->obj->name));
					snprintf(field_name,sizeof(field_name),"%s",hl_to_utf8(fun->field.name));
					snprintf(result,sizeof(result),"%s.%s [function=%d opcode=%d instruction=%s(%d)]",object_name,field_name,fun->findex,fpos,opcode_name,opcode);
				} else
					snprintf(result,sizeof(result),"fun$%d [function=%d opcode=%d instruction=%s(%d)]",fun->findex,fun->findex,fpos,opcode_name,opcode);
				hl_module_registry_snapshot_free(modules,count);
				return result;
			}
		}
		snprintf(result,sizeof(result),"HashLink JIT address with no opcode mapping");
		break;
	}
	hl_module_registry_snapshot_free(modules,count);
	return NULL;
}

static uchar *module_resolve_symbol( void *addr, uchar *out, int *outSize ) {
	return hl_module_resolve_symbol_full(addr,out,outSize,NULL,NULL);
}

#if defined(HL_LINUX) || defined(HL_MAC)
static char *crash_text( char *out, char *end, const char *text ) {
	while( out < end && *text ) *out++ = *text++;
	return out;
}

static char *crash_uint( char *out, char *end, unsigned int value ) {
	char digits[16];
	int count = 0;
	do { digits[count++] = '0' + value % 10; value /= 10; } while( value );
	while( count && out < end ) *out++ = digits[--count];
	return out;
}

// A restricted symbolizer for the fatal signal path: no allocator, GC, stdio or mutex calls.
int hl_module_resolve_crash_location( void *address, char *buffer, int size ) {
	char *out = buffer, *end;
	if( size <= 1 ) return 0;
	end = buffer + size - 1;
	if( __atomic_test_and_set(&crash_registry_busy,__ATOMIC_ACQUIRE) ) return 0;
	for(int i=0;i<modules_count;i++) {
		hl_module *m = cur_modules[i];
		hl_function *fun;
		int opcode;
		if( !module_contains_address(m,address) ) continue;
		if( !module_resolve_address(m,address,&fun,&opcode) ) break;
		const char *name = hl_code_function_name(m->code,fun);
		if( name ) out = crash_text(out,end,name);
		else {
			out = crash_text(out,end,"fun$");
			out = crash_uint(out,end,fun->findex);
		}
		if( m->code->hasdebug && fun->debug && opcode >= 0 && opcode < fun->nops ) {
			int file, line;
			if( hl_function_position(m->code,fun,opcode,&file,&line) ) {
				out = crash_text(out,end,"(");
				out = crash_text(out,end,m->code->debugfiles[file]);
				out = crash_text(out,end,":");
				out = crash_uint(out,end,line);
				out = crash_text(out,end,")");
			}
		}
		out = crash_text(out,end," [opcode=");
		out = crash_uint(out,end,opcode);
		out = crash_text(out,end,"]");
		break;
	}
	__atomic_clear(&crash_registry_busy,__ATOMIC_RELEASE);
	*out = 0;
	return (int)(out - buffer);
}
#endif

int hl_module_capture_stack_range_snapshot( hl_module **modules, int module_count, void *stack_top, void **stack_ptr, void **out, int size ) {
#if defined(HL_64) && defined(HL_WIN)
#else
	void *stack_bottom = stack_ptr;
#endif
	int count = 0;
	if( module_count == 1 ) {
		hl_module *m = modules[0];
		while( stack_ptr < (void**)stack_top ) {
#if defined(HL_64) && defined(HL_WIN)
			void *module_addr = *stack_ptr++; // EIP
			if( module_contains_trace_address(m,module_addr) && module_is_call_return(m,module_addr) ) {
				if( out ) {
					if( count == size ) break;
					out[count++] = module_addr;
				} else
					count++;
			}
#else
			void *stack_addr = *stack_ptr++; // EBP
			if( stack_addr > stack_bottom && stack_addr < stack_top ) {
				void *module_addr = *stack_ptr; // EIP
				if( module_contains_trace_address(m,module_addr) && module_is_call_return(m,module_addr) ) {
					if( out ) {
						if( count == size ) break;
						out[count++] = module_addr;
					} else {
						count++;
					}
				}
			}
#endif
		}
	} else {
		while( stack_ptr < (void**)stack_top ) {
#if defined(HL_64) && defined(HL_WIN)
			void *module_addr = *stack_ptr++; // EIP
			{
#else
			void *stack_addr = *stack_ptr++; // EBP
			if( stack_addr > stack_bottom && stack_addr < stack_top ) {
				void *module_addr = *stack_ptr; // EIP
#endif
				int i;
				for(i=0;i<module_count;i++) {
					hl_module *m = modules[i];
					unsigned char *code = m->jit_code;
					int code_size = m->codesize;
					if( module_contains_trace_address(m,module_addr) ) {
						if( !module_is_call_return(m,module_addr) ) break; // a stale word, not a frame
						if( out && count == size ) {
							stack_ptr = stack_top;
							break;
						}
						if( m->jit_debug && module_addr >= m->jit_code && module_addr < (void*)((char*)m->jit_code + m->codesize) ) {
							int s = m->jit_debug[0].start;
							code += s;
							code_size -= s;
							if( module_addr < (void*)code || module_addr >= (void*)(code + code_size) ) continue;
						}
						if( out )
							out[count++] = module_addr;
						else
							count++;
						break;
					}
				}
			}
		}
	}
	return count;
}

int hl_module_capture_stack_range( void *stack_top, void **stack_ptr, void **out, int size ) {
	int module_count;
	hl_module **modules = hl_module_registry_snapshot(&module_count);
	int count = hl_module_capture_stack_range_snapshot(modules,module_count,stack_top,stack_ptr,out,size);
	hl_module_registry_snapshot_free(modules,module_count);
	return count;
}

/** Whether `lr` is a return address into JIT code that should be reported (same rule the stack scanner applies). */
static bool module_reportable_address( hl_module **modules, int module_count, void *lr ) {
	for(int i=0;i<module_count;i++) {
		hl_module *m = modules[i];
		if( !module_contains_trace_address(m,lr) ) continue;
		if( m->jit_debug && lr >= m->jit_code && lr < (void*)((char*)m->jit_code + m->codesize) ) {
			unsigned char *code = (unsigned char *)m->jit_code + m->jit_debug[0].start;
			int code_size = m->codesize - m->jit_debug[0].start;
			if( lr < (void*)code || lr >= (void*)(code + code_size) ) continue;
		}
		return true;
	}
	return false;
}

/** Whether `lr` is a reportable JIT return address that follows a call: what a real frame record holds. */
static bool module_reportable_call_return( hl_module **modules, int module_count, void *lr ) {
	if( !module_reportable_address(modules,module_count,lr) ) return false;
	for(int i=0;i<module_count;i++)
		if( module_contains_address(modules[i],lr) ) return module_is_call_return(modules[i],lr);
	return false;
}

/** How far, in words, a capture looks for the next frame after native code, instead of reading the whole stack. */
#define CAPTURE_RESYNC_WORDS 8192

/** The first frame record (saved frame pointer, then a JIT return address) at or above `from`, or NULL. */
static void **module_find_frame_record( hl_module **modules, int module_count, void **from, void *stack_top ) {
	void **end = from + CAPTURE_RESYNC_WORDS;
	if( end > (void**)stack_top - 1 ) end = (void**)stack_top - 1;
	for(void **q=from; q<end; q++) {
		void *saved = q[0];
		if( saved > (void*)q && saved < stack_top && ((uintptr_t)saved & (sizeof(void*)-1)) == 0 && module_reportable_call_return(modules,module_count,q[1]) )
			return q;
	}
	return NULL;
}

/*
	Captures the frames of a thread that was stopped by the profiler, from the registers it stopped with.

	The scan in hl_module_capture_stack_range reads every word of the stack, which for a deep UI build is tens of
	kilobytes while the thread is held stopped, and it reports stale (frame, return address) pairs left behind by calls
	that already returned. JIT functions keep a frame-pointer chain, so the live frames are found by following it.

	Every return address on the chain is captured, with its kind in `kinds`: a JIT frame, or a native candidate that the
	caller checks is code once the thread runs again (the check may take the loader lock, which the stopped thread could
	hold). Native code built with -fno-omit-frame-pointer keeps the chain, so its frames between two JIT frames appear.
	Native code built without may use the register for something else; a chain that breaks there is continued from the
	nearest JIT frame record found just above, a short, bounded read because native frames are small, and the frames
	skipped are marked with one gap.
*/
int hl_module_capture_stack_from_frame( hl_module **modules, int module_count, void *stack_top, void **stack_ptr, void **frame_ptr, void **out, unsigned char *kinds, int size ) {
	int count = 0;
	void **fp = NULL;
	bool usable = frame_ptr && frame_ptr >= stack_ptr && (void*)frame_ptr < stack_top && ((uintptr_t)frame_ptr & (sizeof(void*)-1)) == 0
		&& (frame_ptr[0] == NULL || (frame_ptr[0] > (void*)frame_ptr && frame_ptr[0] <= stack_top));
	{
		// In JIT code the register is the frame pointer. Stopped in native code. If it keeps frame pointers, the register still heads a chain whose first record returns
		// into the JIT function that called it. If not, the register is the JIT caller's own (that one frame is then
		// missing) or something unrelated, in which case only a real frame record further up is trusted. Guessing the
		// caller from return addresses left on the stack is worse than missing it: the JIT does not clear its frames, and
		// their stale contents name functions that are not running.
		fp = usable ? frame_ptr : module_find_frame_record(modules,module_count,stack_ptr,stack_top);
	}
	while( fp && (void*)(fp + 2) <= stack_top && count < size ) {
		void *lr = fp[1];
		void *next_fp = fp[0];
		if( lr ) {
			out[count] = lr;
			kinds[count] = module_reportable_address(modules,module_count,lr) ? HL_CAPTURE_JIT : HL_CAPTURE_NATIVE;
			count++;
		}
		if( next_fp == NULL || next_fp >= stack_top ) break; // the outermost frame
		if( next_fp <= (void*)fp || ((uintptr_t)next_fp & (sizeof(void*)-1)) != 0 ) {
			fp = module_find_frame_record(modules,module_count,fp + 2,stack_top);
			if( fp && count < size ) {
				out[count] = NULL;
				kinds[count] = HL_CAPTURE_GAP;
				count++;
			}
		} else
			fp = (void**)next_fp;
	}
	return count;
}

static int module_capture_stack( void **stack, int size ) {
#ifdef WIN64_UNWIND_TABLES
	CONTEXT context;
	int module_count;
	hl_module **modules = hl_module_registry_snapshot(&module_count);
	RtlCaptureContext(&context);
	int count = 0;
	while(true) {
		DWORD64 base;
		DWORD64 ip = context.Rip;
		PRUNTIME_FUNCTION fn_entry = RtlLookupFunctionEntry(ip, &base, NULL);
		if (!fn_entry) {
			break;
		}
		void *module_addr = (void*)ip;
		for(int i=0;i<module_count;i++) {
			hl_module *m = modules[i];
			if( module_contains_trace_address(m,module_addr) ) {
				if( stack && count == size )
					break;
				if( stack )
					stack[count++] = module_addr;
				else
					count++;
				break;
			}
		}

		if (stack && count == size) {
			break;
		}

		void* handler_data;
		ULONG64 establisher_frame;
		RtlVirtualUnwind(0, base, ip, fn_entry, &context, &handler_data, &establisher_frame, NULL);
		if (context.Rip == 0) {
			break;
		}
	}
	hl_module_registry_snapshot_free(modules,module_count);
	return count;
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
	// Every JIT function keeps a standard frame-pointer chain for its whole body
	// (ENTER/RET in jit_regs.c: [fp+0] = saved fp, [fp+HL_WSIZE] = return address,
	// the same layout x86-64's rbp and AArch64's x29/x30 frame record already use).
	// Walking that chain finds exactly the live frames. A raw stack scan is
	// unreliable in comparison: a stale (frame, return-address) pair left behind by
	// a sibling call that has already returned can still look like a live frame,
	// and so can a callee-saved register spill.
	//
	// The chain can still run into a native frame this convention doesn't cover -
	// C code built without frame pointers, most likely - in which case `next_fp`
	// stops looking like a plausible frame pointer. Recover any further JIT frames
	// with a best-effort scan of the remaining range instead of stopping short;
	// only that tail is approximate, not the frames already found by the chain.
	void *stack_top = hl_get_thread()->stack_top;
	void **fp = (void **)__builtin_frame_address(0);
	int module_count;
	hl_module **modules = hl_module_registry_snapshot(&module_count);
	int count = 0;
	while( fp && (void *)fp < stack_top ) {
		void *lr = fp[1];
		void *next_fp = fp[0];
		for(int i=0;i<module_count;i++) {
			hl_module *m = modules[i];
			if( !module_contains_trace_address(m,lr) ) continue;
			// Patch entries are outside jit_code and have no opcode map. For
			// normal JIT code, keep the special support-code prologue out of
			// the reported range just as the stack scanner does.
			if( m->jit_debug && lr >= m->jit_code && lr < (void*)((char*)m->jit_code + m->codesize) ) {
				unsigned char *code = m->jit_code + m->jit_debug[0].start;
				int code_size = m->codesize - m->jit_debug[0].start;
				if( lr < (void *)code || lr >= (void *)(code + code_size) ) continue;
			}
			if( stack ) {
				if( count == size ) {
					hl_module_registry_snapshot_free(modules,module_count);
					return count;
				}
				stack[count] = lr;
			}
			count++;
			break;
		}
		if( next_fp == NULL ) break; // a clean, ordinary end of the chain
		if( next_fp <= (void *)fp || next_fp >= stack_top ) {
			// The chain looks broken rather than finished: fall back to scanning
			// the rest of the stack for any further JIT frames.
			hl_module_registry_snapshot_free(modules,module_count);
			if( stack && count == size ) return count;
			return count + hl_module_capture_stack_range(stack_top, fp + 2, stack ? stack + count : NULL, stack ? size - count : 0);
		}
		fp = (void **)next_fp;
	}
	hl_module_registry_snapshot_free(modules,module_count);
	return count;
#else
	return hl_module_capture_stack_range(hl_get_thread()->stack_top, (void**)&stack, stack, size);
#endif
}

bool hl_module_is_jit_code( void *addr ) {
	int module_count;
	hl_module **modules = hl_module_registry_snapshot(&module_count);
	bool found = false;
	for(int i=0;i<module_count;i++) {
		hl_module *m = modules[i];
		if( module_contains_trace_address(m,addr) ) {
			found = true;
			break;
		}
	}
	hl_module_registry_snapshot_free(modules,module_count);
	return found;
}

static bool module_capture_break_context( void **rip, void **regs ) {
#ifdef WIN64_UNWIND_TABLES
	CONTEXT c;
	RtlCaptureContext(&c);
	while( !hl_module_is_jit_code((void*)c.Rip) ) {
		DWORD64 base;
		PRUNTIME_FUNCTION fn_entry = RtlLookupFunctionEntry(c.Rip, &base, NULL);
		if( !fn_entry ) return false;
		void *handler_data;
		ULONG64 establisher_frame;
		RtlVirtualUnwind(0, base, c.Rip, fn_entry, &c, &handler_data, &establisher_frame, NULL);
		if( c.Rip == 0 ) return false;
	}
	*rip = (void*)c.Rip;
	regs[0] = (void*)c.Rax; regs[1] = (void*)c.Rcx; regs[2] = (void*)c.Rdx; regs[3] = (void*)c.Rbx;
	regs[4] = (void*)c.Rsp; regs[5] = (void*)c.Rbp; regs[6] = (void*)c.Rsi; regs[7] = (void*)c.Rdi;
	regs[8] = (void*)c.R8; regs[9] = (void*)c.R9; regs[10] = (void*)c.R10; regs[11] = (void*)c.R11;
	regs[12] = (void*)c.R12; regs[13] = (void*)c.R13; regs[14] = (void*)c.R14; regs[15] = (void*)c.R15;
	for(int i=0;i<16;i++)
		regs[16+i] = (void*)((M128A*)&c.Xmm0)[i].Low;
	return true;
#else
	return false;
#endif
}

static void hl_module_types_dump( void (*fdump)( void *, int) ) {
	int ntypes = 0;
	int i, j, fcount = 0;
	int module_count;
	hl_module **modules = hl_module_registry_snapshot(&module_count);
	for(i=0;i<module_count;i++)
		ntypes += modules[i]->code->ntypes;
	fdump(&ntypes,4);
	for(i=0;i<module_count;i++) {
		hl_module *m = modules[i];
		for(j=0;j<m->code->ntypes;j++) {
			hl_type *t = m->code->types + j;
			fdump(&t,sizeof(void*));
			if( t->kind == HFUN ) fcount++;
		}
	}
	fdump(&fcount,4);
	for(i=0;i<module_count;i++) {
		hl_module *m = modules[i];
		for(j=0;j<m->code->ntypes;j++) {
			hl_type *t = m->code->types + j;
			if( t->kind == HFUN ) {
				hl_type *ct = (hl_type*)&t->fun->closure_type;
				fdump(&ct,sizeof(void*));
			}
		}
	}
	hl_module_registry_snapshot_free(modules,module_count);
}

/* Function slots: the loaded functions and natives, then the slots reserved for functions that patches add. */
static int module_slot_capacity( hl_code *c ) {
	return (c->functions_capacity > c->nfunctions ? c->functions_capacity : c->nfunctions) + c->nnatives;
}

hl_module *hl_module_alloc( hl_code *c ) {
	int i;
	int gsize = 0;
	hl_module *m = (hl_module*)malloc(sizeof(hl_module));
	if( m == NULL )
		return NULL;
	memset(m,0,sizeof(hl_module));
	m->code = c;
	m->globals_indexes = (int*)malloc(sizeof(int)*c->nglobals);
	if( m->globals_indexes == NULL ) {
		hl_module_free_shutdown(m);
		return NULL;
	}
	for(i=0;i<c->nglobals;i++) {
		gsize += hl_pad_size(gsize, c->globals[i]);
		m->globals_indexes[i] = gsize;
		gsize += hl_type_size(c->globals[i]);
	}
	m->globals_size = gsize;
	m->globals_data = (unsigned char*)malloc(gsize);
	if( m->globals_data == NULL ) {
		hl_module_free_shutdown(m);
		return NULL;
	}
	memset(m->globals_data,0,gsize);
	m->native_noreturn = (unsigned char*)calloc(c->nnatives ? c->nnatives : 1,1);
	m->functions_ptrs = (void**)calloc(module_slot_capacity(c),sizeof(void*));
	m->patch_owners = (hl_patch_code**)calloc(module_slot_capacity(c),sizeof(hl_patch_code*));
	m->functions_indexes = (int*)malloc(sizeof(int)*module_slot_capacity(c));
	m->ctx.functions_types = (hl_type**)calloc(module_slot_capacity(c),sizeof(void*));
	if( m->native_noreturn == NULL || m->functions_ptrs == NULL || m->functions_indexes == NULL || m->ctx.functions_types == NULL || m->patch_owners == NULL ) {
		hl_module_free_shutdown(m);
		return NULL;
	}
	memset(m->functions_indexes,0xFF,sizeof(int)*module_slot_capacity(c));
	hl_alloc_init(&m->ctx.alloc);
	m->ctx.functions_ptrs = m->functions_ptrs;
	m->revision = 1;
	return m;
}

static void null_function() {
	hl_error_kind(HL_ERROR_NULL_ACCESS, "Null function ptr");
}

static bool module_init_patch_entries( hl_module *m ) {
	int count = module_slot_capacity(m->code);
	int stride = HL_JIT_PATCH_ENTRY_STRIDE;
	m->patch_targets = (void**)calloc(count,sizeof(void*));
	m->patch_origin = (void**)calloc(count,sizeof(void*));
	m->patch_entry_code_size = count * stride;
	m->patch_entry_code = hl_alloc_executable_memory(m->patch_entry_code_size);
	if( m->patch_targets == NULL || m->patch_origin == NULL || m->patch_entry_code == NULL ) return false;
	hl_jit_write_begin_range(m->patch_entry_code,m->patch_entry_code_size);
	memset(m->patch_entry_code,0xCC,m->patch_entry_code_size);
	for(int i=0;i<m->code->nfunctions;i++) {
		int slot = m->code->functions[i].findex;
		void *target = m->functions_ptrs[slot];
		void *entry = (unsigned char*)m->patch_entry_code + slot * stride;
		m->patch_targets[slot] = target;
		m->patch_origin[slot] = target;
		hl_jit_patch_method(entry,m->patch_targets + slot);
		m->functions_ptrs[slot] = entry;
	}
	// Slots for functions a patch adds get their entries now, so code can call them once the patch publishes a target.
	for(int slot=m->code->nfunctions+m->code->nnatives;slot<count;slot++) {
		void *entry = (unsigned char*)m->patch_entry_code + slot * stride;
		hl_jit_patch_method(entry,m->patch_targets + slot);
		m->functions_ptrs[slot] = entry;
	}
	hl_jit_write_end_range(m->patch_entry_code,m->patch_entry_code_size);
	return true;
}

void hl_module_redirect_slot( hl_module *m, int slot, void *code ) {
	if( m->patch_targets == NULL ) {
		// Without stubs the function's own entry is the only thing to redirect, and the table is what closures read.
		hl_jit_patch_method(m->functions_ptrs[slot],m->functions_ptrs + slot);
		m->functions_ptrs[slot] = code;
		return;
	}
	void *origin = m->patch_origin ? m->patch_origin[slot] : NULL;
	bool first = origin != NULL && m->patch_targets[slot] == origin;
	// The stub jumps to patch_targets[slot], which still holds the original entry until now: store the new code before
	// the entry starts jumping to the stub, or a caller would loop between the two.
	m->patch_targets[slot] = code;
	if( origin == NULL ) return; // a slot only patches add: nothing but the stub ever reached it
	// Everything that reaches the original entry (bytecode calls, static closures, prototypes) now follows the new code.
#	ifdef HL_JIT_DIRECT_PATCHABLE_CALLS
	// The entry jumps straight to the code when it is within reach, saving the hop through the stub, and to the stub
	// when it is not.
	void *stub = (unsigned char*)m->patch_entry_code + slot * HL_JIT_PATCH_ENTRY_STRIDE;
	if( hl_jit_patch_entry_jump(origin,code) || hl_jit_patch_entry_jump(origin,stub) ) return;
	// Neither is in reach. An earlier patch may have pointed the entry straight at its own code, which is freed once
	// nothing uses it, so from now on the entry must read patch_targets, whatever patch came before.
	(void)first;
	hl_jit_patch_method(origin,m->patch_targets + slot);
#	else
	if( first ) hl_jit_patch_method(origin,m->patch_targets + slot);
#	endif
}

bool hl_module_patch_entry_origin_snapshot( hl_module **modules, int module_count, void *pc, void **origin ) {
	bool found = false;
	for(int i=0;i<module_count&&!found;i++) {
		hl_module *m = modules[i];
		unsigned char *stubs = (unsigned char*)m->patch_entry_code;
		if( stubs == NULL || m->patch_origin == NULL || (unsigned char*)pc < stubs || (unsigned char*)pc >= stubs + m->patch_entry_code_size ) continue;
		void *entry = m->patch_origin[((unsigned char*)pc - stubs) / HL_JIT_PATCH_ENTRY_STRIDE];
		if( entry == NULL ) continue;
		*origin = entry;
		found = true;
	}
	return found;
}

bool hl_module_patch_entry_origin( void *pc, void **origin ) {
	int module_count;
	hl_module **modules = hl_module_registry_snapshot(&module_count);
	bool found = hl_module_patch_entry_origin_snapshot(modules,module_count,pc,origin);
	hl_module_registry_snapshot_free(modules,module_count);
	return found;
}

bool hl_module_is_patch_entry_code( void *pc ) {
	int module_count;
	hl_module **modules = hl_module_registry_snapshot(&module_count);
	bool found = false;
	for(int i=0;i<module_count&&!found;i++) {
		unsigned char *stubs = (unsigned char*)modules[i]->patch_entry_code;
		if( stubs != NULL && (unsigned char*)pc >= stubs && (unsigned char*)pc < stubs + modules[i]->patch_entry_code_size )
			found = true;
	}
	hl_module_registry_snapshot_free(modules,module_count);
	return found;
}

static void append_fields( char **p, hl_type *t );

static void append_type( char **p, hl_type *t ) {
	*(*p)++ = TYPE_STR[t->kind];
	switch( t->kind ) {
	case HFUN:
		{
			int i;
			for(i=0;i<t->fun->nargs;i++)
				append_type(p,t->fun->args[i]);
			*(*p)++ = '_';
			append_type(p,t->fun->ret);
			break;
		}
	case HREF:
	case HNULL:
		append_type(p,t->tparam);
		break;
	case HOBJ:
		// A String is `_STRING`.
		if( hl_is_string_type(t) ) {
			append_type(p,&hlt_bytes);
			append_type(p,&hlt_i32);
		} else
			append_fields(p, t);
		*(*p)++ = '_';
		break;
	case HABSTRACT:
		*p += utostr(*p,100,t->abs_name);
		*(*p)++ = '_';
		break;
	default:
		break;
	}
}

static void append_fields( char **p, hl_type *t ) {
	int i;
	if( t->obj->super )
		append_fields(p, t->obj->super);
	for(i=0;i<t->obj->nfields;i++)
		append_type(p,t->obj->fields[i].t);
}

#define DISABLED_LIB_PTR ((void*)(int_val)2)

// A native library loaded: the collector learns whether its stores take the write barrier (gc_write.h).
static void *library_loaded( const char *name, void *h ) {
	if( h != NULL ) hl_gc_native_library(name,dlsym(h,"hl_gc_barrier_stores") != NULL);
	return h;
}

static void *resolve_library( const char *lib, bool is_opt ) {
	char tmp[256];
	void *h;

#	ifndef HL_CONSOLE
	static char *DISABLED_LIBS = NULL;
	if( !DISABLED_LIBS ) {
		DISABLED_LIBS = getenv("HL_DISABLED_LIBS");
		if( !DISABLED_LIBS ) DISABLED_LIBS = "";
	}
	char *disPart = strstr(DISABLED_LIBS, lib);
	if( disPart ) {
		disPart += strlen(lib);
		if( *disPart == 0 || *disPart == ',' )
			return DISABLED_LIB_PTR;
	}
#	endif

	if( strcmp(lib,"builtin") == 0 ) {
		// The host program's own natives: declared as a library's are, by a symbol the program exports.
		h = dlopen(NULL,RTLD_LAZY);
		if( h != NULL && dlsym(h,"hl_gc_barrier_stores") == NULL ) hl_gc_undeclared_natives();
		return h;
	}

	/* Android packages the Haxeon intrinsics into the host shared library. */
#if defined(HL_ANDROID) && defined(HAXEON_ANDROID_HOST)
	if( strcmp(lib,"haxeon_runtime") == 0 )
		return RTLD_DEFAULT;
#endif

	/* A VM built with the Haxeon runtime compiled in resolves its natives from the executable. */
#ifdef HAXEON_EMBEDDED_RUNTIME
	if( strcmp(lib,"haxeon_runtime") == 0 )
		return dlopen(NULL,RTLD_LAZY);
#endif

	/* A VM with libhl compiled in has the `std` primitives itself. */
#ifdef HL_LIBHL_IN_VM
	if( strcmp(lib,"std") == 0 )
		return dlopen(NULL,RTLD_LAZY);
#endif

	if( strcmp(lib,"std") == 0 ) {
#	ifdef HL_WIN
#		ifdef HL_64
		h = dlopen("libhl64.dll",RTLD_LAZY);
		if( h == NULL ) h = dlopen("libhl.dll",RTLD_LAZY);
#		else
		h = dlopen("libhl.dll",RTLD_LAZY);
#		endif
		if( h == NULL && !is_opt ) hl_fatal1("Failed to load library %s","libhl.dll");
		return h;
#	else
		return RTLD_DEFAULT;
#	endif
	}

	strcpy(tmp,lib);

#	ifdef HL_64
	strcpy(tmp+strlen(lib),"64.hdll");
	h = dlopen(tmp,RTLD_LAZY);
	if( h != NULL ) return library_loaded(tmp,h);
#	endif

	strcpy(tmp+strlen(lib),".hdll");
	h = dlopen(tmp,RTLD_LAZY);
	if( h == NULL && !is_opt )
		hl_fatal2("Failed to load library %s (%s)",tmp,dlerror());
	return library_loaded(tmp,h);
}

/*
	The library of a plain C function (HL_PLAIN_C_LIBRARY), by the platform's name for a shared library: a name with no path
	or extension is lib<name>.so, lib<name>.dylib or <name>.dll, anything else a path. A library given by an absolute path on
	Windows loads the libraries it depends on from its own directory, as a native package places them beside it.

	A library or function that does not load fails the first call to it, not the start: a program may carry C functions of a
	library it never calls where that library is missing. The first failure is what such a call reports.
*/
static char c_load_failure[512];

static void unloaded_c_function() {
	hl_error("%s",hl_to_utf16(c_load_failure));
}

static void record_c_load_failure( const char *format, const char *a, const char *b ) {
	if( c_load_failure[0] == 0 ) snprintf(c_load_failure,sizeof(c_load_failure),format,a,b);
}

static void *resolve_c_library( const char *lib ) {
	char tmp[256];
	void *h;
	if( strchr(lib,'/') || strchr(lib,'\\') || strchr(lib,'.') ) {
		if( strlen(lib) >= sizeof(tmp) ) hl_fatal1("Library path too long: %s",lib);
		strcpy(tmp,lib);
	} else {
#	if defined(HL_WIN)
		const char *prefix = "", *suffix = ".dll";
#	elif defined(HL_MAC)
		const char *prefix = "lib", *suffix = ".dylib";
#	else
		const char *prefix = "lib", *suffix = ".so";
#	endif
		if( strlen(prefix) + strlen(lib) + strlen(suffix) >= sizeof(tmp) ) hl_fatal1("Library name too long: %s",lib);
		strcpy(tmp,prefix);
		strcat(tmp,lib);
		strcat(tmp,suffix);
	}
#	ifdef HL_WIN
	bool absolute = (tmp[0] != 0 && tmp[1] == ':') || (tmp[0] == '\\' && tmp[1] == '\\');
	h = hl_dlopen(tmp,absolute ? LOAD_WITH_ALTERED_SEARCH_PATH : 0);
#	else
	h = dlopen(tmp,RTLD_NOW | RTLD_LOCAL);
#	endif
	if( h == NULL )
		record_c_load_failure("Failed to load library %s (%s)",tmp,dlerror());
	return h;
}

static void disabled_primitive() {
	hl_error("This library primitive has been disabled");
}

static void hl_module_init_indexes( hl_module *m ) {
	int i;
	for(i=0;i<m->code->nfunctions;i++) {
		hl_function *f = m->code->functions + i;
		m->functions_indexes[f->findex] = i;
		m->ctx.functions_types[f->findex] = f->type;
	}
	for(i=0;i<m->code->nnatives;i++) {
		hl_native *n = m->code->natives + i;
		m->functions_indexes[n->findex] = i + m->code->nfunctions;
		m->ctx.functions_types[n->findex] = n->t;
	}
	for(i=0;i<m->code->ntypes;i++) {
		hl_type *t = m->code->types + i;
		switch( t->kind ) {
		case HOBJ:
		case HSTRUCT:
			t->obj->m = &m->ctx;
			t->obj->global_value = ((int)(int_val)t->obj->global_value) ? (void**)(int_val)(m->globals_data + m->globals_indexes[(int)(int_val)t->obj->global_value-1]) : NULL;
			{
				int j;
				for(j=0;j<t->obj->nproto;j++) {
					hl_obj_proto *p = t->obj->proto + j;
					hl_function *f = m->code->functions + m->functions_indexes[p->findex];
					f->obj = t->obj;
					f->field.name = p->name;
				}
				for(j=0;j<t->obj->nbindings;j++) {
					int fid = t->obj->bindings[j<<1];
					int mid = t->obj->bindings[(j<<1)|1];
					hl_obj_field *of = hl_obj_field_fetch(t,fid);
					switch( of->t->kind ) {
					case HFUN:
					case HDYN:
						{
							hl_function *f = m->code->functions + m->functions_indexes[mid];
							f->obj = t->obj;
							f->field.name = of->name;
						}
						break;
					default:
						break;
					}
				}
			}
			break;
		case HENUMTAG: {
			hl_type_enum_tag *et = t->tenumtag;
			if( et->boxed_type->kind != HENUM || et->boxed_type->tenum->nconstructs != et->ncases )
				hl_fatal("Invalid scalar enum descriptor");
			et->cache_slots = hl_malloc(&m->code->alloc,sizeof(void**)*et->ncases);
			for(int k=0;k<et->ncases;k++) {
				int g = et->cache_globals[k];
				if( et->boxed_type->tenum->constructs[k].nparams != 0 || g < 0 || g >= m->code->nglobals
					|| !hl_same_type(m->code->globals[g],et->boxed_type) ) hl_fatal("Invalid scalar enum case global");
				et->cache_slots[k] = (void**)(m->globals_data + m->globals_indexes[g]);
			}
			break;
		}
		case HENUM:
			hl_init_enum(t,&m->ctx);
			t->tenum->global_value = ((int)(int_val)t->tenum->global_value) ? (void**)(int_val)(m->globals_data + m->globals_indexes[(int)(int_val)t->tenum->global_value-1]) : NULL;
			break;
		case HVIRTUAL:
			hl_init_virtual(t,&m->ctx);
			break;
		default:
			break;
		}
	}
	for(i=0;i<m->code->nfunctions;i++) {
		int k;
		hl_function *f = m->code->functions + i;
		hl_function *real_f = f;
		while( real_f && !real_f->obj ) real_f = real_f->field.ref;
		if( real_f == NULL ) continue;
		for(k=0;k<f->nops;k++) {
			hl_opcode *op = f->ops + k;
			switch( op->op ) {
			case OCall0:
			case OCall1:
			case OCall2:
			case OCall3:
			case OCall4:
			case OCallN:
			case OStaticClosure:
			case OInstanceClosure:
				if( m->functions_indexes[op->p2] < m->code->nfunctions ) {
					hl_function *floc = m->code->functions + m->functions_indexes[op->p2];
					if( floc->obj ) continue;
					floc->field.ref = real_f;
					floc->ref = real_f->ref++;
				}
				break;
			default:
				break;
			}
		}
	}

	static hl_type_obj obj_entry = {0};
	hl_function *fent = m->code->functions + m->functions_indexes[m->code->entrypoint];
	obj_entry.name = USTR("");
	fent->obj = &obj_entry;
	fent->field.name = USTR("init");
}

#ifdef HL_VTUNE
#include <jitprofiling.h>
#define VTUNE_OFFSET(dbg,j)	((int)(dbg->large ? ((int*)dbg->offsets)[j] : ((unsigned short*)dbg->offsets)[j]))
h_bool hl_module_init_vtune( hl_module *m ) {
	int i;
	if( !iJIT_IsProfilingActive() || m->jit_debug == NULL )
		return false;
	if( m->vtune_method_ids == NULL ) {
		m->vtune_method_ids = (unsigned int*)calloc(m->code->nfunctions,sizeof(unsigned int));
		if( m->vtune_method_ids == NULL ) return false;
	}
	for(i=0;i<m->code->nfunctions;i++) {
		hl_function *f = m->code->functions + i;
		void *faddr = m->functions_ptrs[f->findex];
		hl_debug_infos *dbg = m->jit_debug + i;

		iJIT_Method_Load jm = {0};
		char out[256];
		if( dbg->offsets == NULL ) continue;
		if( m->vtune_method_ids[i] != 0 ) continue;
		jm.method_id = iJIT_GetNewMethodID();
		m->vtune_method_ids[i] = jm.method_id;
		if( f->obj ) {
			jm.class_file_name = hl_to_utf8(f->obj->name);
			jm.method_name = hl_to_utf8(f->field.name);
		} else if( f->field.ref ) {
			jm.class_file_name = hl_to_utf8(f->field.ref->obj->name);
			jm.method_name = hl_to_utf8(f->field.ref->field.name);
		} else {
			sprintf(out,"fun$%d", f->findex);
			jm.method_name = out;
		}
		jm.method_load_address = faddr;
		jm.method_size = VTUNE_OFFSET(dbg,f->nops);

		int j;
		int file, first;
		if( !hl_function_position(m->code,f,0,&file,&first) ) continue;
		int curline = -1;
		LineNumberInfo *lines = (LineNumberInfo*)malloc(sizeof(LineNumberInfo)*f->nops);
		int nlines = 0;
		jm.source_file_name = m->code->debugfiles[file];
		for(j=0;j<f->nops;j++) {
			int file2, line;
			if( !hl_function_position(m->code,f,j,&file2,&line) || file2 != file || line == curline ) continue;
			if( nlines ) lines[nlines-1].Offset = VTUNE_OFFSET(dbg,j);
			lines[nlines].LineNumber = line;
			curline = line;
			nlines++;
		}
		if( nlines ) lines[nlines-1].Offset = jm.method_size;
		if( nlines && jm.method_size ) {
			jm.line_number_table = lines;
			jm.line_number_size = nlines;
		}
		iJIT_NotifyEvent(iJVM_EVENT_TYPE_METHOD_LOAD_FINISHED,(void*)&jm);
		free(lines);
	}
	return true;
}

static void hl_module_free_vtune( hl_module *m ) {
	if( m->vtune_method_ids == NULL ) return;
	for(int i=0;i<m->code->nfunctions;i++) {
		if( m->vtune_method_ids[i] == 0 ) continue;
		iJIT_Method_Load jm = {0};
		jm.method_id = m->vtune_method_ids[i];
		iJIT_NotifyEvent(iJVM_EVENT_TYPE_METHOD_UNLOAD_START,(void*)&jm);
	}
	free(m->vtune_method_ids);
	m->vtune_method_ids = NULL;
}
static void modules_init_vtune() {
	int count;
	hl_module **modules = hl_module_registry_snapshot(&count);
	for(int i=0;i<count;i++) hl_module_init_vtune(modules[i]);
	hl_module_registry_snapshot_free(modules,count);
}
#endif

// Points native `i` at the C function its registration gives, whose signature must be the module's.
static void register_native( hl_module *m, int i, hl_native_registration registration ) {
	char tmp[256];
	const char *sign;
	char *p = tmp;
	hl_native *n = m->code->natives + i;
	m->functions_ptrs[n->findex] = registration(&sign);
	append_type(&p,n->t);
	*p++ = 0;
	if( sign ) {
		int slen = (int)strlen(sign);
		if( slen && sign[slen-1] == *HL_CALLB ) {
			hl_jit_tag_callback(m->functions_ptrs[n->findex]);
			slen--;
		}
		if( slen != (int)strlen(tmp) || memcmp(sign,tmp,slen) != 0 )
			hl_fatal4("Invalid signature for function %s@%s : %s required but %s found in hdll",n->lib,n->name,tmp,sign);
	}
}

/*
	Points each native of the module at its C function. `linked`, unless NULL, has for each native, by position, the
	registration function (`hlp_NAME`) the program links, or NULL for one to find by name in its library.
*/
static void hl_module_init_natives( hl_module *m, const hl_native_registration *linked ) {
	char tmp[256];
	int i;
	void *libHandler = NULL;
	const char *curlib = NULL;
	for(i=0;i<m->code->nnatives;i++) {
		hl_native *n = m->code->natives + i;
		const char *lib = n->lib;
		bool is_opt = *lib == '?';
		// A plain C function (HL_PLAIN_C_LIBRARY): its own symbol, typed by the bytecode's signature, with no hlp_ registration.
		bool is_c = *lib == HL_PLAIN_C_LIBRARY;
		void *f;
		if( linked != NULL && linked[i] != NULL ) {
			// `native_noreturn` stays unset: only the JIT reads it, and it has no code to compile here.
			register_native(m,i,linked[i]);
			continue;
		}
		if( is_opt || is_c ) lib++;
		if( curlib != lib ) {
			curlib = lib;
			libHandler = is_c ? resolve_c_library(lib) : resolve_library(lib, is_opt);
		}
		if( is_c ) {
			f = libHandler == NULL ? NULL : dlsym(libHandler,n->name);
			if( f == NULL ) {
				if( libHandler != NULL ) record_c_load_failure("Failed to load function %s@%s",lib,n->name);
				f = unloaded_c_function;
			}
			m->functions_ptrs[n->findex] = f;
			continue;
		}
		if( libHandler == DISABLED_LIB_PTR ) {
			m->functions_ptrs[n->findex] = disabled_primitive;
			continue;
		}
		strcpy(tmp,"hlp_");
		strcpy(tmp + 4,n->name);
		f = dlsym(libHandler,tmp);
		if( f == NULL ) {
			if( is_opt ) {
				m->functions_ptrs[n->findex] = hl_prim_not_loaded;
				continue;
			}
			hl_fatal2("Failed to load function %s@%s",n->lib,n->name);
		}
		strcpy(tmp,"hlnr_");
		strcpy(tmp + 5,n->name);
		m->native_noreturn[i] = dlsym(libHandler,tmp) != NULL;
		register_native(m,i,(hl_native_registration)f);
	}
}

vdynamic *hl_module_build_constant( hl_module *m, hl_code *code, hl_constant *c ) {
	hl_type *t = code->globals[c->global];
	hl_runtime_obj *rt;
	vdynamic **global = (vdynamic**)(m->globals_data + m->globals_indexes[c->global]);
	vdynamic *v = NULL;
	switch (t->kind) {
	case HOBJ:
	case HSTRUCT:
		rt = hl_get_obj_rt(t);
		v = (vdynamic*)hl_malloc(&m->ctx.alloc,rt->size);
		// Fields the constant does not list (a String's cached hash) start at zero, as in an allocated object.
		memset(v,0,rt->size);
		v->t = t;
		{
			bool is_string = hl_is_string_type(t);
			for(int i=0;i<c->nfields;i++) {
				int idx = c->fields[i];
				hl_type *ft = t->obj->fields[i].t;
				void *addr = (char*)v + rt->fields_indexes[i];
				switch (ft->kind) {
				case HI32:
					*(int*)addr = code->ints[idx];
					break;
				case HBOOL:
					*(bool*)addr = idx != 0;
					break;
				case HF64:
					*(double*)addr = code->floats[idx];
					break;
				case HBYTES:
					*(const void**)addr = (is_string && i == 0) ? (const void*)code->strings[idx] : (const void*)hl_get_ustring(code, idx);
					break;
				case HTYPE:
					*(hl_type**)addr = code->types + idx;
					break;
				default:
					*(void**)addr = *(void**)(m->globals_data + m->globals_indexes[idx]);
					break;
				}
			}
		}
		break;
	default:
		hl_fatal("assert");
	}
	*global = v;
	return v;
}

/*
	Sets the module's globals from `first` on, whose memory is zero: builds the constants, then roots the others for the
	collector. A constant is the module's own memory and is never assigned, so it needs no root, and most globals are constants.
*/
static void module_init_globals( hl_module *m, int first ) {
	int i;
	hl_code *code = m->code;
	for(i=0;i<code->nconstants;i++)
		if( code->constants[i].global >= first )
			hl_module_build_constant(m, code, code->constants + i);
	// Registered in one call: a program has thousands of globals, each of which would otherwise take the collector's lock.
	void ***roots = code->nglobals > first ? (void***)malloc(sizeof(void**)*(code->nglobals - first)) : NULL;
	int nroots = 0;
	if( code->nglobals > first && roots == NULL ) hl_fatal("Out of memory");
	for(i=first;i<code->nglobals;i++) {
		hl_type *t = code->globals[i];
		void **global = (void**)(m->globals_data + m->globals_indexes[i]);
		if( !hl_is_ptr(t) || *global != NULL ) continue;
		if( t->kind == HFUN ) *global = null_function;
		roots[nroots++] = global;
	}
	if( nroots > 0 ) hl_add_roots_owner(roots,nroots,m);
	free(roots);
}

/* Room for the String constants that patches add, allocated before the JIT bakes the globals' addresses into code. */
static bool module_reserve_patch_globals( hl_module *m ) {
	hl_code *c = m->code;
	int capacity = c->nglobals + HL_PATCH_GLOBAL_RESERVE;
	int data_capacity = m->globals_size + (int)sizeof(void*) * (HL_PATCH_GLOBAL_RESERVE + 1);
	int *indexes = (int*)malloc(sizeof(int) * capacity);
	unsigned char *data = (unsigned char*)calloc(1, data_capacity);
	hl_type **types = (hl_type**)hl_zalloc(&c->alloc, sizeof(hl_type*) * capacity);
	if( indexes == NULL || data == NULL || types == NULL ) {
		free(indexes);
		free(data);
		return false;
	}
	memcpy(indexes, m->globals_indexes, sizeof(int) * c->nglobals);
	memset(indexes + c->nglobals, 0xFF, sizeof(int) * HL_PATCH_GLOBAL_RESERVE);
	memcpy(data, m->globals_data, m->globals_size);
	memcpy(types, c->globals, sizeof(hl_type*) * c->nglobals);
	free(m->globals_indexes);
	free(m->globals_data);
	m->globals_indexes = indexes;
	m->globals_data = data;
	m->globals_data_capacity = data_capacity;
	c->globals = types;
	c->globals_capacity = capacity;
	return true;
}

static void hl_module_add( hl_module *m ) {
	module_registry_init();
	hl_mutex_acquire(modules_lock);
	hl_module_crash_write_lock();
	hl_module **old_modules = cur_modules;
	hl_module **new_modules = (hl_module**)malloc(sizeof(void*)*(modules_count + 1));
	memcpy(new_modules, old_modules, sizeof(void*)*modules_count);
	new_modules[modules_count] = m;
	m->diagnostics_id = next_diagnostics_id++;
	cur_modules = new_modules;
	modules_count++;
	free(old_modules);
	module_refresh_string_type_locked();
	hl_module_crash_write_unlock();
	hl_mutex_release(modules_lock);
	hl_profile_stream_notify_module(m->diagnostics_id);
}

/* What every module's initialization does before its functions have code: GC ownership, globals, natives and indexes. */
static bool module_init_prepare( hl_module *m, int flags, const hl_native_registration *linked ) {
	int i;
	// Only runtime-owned (patchable) modules are ever retired against their allocations. Their objects live in
	// pages of their own, so counting what a module still holds costs nothing until the module is retired.
	void *gc_owner = (flags & HL_MODULE_PATCHABLE) != 0 ? m : NULL;
	// A type no module owns allocates as its lifetime group (docs/adr/0037); a module's owner wins, as its retirement counts
	// the live blocks of its own pages.
	void **lifetimes = m->code->type_lifetimes;
	for(i=0;i<m->code->ntypes;i++) m->code->types[i].gc_owner = gc_owner ? gc_owner : lifetimes ? lifetimes[i] : NULL;
	if( gc_owner != NULL ) hl_gc_owner_register(gc_owner);
	bool hot_reload = (flags & HL_MODULE_HOT_RELOAD) != 0;
	// expand globals
	if( hot_reload ) {
		int nsize = m->globals_size + HOT_RELOAD_EXTRA_GLOBALS * sizeof(void*);
		int *nindexes = malloc(sizeof(int) * (m->code->nglobals + HOT_RELOAD_EXTRA_GLOBALS));
		memcpy(nindexes,m->globals_indexes,sizeof(int)*m->code->nglobals);
		memset(nindexes + m->code->nglobals,0xFF,HOT_RELOAD_EXTRA_GLOBALS * sizeof(int));
		free(m->globals_indexes);
		free(m->globals_data);
		m->globals_indexes = nindexes;
		m->globals_data = malloc(nsize);
		memset(m->globals_data,0,m->globals_size);
		memset(m->globals_data + m->globals_size,0xFF,HOT_RELOAD_EXTRA_GLOBALS * sizeof(void*));
	}
	else if( (flags & HL_MODULE_PATCHABLE) != 0 && !module_reserve_patch_globals(m) )
		return false;
	// inits
	if( hot_reload ) m->hash = hl_code_hash_alloc(m->code);
	hl_module_init_natives(m,linked);
	hl_module_init_indexes(m);
	module_init_globals(m, 0);
	return true;
}

int hl_module_init( hl_module *m, int flags ) {
	int i;
	jit_ctx *ctx;
	bool hot_reload = (flags & HL_MODULE_HOT_RELOAD) != 0;
	if( !module_init_prepare(m, flags, NULL) )
		return 0;
	m->loaded_type_count = m->code->ntypes;
	m->loaded_debug_file_count = m->code->ndebugfiles;
#	ifdef WIN64_UNWIND_TABLES
	m->unwind_table_size = m->code->nfunctions + 10; // extra space for jit internals
	m->unwind_table = malloc(sizeof(RUNTIME_FUNCTION) * m->unwind_table_size);
	memset(m->unwind_table, 0, sizeof(RUNTIME_FUNCTION) * m->unwind_table_size);
#	endif
	// JIT
	ctx = hl_jit_alloc();
	if( ctx == NULL )
		return 0;
	bool dump = (flags & HL_MODULE_DUMP) != 0;
	m->debug = (flags & HL_MODULE_DEBUG) != 0;
	m->patchable = (flags & HL_MODULE_PATCHABLE) != 0;
	hl_jit_init(ctx, m);
	if( !hl_jit_functions(ctx, m, dump) ) {
		hl_jit_free(ctx, false);
		return 0;
	}
	m->jit_code = hl_jit_code(ctx, m, &m->codesize, &m->jit_debug, NULL);
	if( m->jit_code == NULL ) {
		hl_jit_free(ctx, false);
		return 0;
	}
	for(i=0;i<m->code->nfunctions;i++) {
		hl_function *f = m->code->functions + i;
		m->functions_ptrs[f->findex] = ((unsigned char*)m->jit_code) + ((int_val)m->functions_ptrs[f->findex]);
	}
	if( m->patchable && !module_init_patch_entries(m) ) return 0;
	hl_module_add(m);
	hl_gdb_jit_register(m);
	hl_setup.resolve_symbol = module_resolve_symbol;
	hl_setup.capture_stack = module_capture_stack;
	hl_setup.capture_break_context = module_capture_break_context;
	hl_gc_set_dump_types(hl_module_types_dump);
#	ifdef HL_VTUNE
	hl_setup.vtune_init = modules_init_vtune;
#	endif
#	ifdef WIN64_UNWIND_TABLES
	RtlAddFunctionTable(m->unwind_table, m->unwind_table_size, (DWORD64)m->jit_code);
#	endif
	hl_jit_free(ctx, hot_reload);
	if( hot_reload ) {
		hl_code_hash_finalize(m->hash);
		m->jit_ctx = ctx;
	}
	return 1;
}

/* The error of a null object's field access in compiled code, the JIT's or code compiled ahead of time. */
void hl_jit_null_field_access( int fhash ) {
	vbyte *field = hl_field_name(fhash);
	hl_buffer *b = hl_alloc_buffer();
	hl_buffer_str(b, USTR("Null access ."));
	hl_buffer_str(b, (uchar*)field);
	vbyte *content = (vbyte*)hl_buffer_content(b,NULL);
	vdynamic *d = hl_alloc_dynamic(&hlt_bytes);
	d->v.ptr = content;
	hl_throw_error(HL_ERROR_NULL_ACCESS, d);
}

/*
	Initializes a module whose functions were compiled ahead of time: `functions[findex]` is the code of each function of the
	module, as the JIT would have made it. Nothing is compiled; the module is otherwise initialized as `hl_module_init` does
	without flags. `natives`, unless NULL, gives the registration function of each native the program links, by position in the
	native table, so none is found by name in the executable; a NULL one is looked for in its library. The caller provides
	`hl_setup.static_call`, `get_wrapper`, `resolve_symbol` and `capture_stack`, which the JIT would have set.
*/
int hl_module_init_aot( hl_module *m, void **functions, const hl_native_registration *natives ) {
	int i;
	hl_gc_young_compiled_code();
	if( !module_init_prepare(m, 0, natives) )
		return 0;
	m->debug = false;
	m->patchable = false;
	for(i=0;i<m->code->nfunctions;i++) {
		hl_function *f = m->code->functions + i;
		if( functions[f->findex] == NULL )
			return 0;
		m->functions_ptrs[f->findex] = functions[f->findex];
	}
	hl_module_add(m);
	return 1;
}

int hl_module_live_allocation_count( hl_module *m ) {
	return m == NULL ? 0 : hl_gc_owner_live_count(m);
}

int hl_module_native_root_count( hl_module *m ) {
	return m == NULL ? 0 : hl_gc_owner_root_count(m);
}

void hl_module_retirement_status_get( hl_module *m, hl_module_retirement_status *out ) {
	if( out == NULL ) return;
	memset(out,0,sizeof(*out));
	if( m == NULL ) return;
	out->live_managed_allocations = hl_module_live_allocation_count(m);
	out->owned_native_roots = hl_module_native_root_count(m);
	module_registry_init();
	hl_mutex_acquire(modules_lock);
	out->registry_readers = m->registry_readers;
	hl_mutex_release(modules_lock);
	if( out->live_managed_allocations > 0 ) out->flags |= HL_MODULE_RETIRE_LIVE_MANAGED;
	if( out->owned_native_roots > 0 ) out->flags |= HL_MODULE_RETIRE_OWNED_ROOTS;
	if( out->registry_readers > 0 ) out->flags |= HL_MODULE_RETIRE_REGISTRY_READERS;
}

static bool check_same_type( hl_type *t1, hl_type *t2 ) {
	if( hl_safe_cast(t1,t2) )
		return true;
	if( t1->kind != t2->kind )
		return false;
	int i;
	switch( t1->kind ) {
	case HOBJ:
	case HSTRUCT:
		return ucmp(t1->obj->name,t2->obj->name) == 0;
	case HFUN:
	case HMETHOD:
		if( t1->fun->nargs != t2->fun->nargs )
			return false;
		for(i=0;i<t1->fun->nargs;i++)
			if( !check_same_type(t1->fun->args[i],t2->fun->args[i]) )
				return false;
		return check_same_type(t1->fun->ret, t2->fun->ret);
	case HVIRTUAL:
		if( t1->virt->nominal_identity != NULL || t2->virt->nominal_identity != NULL )
			return t1->virt->nominal_identity != NULL && t2->virt->nominal_identity != NULL
				&& ucmp(t1->virt->nominal_identity,t2->virt->nominal_identity) == 0;
		if( t1->virt == t2->virt )
			return true;
		if( t1->virt->nfields != t2->virt->nfields )
			return false;
		hl_type_virtual *vt2 = t2->virt;
		t2->virt = t1->virt; // assume equals !
		for(i=0;i<t1->virt->nfields;i++) {
			hl_obj_field *f1 = t1->virt->fields + i;
			hl_obj_field *f2 = t2->virt->fields + i;
			if( f1->hashed_name != f2->hashed_name || !check_same_type(f1->t, f2->t) ) {
				t2->virt = vt2;
				return false;
			}
		}
		t2->virt = vt2;
		return true;
	case HABSTRACT:
		return ucmp(t1->abs_name, t2->abs_name) == 0;
	case HENUMTAG:
		return check_same_type(t1->tenumtag->boxed_type,t2->tenumtag->boxed_type);
	case HENUM:
		return ucmp(t1->tenum->name, t2->tenum->name) == 0;
	case HPACKED:
		return check_same_type(t1->tparam, t2->tparam);
	default:
		break;
	}
	return false;
}

static hl_function *module_find_function( hl_module *m, int findex ) {
	int i;
	for(i=0;i<m->code->nfunctions;i++) {
		hl_function *f = m->code->functions + i;
		if( f->findex == findex ) return f;
	}
	return NULL;
}

h_bool hl_module_patch_slots( hl_module *target, hl_module *generation, const int *indices, int count ) {
	int i;
	if( target == NULL || generation == NULL || !target->patchable || indices == NULL || count <= 0 )
		return false;

	/* This pass must remain side-effect free: callers rely on rejection leaving
	   every live slot on the previous generation. */
	for(i=0;i<count;i++) {
		hl_function *oldf = module_find_function(target,indices[i]);
		hl_function *newf = module_find_function(generation,indices[i]);
		if( oldf == NULL || newf == NULL || generation->functions_ptrs[indices[i]] == NULL )
			return false;
		if( !check_same_type(oldf->type,newf->type) )
			return false;
	}

	for(i=0;i<count;i++) {
		hl_module_redirect_slot(target,indices[i],generation->functions_ptrs[indices[i]]);
	}
	return true;
}

h_bool hl_module_patch_generation( hl_module *target, hl_module *generation ) {
	int i;
	int *indices;
	h_bool result;
	if( target == NULL || generation == NULL || target->code->nfunctions != generation->code->nfunctions )
		return false;
	indices = (int*)malloc(sizeof(int) * target->code->nfunctions);
	if( indices == NULL ) return false;
	for(i=0;i<target->code->nfunctions;i++)
		indices[i] = target->code->functions[i].findex;
	result = hl_module_patch_slots(target,generation,indices,target->code->nfunctions);
	free(indices);
	return result;
}

static int check_same_obj( hl_type_obj *o1, hl_type_obj *o2 ) {
	if( o1->nproto != o2->nproto || o1->nfields != o2->nfields || o1->nbindings != o2->nbindings )
		return -1;
	int i;
	for(i=0;i<o1->nproto;i++)
		if( o1->proto[i].hashed_name != o2->proto[i].hashed_name )
			return -1;
	for(i=0;i<o1->nfields;i++)
		if( o1->fields[i].hashed_name != o2->fields[i].hashed_name || !check_same_type(o1->fields[i].t,o2->fields[i].t) )
			return -1;
	for(i=0;i<o1->nproto;i++)
		if( o1->proto[i].pindex != o2->proto[i].pindex )
			return -2;
	return 0;
}

hl_type *hl_module_resolve_type( hl_module *m, hl_type *t, bool err ) {
	int i;
	if( t->kind != HOBJ && t->kind != HSTRUCT )
		return NULL;
	for(i=0;i<m->code->ntypes;i++) {
		hl_type *t2 = m->code->types + i;
		if( t2->kind == t->kind && ucmp(t->obj->name,t2->obj->name) == 0 ) {
			int r = check_same_obj(t->obj,t2->obj);
			if( r == 0 )
				return t2;
			if( err ) {
				if( r == -2 )
					hl_error("Class '%s' has different prototype than loader (missing @:virtual)",t->obj->name);
				else
					hl_error("Class '%s' has different definition than loader",t->obj->name);
			}
			return NULL;
		}
	}
	return NULL;
}

h_bool hl_module_patch( hl_module *m1, hl_code *c ) {
	int i,i1,i2;
	bool has_changes = false;
	int changes_count = 0;
	jit_ctx *ctx = m1->jit_ctx;

	hl_module *m2 = hl_module_alloc(c);
	m2->hash = hl_code_hash_alloc(c);
	hl_code_hash_remap_globals(m2->hash,m1->hash);

	// share global data
	free(m2->globals_data);
	free(m2->globals_indexes);
	m2->globals_data = m1->globals_data;
	m2->globals_indexes = m1->globals_indexes;
	int gsize = m1->globals_size;
	for(i=m1->code->nglobals;i<m2->code->nglobals;i++) {
		hl_type *t = c->globals[i];
		gsize += hl_pad_size(gsize, t);
		m2->globals_indexes[i] = gsize;
		gsize += hl_type_size(t);
	}
	memset(m2->globals_data+m1->globals_size,0,gsize - m1->globals_size);
	m2->globals_size = gsize;

	hl_module_init_natives(m2,NULL);
	hl_module_init_indexes(m2);
	hl_jit_reset(ctx, m2);
	hl_code_hash_finalize(m2->hash);

	module_init_globals(m2, m1->code->nglobals);

	for(i2=0;i2<m2->code->nfunctions;i2++) {
		hl_function *f2 = m2->code->functions + i2;
		int sign2 = m2->hash->functions_signs[i2];
		if( f2->field.name == NULL ) {
			m2->hash->functions_hashes[i2] = -1;
			continue;
		}
		for(i1=0;i1<m1->code->nfunctions;i1++) {
			int sign1 = m1->hash->functions_signs[i1];
			if( sign1 == sign2 ) {
				hl_function *f1 = m1->code->functions + i1;
				if( (f1->obj != NULL) != (f2->obj != NULL) || !f1->field.name || !f2->field.name ) {
					printf("[HotReload] Signature conflict\n");
					continue;
				}
				if( ucmp(fun_obj(f1)->name,fun_obj(f2)->name) != 0 || ucmp(fun_field_name(f1),fun_field_name(f2)) != 0 ) {
					printf("[HotReload] Signature conflict\n");
					continue;
				}

				int hash2 = m2->hash->functions_hashes[i2];
				int hash1 = m1->hash->functions_hashes[i1];
				m2->hash->functions_hashes[i2] = i1; // index reference
				if( hash1 == hash2 )
					break;
#				ifdef HL_DEBUG
				uprintf(USTR("%s."), fun_obj(f1)->name);
				uprintf(USTR("%s"), fun_field_name(f1));
				if( !f1->obj )
					printf("~%d", f1->ref);
				printf(" has been modified [%d]\n", f1->nops);
#				endif
				changes_count++;

				m1->hash->functions_hashes[i1] = hash2; // update hash
				int fpos = hl_jit_function(ctx, m2, f2);
				if( fpos < 0 ) return false;
				m2->functions_ptrs[f2->findex] = (void*)(int_val)fpos;
				has_changes = true;
				break;
			}
		}
		if( i1 == m1->code->nfunctions ) {
			// not found (signature changed or new method) : inject new method!
			int fpos = hl_jit_function(ctx, m2, f2);
			if( fpos < 0 ) return false;
			m2->hash->functions_hashes[i2] = -1;
			m2->functions_ptrs[f2->findex] = (void*)(int_val)fpos;
#			ifdef HL_DEBUG
			uprintf(USTR("%s."), fun_obj(f2)->name);
			uprintf(USTR("%s"), fun_field_name(f2));
			if( !f2->obj )
				printf("~%d", f2->ref);
			printf(" has been added\n");
#			endif
			changes_count++;
			has_changes = true;
			// should be added to m1 functions for later reload?
		}
	}
	if( !has_changes ) {
		printf("[HotReload] No changes found\n");
		fflush(stdout);
		hl_jit_free(ctx, true);
		return false;
	}

	// patch same types
	for(i1=0;i1<m1->code->ntypes;i1++) {
		hl_type *p = m1->code->types + i1;
		switch( p->kind ) {
		case HOBJ:
		case HSTRUCT:
			break;
		case HENUM:
			if( !p->tenum->global_value ) continue;
			break;
		default:
			continue;
		}
		for(i2=0;i2<c->ntypes;i2++) {
			hl_type *t = c->types + i2;
			if( p->kind != t->kind ) continue;
			switch( p->kind ) {
			case HOBJ:
			case HSTRUCT:
				if( ucmp(p->obj->name,t->obj->name) != 0 ) continue;
				if( hl_code_hash_type(m1->hash,p) == hl_code_hash_type(m2->hash,t)  ) {
					t->obj = p->obj; // alias the types ! they are different pointers but have the same layout
					t->vobj_proto = p->vobj_proto;
				} else {
					uprintf(USTR("[HotReload] Type %s has changed\n"),t->obj->name);
					changes_count++;
				}
				break;
			case HENUM:
				if( ucmp(p->tenum->name,t->tenum->name) != 0 ) continue;
				if( hl_code_hash_type(m1->hash,p) == hl_code_hash_type(m2->hash,t)  ) {
					t->tenum = p->tenum; // alias the types ! they are different pointers but have the same layout
				} else {
					uprintf(USTR("[HotReload] Type %s has changed\n"),t->tenum->name);
					changes_count++;
				}
				break;
			default:
				break;
			}
			break;
		}
	}

	m2->jit_code = hl_jit_code(ctx, m2, &m2->codesize, &m2->jit_debug, m1);

	// patch missing debug info
	int start = -1;
	if( m2->jit_debug ) {
		for(i=0;i<c->nfunctions;i++) {
			if( m2->jit_debug[i].start < 0 ) {
				m2->jit_debug[i].start = start;
				m2->jit_debug[i].offsets = NULL;
			} else {
				start = m2->jit_debug[i].start;
			}
		}
	}

	hl_jit_free(ctx,true);

	if( m2->jit_code == NULL ) {
		printf("[HotReload] Couldn't JIT result\n");
		fflush(stdout);
		return false;
	}

	for(i=0;i<m2->code->nfunctions;i++) {
		hl_function *f2 = m2->code->functions + i;
		if( m2->hash->functions_hashes[i] < -1 ) continue;
		if( m2->functions_ptrs[f2->findex] == NULL ) continue;
		void *ptr = ((unsigned char*)m2->jit_code) + ((int_val)m2->functions_ptrs[f2->findex]);
		m2->functions_ptrs[f2->findex] = ptr;
		// update real function ptr
		if( m2->hash->functions_hashes[i] < 0 ) continue;
		hl_function *f1 = m1->code->functions + m2->hash->functions_hashes[i];
		hl_module_redirect_slot(m1, f1->findex, ptr);
	}
	for(i=0;i<m1->code->ntypes;i++) {
		hl_type *t = m1->code->types + i;
		if( t->kind == HOBJ || t->kind == HSTRUCT ) hl_flush_proto(t);
	}

	if( changes_count > 0 ) {
		printf("[HotReload] %d changes\n", changes_count);
		fflush(stdout);
	}
	hl_module_add(m2);

	// call entry point (will only update types)
	int module_count;
	hl_module **modules = hl_module_registry_snapshot(&module_count);
	for(i=module_count-1;i>=0;i--) {
		hl_module *m = modules[i];
		if( m->functions_ptrs[m->code->entrypoint] ) {
			vclosure cl;
			cl.t = m->code->functions[m->functions_indexes[m->code->entrypoint]].type;
			cl.fun = m->functions_ptrs[m->code->entrypoint];
			cl.hasValue = 0;
			hl_dyn_call(&cl,NULL,0);
			break;
		}
	}
	hl_module_registry_snapshot_free(modules,module_count);

	return true;
}

static void module_registry_remove( hl_module *m ) {
	int i;
	module_registry_init();
	hl_mutex_acquire(modules_lock);
	hl_module_crash_write_lock();
	for(i=0;i<modules_count;i++)
		if( cur_modules[i] == m ) break;
	if( i < modules_count ) {
		for(;i<modules_count-1;i++) cur_modules[i] = cur_modules[i+1];
		modules_count--;
		if( modules_count == 0 ) {
			free(cur_modules);
			cur_modules = NULL;
		} else {
			hl_module **resized = (hl_module**)realloc(cur_modules,sizeof(hl_module*) * modules_count);
			if( resized != NULL ) cur_modules = resized;
		}
	}
	if( string_type_owner == m )
		module_refresh_string_type_locked();
	hl_module_crash_write_unlock();
	hl_mutex_release(modules_lock);
}

void hl_module_free_shutdown( hl_module *m ) {
	module_registry_remove(m);
	hl_gdb_jit_unregister(m);
	hl_module_patch_release_all(m);
	if( !m->roots_detached )
		for(int i=0;i<m->code->nglobals;i++)
			if( hl_is_ptr(m->code->globals[i]) )
				hl_remove_root(m->globals_data+m->globals_indexes[i]);
	// Hands the module's pages back and frees its allocation class for the next module, if nothing it allocated is live.
	hl_gc_owner_release(m);
#ifdef HL_VTUNE
	hl_module_free_vtune(m);
#endif
#ifdef WIN64_UNWIND_TABLES
	RtlDeleteFunctionTable(m->unwind_table);
	free(m->unwind_table);
#endif
	if( m->patch_entry_code ) hl_free_executable_memory(m->patch_entry_code,m->patch_entry_code_size);
	free(m->patch_targets);
	free(m->patch_origin);
	free(m->static_closures);
	free(m->patch_refusal);
	hl_free_executable_memory(m->jit_code, m->codesize);
	if( m->hash ) hl_code_hash_free(m->hash);
	free(m->functions_indexes);
	free(m->functions_ptrs);
	free(m->native_noreturn);
	free(m->patch_owners);
	free(m->patch_ints);
	free(m->patch_floats);
	free(m->patch_strings);
	free(m->patch_string_lens);
	if(m->patch_ustrings)for(int i=m->patch_initial_string_count;i<m->code->nstrings;i++)free(m->patch_ustrings[i]);
	free(m->patch_ustrings);
	free(m->patch_string_data);
	for(int i=0;i<m->patch_type_allocation_count;i++)free(m->patch_type_allocations[i]);
	free(m->patch_type_allocations);
	free(m->ctx.functions_types);
	free(m->globals_indexes);
	free(m->globals_data);
	free(m->debug_hlb);
	hl_code_link_state_free(m->code);
	if( m->jit_debug ) {
		int i;
		for(i=0;i<m->code->nfunctions;i++) {
			free(m->jit_debug[i].offsets);
			free(m->jit_debug[i].vars);
			free(m->jit_debug[i].opcodes);
		}
		free(m->jit_debug);
	}
	if( m->jit_ctx )
		hl_jit_free(m->jit_ctx,false);
	hl_free(&m->ctx.alloc);
	free(m);
}

void hl_module_retire_prepare( hl_module *m ) {
	int i;
	if( m == NULL || m->retiring ) return;
	m->retiring = true;
	module_registry_remove(m);
	for(i=0;i<m->code->nglobals;i++)
		if( hl_is_ptr(m->code->globals[i]) )
			hl_remove_root(m->globals_data+m->globals_indexes[i]);
	m->roots_detached = true;
}

h_bool hl_module_retire_try( hl_module *m, hl_module_retirement_status *status ) {
	hl_module_retirement_status current;
	if( m == NULL ) return false;
	hl_module_retire_prepare(m);
	hl_module_retirement_status_get(m,&current);
	if( status != NULL ) *status = current;
	if( current.live_managed_allocations > 0 || current.registry_readers > 0 ) return false;
	if( hl_setup.debug_module_removed != NULL ) hl_setup.debug_module_removed(m);
	hl_module_free_shutdown(m);
	return true;
}

h_bool hl_module_unload( hl_module *m ) {
	return hl_module_retire_try(m,NULL);
}
