/* Native x86-64 loader: maps the prepared PS4 image and runs the original code on the host CPU. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>
#include <stdarg.h>
#include <cpuid.h>
#include "runtime.h"
#include "vonline_invaders.h"
#include "trophies/trophy_runtime.h"
#include "dcpgpu.h"
#include "dcp_launcher.h"
#include "dcp_resolution.h"
#ifdef _WIN32
#include "redzone.h"
#endif
#include "runtime_ds2.h"
#include "runtime_log.h"
#if !defined(__x86_64__) || !defined(__GNUC__)
#error Dark Souls II: SotFS native loader requires x86-64 GCC or Clang (including MinGW).
#endif
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#else
#include <sys/mman.h>
#include <malloc.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#endif

typedef struct { uint64_t address, size, flags; } Segment;
typedef struct { uint64_t target, kind, value, addend; } Reloc;
static char (*names)[128];
static uint64_t import_count;
static unsigned char *image;
static const DcpResolution *render_resolution=&dcp_resolutions[0];
static const DcpAspectRatio *aspect_ratio=&dcp_aspect_ratios[0];
static DcpResolution render_target;
static size_t page_size;
typedef struct { uint64_t base, size, init, tls_address, tls_memsz, tls_filesz, tls_module; } LinkedModule;
static LinkedModule modules[16];
static uint64_t module_count;
static int entered_game;
static int gpu_enabled;

static void fail(const char *message) { fprintf(stderr, "ERROR: %s\n", message); exit(1); }
/* For failures after the GPU threads started: exit() would run destructors under them. */
static void fail_running(const char *message) { fprintf(stderr, "ERROR: %s\n", message); runtime_log_flush(); _exit(1); }
static uint64_t read64(FILE *f) {
    unsigned char b[8];
    if (fread(b, 1, 8, f) != 8) fail("truncated boot file");
    uint64_t n = 0;
    for (int i = 7; i >= 0; --i) n = (n << 8) | b[i];
    return n;
}
static size_t round_page(size_t size) { return (size + page_size - 1) & ~(page_size - 1); }
static void *allocate(size_t size) {
    void *low=runtime_low_map(size,PROT_READ|PROT_WRITE);
    if (low) return low;
#ifdef _WIN32
    void *p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) fail("VirtualAlloc failed");
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) fail("mmap failed");
#endif
    return p;
}
static void protect(void *p, size_t size, unsigned flags) {
#ifdef _WIN32
    DWORD old, mode = PAGE_NOACCESS;
    if (flags & 1) mode = (flags & 2) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    else if (flags & 2) mode = PAGE_READWRITE;
    else if (flags & 4) mode = PAGE_READONLY;
    if (!VirtualProtect(p, size, mode, &old)) fail("VirtualProtect failed");
    FlushInstructionCache(GetCurrentProcess(), p, size);
#else
    int mode = ((flags & 4) ? PROT_READ : 0) | ((flags & 2) ? PROT_WRITE : 0) | ((flags & 1) ? PROT_EXEC : 0);
    if (mprotect(p, size, mode)) fail("mprotect failed");
#endif
}
static ABI __attribute__((noreturn)) void unresolved(uint32_t id, uintptr_t argument) {
    if (id >= import_count) fail("bad import trap index");
    printf("STOP: first unsupported PS4 import: %s (index %u)\n", names[id], id);
    printf("API: %s\n", runtime_import_name(names[id]));
    printf("Caller return offset: 0x%" PRIxPTR "; first argument: 0x%" PRIxPTR "\n",
           (uintptr_t)__builtin_return_address(0) - (uintptr_t)image, argument);
    uintptr_t caller=(uintptr_t)__builtin_return_address(0)-(uintptr_t)image;
    for (uint64_t m=0;m<module_count;++m)
        if (caller>=modules[m].base && caller-modules[m].base<modules[m].size)
            printf("Caller in linked module %" PRIu64 " (%s): +0x%" PRIxPTR "\n",m,m==0 ? "libc.prx" : "system module",caller-modules[m].base);
    runtime_report();
    puts(entered_game ? "Original guest entry instructions executed; game initialization is incomplete." :
                        "Native libc initialization is incomplete; game entry has not run.");
    runtime_log_flush();
    _exit(20); /* no destructors: GPU, audio and guest threads are still running */
}
#ifndef _WIN32
/* enter_on_stack(entry, arg0, arg1, stack_top): call entry(arg0,arg1) on a new stack. */
void enter_on_stack(void *entry, void *arg0, void *arg1, void *top);
__asm__(".text\n.globl enter_on_stack\nenter_on_stack:\n"
        " push %rbp\n mov %rsp,%rbp\n and $-16,%rcx\n mov %rcx,%rsp\n"
        " mov %rdi,%rax\n mov %rsi,%rdi\n mov %rdx,%rsi\n call *%rax\n"
        " mov %rbp,%rsp\n pop %rbp\n ret\n");
#endif
static ABI void guest_exit(void) { puts("Runtime: process finalizer callback reached"); }
#ifdef _WIN32
static void describe_address(char *out, size_t size, uintptr_t address) {
    HMODULE module=NULL;
    char name[MAX_PATH]="?";
    if (image && address-(uintptr_t)image<0x20000000) { snprintf(out,size,"guest offset 0x%" PRIxPTR,address-(uintptr_t)image); return; }
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)address,&module) && module) {
        GetModuleFileNameA(module,name,sizeof(name));
        const char *base=strrchr(name,'\\');
        snprintf(out,size,"%s+0x%" PRIxPTR,base ? base+1 : name,address-(uintptr_t)module);
        return;
    }
    snprintf(out,size,"%p",(void *)address);
}
/* For runtime diagnostics (the thread dump): "guest offset 0x...", "module+0x...". */
void runtime_describe_address(char *out, size_t size, uintptr_t address) { describe_address(out,size,address); }
/* Fault and watch reports are put together in a buffer and written in one piece: stdout and stderr are unbuffered and
 * share the log file, so line by line they came out interleaved with other threads' output and could not be read. */
static __thread char report_text[16384];
static __thread size_t report_length;
__attribute__((format(printf,1,2))) static void report(const char *format, ...) {
    va_list args;
    va_start(args,format);
    const int n=vsnprintf(report_text+report_length,sizeof(report_text)-report_length,format,args);
    va_end(args);
    if (n>0) report_length=report_length+(size_t)n<sizeof(report_text) ? report_length+(size_t)n : sizeof(report_text)-1;
}
static void report_end(void) {
    fwrite(report_text,1,report_length,stderr);
    fflush(stderr);
    report_length=0;
}
static void print_callers(const CONTEXT *c);
static int fatal_reported;
static DWORD fatal_thread;
static LONG fatal_exception(EXCEPTION_POINTERS *info) {
    if (__atomic_exchange_n(&fatal_reported,1,__ATOMIC_ACQ_REL)) {
        /* A fault inside the report itself (from saulob/dragons-crown-pro-pc 1a7c342) ends the
         * process instead of waiting for itself forever; other threads wait for the report. */
        if (__atomic_load_n(&fatal_thread,__ATOMIC_ACQUIRE)==GetCurrentThreadId()) {
            static const char line[]="FATAL: fault while writing the fault report\n";
            DWORD written;
            WriteFile(GetStdHandle(STD_ERROR_HANDLE),line,sizeof(line)-1,&written,NULL);
            TerminateProcess(GetCurrentProcess(),3);
        }
        Sleep(INFINITE);
    }
    __atomic_store_n(&fatal_thread,GetCurrentThreadId(),__ATOMIC_RELEASE);
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    const CONTEXT *c=info->ContextRecord;
    char where[MAX_PATH+64];
    describe_address(where,sizeof(where),(uintptr_t)c->Rip);
    if (record->ExceptionCode==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2)
        report("Fault: %s access to %p at %s (thread %lu)\n",
                record->ExceptionInformation[0]==1 ? "write" : record->ExceptionInformation[0]==8 ? "execute" : "read",
                (void *)record->ExceptionInformation[1],where,GetCurrentThreadId());
    else
        report("Fault: exception 0x%08lx at %s (thread %lu)\n",record->ExceptionCode,where,GetCurrentThreadId());
    report("  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n  rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx\n",
            c->Rax,c->Rbx,c->Rcx,c->Rdx,c->Rsi,c->Rdi,c->Rbp,c->Rsp);
    /* Registers that point at text: the message of a game's fatal error (ud2 after its error call). */
    const struct { const char *name; DWORD64 value; } regs[]={{"rax",c->Rax},{"rbx",c->Rbx},{"rcx",c->Rcx},
        {"rdx",c->Rdx},{"rsi",c->Rsi},{"rdi",c->Rdi},{"r8",c->R8},{"r9",c->R9},{"r12",c->R12},{"r13",c->R13},
        {"r14",c->R14},{"r15",c->R15}};
    for (size_t r=0;r<sizeof(regs)/sizeof(*regs);++r) {
        char text[200]={0};
        SIZE_T got=0;
        if (regs[r].value<0x10000 || !ReadProcessMemory(GetCurrentProcess(),(void *)regs[r].value,text,sizeof(text)-1,&got)) continue;
        size_t len=0;
        while (len<got && (((unsigned char)text[len]>=32 && (unsigned char)text[len]<127) || text[len]=='\n')) ++len;
        if (len>=6 && (len==got || !text[len])) { text[len]=0; report("  %s -> \"%s\"\n",regs[r].name,text); }
    }
    report_end();
    if (gpu_enabled) dcpgpu_dump_guest_writes(info);
    /* Top stack words: after a call through a null pointer [rsp] is the caller's return address. */
    uintptr_t words[8];
    SIZE_T read=0;
    if (ReadProcessMemory(GetCurrentProcess(),(void *)c->Rsp,words,sizeof(words),&read) && read==sizeof(words))
        for (int i=0;i<8;++i) {
            describe_address(where,sizeof(where),words[i]);
            report("  [rsp+%02x] %016llx %s\n",i*8,(unsigned long long)words[i],where);
        }
    print_callers(c);
    report_end();
    runtime_log_flush();
    TerminateProcess(GetCurrentProcess(),3);
    return EXCEPTION_CONTINUE_SEARCH;
}
/* Deeper stack words that point into the guest or this executable (the callers, when a fault inside a DLL
 * leaves no usable frame chain), then the rbp chain (guest and host code keep frame pointers). */
static void print_callers(const CONTEXT *c) {
    char where[MAX_PATH+64];
    uintptr_t deep[256];
    SIZE_T deep_read=0;
    if (ReadProcessMemory(GetCurrentProcess(),(void *)c->Rsp,deep,sizeof(deep),&deep_read)) {
        HMODULE self=GetModuleHandleA(NULL);
        int shown=0;
        for (size_t i=8;i<deep_read/sizeof(*deep) && shown<16;++i) {
            HMODULE module=NULL;
            const int guest=image && deep[i]-(uintptr_t)image<0x20000000;
            if (!guest && !(GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)deep[i],&module) && module==self)) continue;
            describe_address(where,sizeof(where),deep[i]);
            report("  caller? [rsp+%03zx] %s\n",i*8,where);
            ++shown;
        }
    }
    /* rbp chain (guest and host code keep frame pointers). */
    uintptr_t rbp=(uintptr_t)c->Rbp;
    for (int depth=0; depth<24 && rbp; ++depth) {
        uintptr_t frame[2];
        SIZE_T got=0;
        if (!ReadProcessMemory(GetCurrentProcess(),(void *)rbp,frame,sizeof(frame),&got) || got!=sizeof(frame) || frame[0]<=rbp) break;
        describe_address(where,sizeof(where),frame[1]);
        report("  #%d %s\n",depth,where);
        rbp=frame[0];
    }
}
/* Hardware write breakpoint (debug register 0) on 8 bytes, armed on every thread of the process and re-armed on new
 * ones twice a second; each write raises a single-step exception after the writing instruction, which
 * report_watched_write logs with its thread, registers and callers (diagnostics: who corrupts a host object). */
static volatile uintptr_t watched_address;
static const char *watched_what;
static uint64_t watched_value;
static HANDLE watch_wake;
static DWORD armed[4096];
static volatile LONG armed_count;
static int watch_is_armed(DWORD id) {
    for (LONG i=0;i<armed_count;++i) if (armed[i]==id) return 1;
    return 0;
}
/* A new guest thread waits (up to 200 ms) until the arming thread has armed it, so its first writes are seen. */
static void watch_arm_me(void) {
    SetEvent(watch_wake);
    for (int i=0;i<200 && !watch_is_armed(GetCurrentThreadId());++i) Sleep(1);
}
static DWORD WINAPI watch_arm_thread(void *unused) {
    (void)unused;
    for (;;) {
        HANDLE snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
        THREADENTRY32 entry={.dwSize=sizeof(entry)};
        for (BOOL more=Thread32First(snapshot,&entry); more; more=Thread32Next(snapshot,&entry)) {
            if (entry.th32OwnerProcessID!=GetCurrentProcessId() || entry.th32ThreadID==GetCurrentThreadId()) continue;
            if (watch_is_armed(entry.th32ThreadID)) continue;
            HANDLE thread=OpenThread(THREAD_GET_CONTEXT|THREAD_SET_CONTEXT|THREAD_SUSPEND_RESUME,FALSE,entry.th32ThreadID);
            if (!thread) continue;
            if (SuspendThread(thread)!=(DWORD)-1) {
                CONTEXT c={.ContextFlags=CONTEXT_DEBUG_REGISTERS};
                if (GetThreadContext(thread,&c)) {
                    c.Dr0=watched_address;
                    c.Dr7=(c.Dr7&~(DWORD64)0xf0003)|1|(1ull<<16)|(3ull<<18); /* L0, write, 8 bytes */
                    if (SetThreadContext(thread,&c) && armed_count<(LONG)(sizeof(armed)/sizeof(*armed))) {
                        armed[armed_count]=entry.th32ThreadID;
                        InterlockedIncrement(&armed_count);
                    }
                }
                ResumeThread(thread);
            }
            CloseHandle(thread);
        }
        CloseHandle(snapshot);
        WaitForSingleObject(watch_wake,100);
    }
    return 0;
}
static void watch_writes(const void *address, const char *what) {
    if (watched_address) return;
    watched_value=*(const uint64_t *)address;
    watched_what=what;
    watched_address=(uintptr_t)address;
    fprintf(stderr,"Watch: writes to %s at %p (%016llx) are reported\n",what,address,(unsigned long long)watched_value);
    watch_wake=CreateEventA(NULL,FALSE,FALSE,NULL);
    runtime_thread_start_hook=watch_arm_me;
    CloseHandle(CreateThread(NULL,0,watch_arm_thread,NULL,0,NULL));
}
static LONG report_watched_write(EXCEPTION_POINTERS *info) {
    CONTEXT *c=info->ContextRecord;
    static volatile LONG reports;
    const uint64_t now=*(const uint64_t *)watched_address;
    if (InterlockedIncrement(&reports)<=16) {
        char where[MAX_PATH+64];
        describe_address(where,sizeof(where),(uintptr_t)c->Rip);
        report("Watch: %s at %p written: %016llx -> %016llx, before %s (thread %lu)\n",watched_what,
                (void *)watched_address,(unsigned long long)watched_value,(unsigned long long)now,where,GetCurrentThreadId());
        report("  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n  rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx\n"
                       "  r8=%016llx r9=%016llx r10=%016llx r11=%016llx\n",
                c->Rax,c->Rbx,c->Rcx,c->Rdx,c->Rsi,c->Rdi,c->Rbp,c->Rsp,c->R8,c->R9,c->R10,c->R11);
        print_callers(c);
        report_end();
        runtime_log_flush();
    }
    watched_value=now;
    c->Dr6=0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static LONG CALLBACK vectored_fault(EXCEPTION_POINTERS *info) {
    if (info->ExceptionRecord->ExceptionCode==EXCEPTION_SINGLE_STEP && watched_address && (info->ContextRecord->Dr6&1))
        return report_watched_write(info);
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    DWORD code=record->ExceptionCode;
    if (code==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2) {
        /* GPU page tracking (write-protected guest pages) is resolved first. */
        if (gpu_enabled && dcpgpu_handle_fault(info,(void *)record->ExceptionInformation[1])) {
            /* Diagnostic: the same address faulting over and over means the handler said
             * "handled" but the page is still protected (a fault storm, not progress). */
            static __thread uintptr_t last_address;
            static __thread unsigned long repeats;
            const uintptr_t address=(uintptr_t)record->ExceptionInformation[1];
            if (address==last_address) {
                if (++repeats==100000) {
                    MEMORY_BASIC_INFORMATION page;
                    char where[MAX_PATH+64];
                    describe_address(where,sizeof(where),(uintptr_t)info->ContextRecord->Rip);
                    if (VirtualQuery((void *)address,&page,sizeof(page)))
                        fprintf(stderr,"Fault storm: %s at %p from %s (thread %lu): page protect %#lx state %#lx type %#lx\n",
                                record->ExceptionInformation[0]==1 ? "write" : "read",(void *)address,where,GetCurrentThreadId(),
                                page.Protect,page.State,page.Type);
                    runtime_log_flush();
                }
            } else { last_address=address; repeats=0; }
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (runtime_fault_recover) {
            /* A speculative guest memory read (GPU draw preparation) faulted: the thread resumes
             * in dcp_longjmp, outside the exception dispatcher, back at its recovery point. */
            unsigned long long *buffer=*runtime_fault_recover;
            runtime_fault_recover=NULL;
            CONTEXT *c=info->ContextRecord;
            c->Rsp=((c->Rsp-128)&~(DWORD64)15)-40;
            c->Rcx=(DWORD64)(uintptr_t)buffer;
            c->Rdx=1;
            c->Rip=(DWORD64)(uintptr_t)dcp_longjmp;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code==EXCEPTION_ACCESS_VIOLATION || code==EXCEPTION_ILLEGAL_INSTRUCTION || code==EXCEPTION_PRIV_INSTRUCTION ||
        code==EXCEPTION_STACK_OVERFLOW || code==EXCEPTION_INT_DIVIDE_BY_ZERO || code==EXCEPTION_DATATYPE_MISALIGNMENT) {
        /* Faults in guest code, the loader or the runtime end the process with a report; drivers
         * and system libraries may handle their own exceptions. */
        uintptr_t rip=(uintptr_t)info->ContextRecord->Rip;
        HMODULE self=GetModuleHandleA(NULL), module=NULL;
        int listed=GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)rip,&module) && module;
        int ours=(image && rip-(uintptr_t)image<0x20000000) || (listed && module==self);
        /* At an address in no module (a call through a null pointer), the fault belongs to the code
         * that made the call, [rsp] being its return address: a driver may be inside its own
         * exception handler (saulob/dragons-crown-pro-pc 1a7c342). Calls from another module go
         * on to the caller scan below. */
        if (!ours && !listed) {
            uintptr_t caller=0;
            SIZE_T got=0;
            HMODULE from=NULL;
            if (ReadProcessMemory(GetCurrentProcess(),(void *)info->ContextRecord->Rsp,&caller,sizeof(caller),&got) && got==sizeof(caller))
                ours=(image && caller-(uintptr_t)image<0x20000000) ||
                     !(GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)caller,&from) && from) ||
                     from==self;
            else
                ours=1;
        }
        /* The C runtime handles none of its own faults (a bad pointer to memcpy or free from the
         * port or the game): reported, however deep the call into it (from Supermedo/bloodborne_pc,
         * where such crashes after hours had ended the process without a word). */
        if (!ours && module && (module==GetModuleHandleA("ucrtbase.dll") || module==GetModuleHandleA("msvcrt.dll") ||
                                module==GetModuleHandleA("vcruntime140.dll")))
            ours=1;
        if (ours) return fatal_exception(info);
        /* A fault in another module (winpthread, the C++ library, SDL) called from the loader or
         * the guest is ours too: passed on, Windows may end the process without a report when it
         * cannot unwind through guest frames. Faults a driver raises on its own are passed on. */
        uintptr_t words[64];
        SIZE_T got=0;
        if (ReadProcessMemory(GetCurrentProcess(),(void *)info->ContextRecord->Rsp,words,sizeof(words),&got))
            for (size_t i=0;i<got/sizeof(*words);++i) {
                HMODULE caller=NULL;
                if ((image && words[i]-(uintptr_t)image<0x20000000) ||
                    (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)words[i],&caller) && caller==self))
                    return fatal_exception(info);
            }
        static volatile LONG foreign;
        if (InterlockedIncrement(&foreign)<=16) {
            char where[256];
            describe_address(where,sizeof(where),rip);
            fprintf(stderr,"Foreign exception %#lx at %s (thread %lu), passed on\n",code,where,GetCurrentThreadId());
            runtime_log_flush();
        }
    }
    /* DCP_STRICT_HANDLES=1: a closed or invalid handle used anywhere is reported (diagnostics). */
    if (code==0xC0000008 /* STATUS_INVALID_HANDLE */) return fatal_exception(info);
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI unhandled_fault(EXCEPTION_POINTERS *info) { return fatal_exception(info); }
/* --timeout on Windows: report and end the process when the time is up (automated runs). */
static DWORD WINAPI watchdog(LPVOID seconds) {
    Sleep((DWORD)(uintptr_t)seconds*1000u);
    printf("Runtime: --timeout %u s reached, ending\n",(unsigned)(uintptr_t)seconds);
    runtime_thread_dump();
    runtime_report();
    runtime_log_flush();
    TerminateProcess(GetCurrentProcess(),0);
    return 0;
}
/* Guest code reads its TCB with `mov rax, gs:[0]` (the boot image builder rewrote fs:[0]); on Windows
 * the displacement becomes the TEB TLS slot that holds the guest TCB (runtime_thread.c). */
uint32_t runtime_thread_tcb_offset(void);
static uint64_t patch_tcb_loads(const Segment *segments, uint64_t count) {
    static const unsigned char load[]={0x65,0x48,0x8b,0x04,0x25,0,0,0,0};
    uint32_t displacement=runtime_thread_tcb_offset();
    uint64_t patched=0;
    for (uint64_t s=0;s<count;++s) {
        if (!(segments[s].flags&1) || segments[s].size<sizeof(load)) continue;
        unsigned char *at=image+segments[s].address, *end=at+segments[s].size-sizeof(load);
        for (; at<=end; ++at)
            if (at[0]==0x65 && !memcmp(at,load,sizeof(load))) { memcpy(at+5,&displacement,4); ++patched; at+=sizeof(load)-1; }
    }
    return patched;
}
#endif
#ifndef _WIN32
static void fault(int sig, siginfo_t *info, void *context) {
    /* GPU page tracking (write-protected guest pages) is resolved first. */
    if (gpu_enabled && sig == SIGSEGV && dcpgpu_handle_fault(context, info->si_addr)) return;
    /* A speculative guest memory read (runtime_memory.c) failed: resume its recovery point. */
    if ((sig == SIGSEGV || sig == SIGBUS) && runtime_fault_recover) {
        sigjmp_buf *recover = runtime_fault_recover;
        runtime_fault_recover = NULL;
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        siglongjmp(*recover, 1);
    }
    /* The process is terminating: dladdr/snprintf are acceptable here. */
    ucontext_t *uc = context;
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    char line[512];
    Dl_info where;
    if (rip - (uintptr_t)image < 0x10000000)
        snprintf(line, sizeof(line), "Guest fault (signal %d) at guest offset 0x%lx, address %p\n",
                 sig, (unsigned long)(rip - (uintptr_t)image), info->si_addr);
    else if (dladdr((void *)rip, &where) && where.dli_fname)
        snprintf(line, sizeof(line), "Host fault (signal %d) in %s+0x%lx (%s), address %p\n", sig, where.dli_fname,
                 (unsigned long)(rip - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?", info->si_addr);
    else
        snprintf(line, sizeof(line), "Fault (signal %d) at RIP %p, address %p\n", sig, (void *)rip, info->si_addr);
    { ssize_t written_=write(2, line, strlen(line)); (void)written_; }
    if (gpu_enabled) dcpgpu_dump_guest_writes(context);
    /* Host call chain (frames with unwind info; guest frames end it). */
    void *frames[32];
    int depth = backtrace(frames, 32);
    for (int i = 2; i < depth; ++i) {
        if (dladdr(frames[i], &where) && where.dli_fname)
            snprintf(line, sizeof(line), "  #%d %s+0x%lx (%s)\n", i, where.dli_fname,
                     (unsigned long)((uintptr_t)frames[i] - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?");
        else
            snprintf(line, sizeof(line), "  #%d %p\n", i, frames[i]);
        ssize_t written_=write(2, line, strlen(line)); (void)written_;
    }
    runtime_log_flush();
    _exit(128 + sig);
}
#endif
#ifndef _WIN32
/* Watchdog: dump RIP and the rbp frame chain of every thread (guest offsets
 * when inside the image). Reads use process_vm_readv so bad frames cannot fault. */
static uintptr_t exe_base;
static void write_hex(char *out, uint64_t v) {
    const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) out[i] = digits[(v >> (60 - i * 4)) & 15];
}
static void dump_frames(ucontext_t *uc) {
    char line[] = "  tid=0000000000000000 rip=0000000000000000 image-relative=0000000000000000 host-relative=0000000000000000\n";
    uintptr_t rip=(uintptr_t)uc->uc_mcontext.gregs[REG_RIP], rbp=(uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
    uint64_t tid=(uint64_t)gettid();
    /* First argument register: the lock address when a thread waits on a futex. */
    char arg[]="  tid=0000000000000000 rdi=0000000000000000\n";
    write_hex(arg+6,tid); write_hex(arg+27,(uint64_t)uc->uc_mcontext.gregs[REG_RDI]);
    { ssize_t written_=write(2,arg,sizeof(arg)-1); (void)written_; }
    for (int depth=0; depth<24; ++depth) {
        write_hex(line+6,tid); write_hex(line+27,rip); write_hex(line+59,rip-(uintptr_t)image); write_hex(line+90,rip-exe_base);
        { ssize_t written_=write(2,line,sizeof(line)-1); (void)written_; }
        uintptr_t frame[2];
        struct iovec local={frame,sizeof(frame)}, remote={(void *)rbp,sizeof(frame)};
        if (!rbp || process_vm_readv(getpid(),&local,1,&remote,1,0)!=(ssize_t)sizeof(frame)) break;
        if (frame[0]<=rbp) break;
        rbp=frame[0]; rip=frame[1];
    }
}
static void thread_dump(int sig, siginfo_t *info, void *context) { (void)sig; (void)info; dump_frames(context); }
static void watchdog(int sig, siginfo_t *info, void *context) {
    (void)info;
    const char head[]="STOP: watchdog timeout; thread stacks:\n";
    { ssize_t written_=write(2,head,sizeof(head)-1); (void)written_; }
    dump_frames(context);
    int dir=open("/proc/self/task",O_RDONLY|O_DIRECTORY);
    char buffer[4096];
    long n;
    pid_t self=gettid();
    while (dir>=0 && (n=syscall(SYS_getdents64,dir,buffer,sizeof(buffer)))>0)
        for (long at=0; at<n;) {
            struct { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; } *d=(void *)(buffer+at);
            pid_t tid=(pid_t)strtol(d->name,NULL,10);
            if (tid>0 && tid!=self) { syscall(SYS_tgkill,getpid(),tid,SIGUSR2); usleep(20000); }
            at+=d->reclen;
        }
    usleep(100000);
    runtime_log_flush();
    _exit(128 + sig);
}
#endif
/* param.sfo lookup: string or integer value of key, 0 when absent. */
static int sfo_value(const char *path, const char *key, char *text, size_t text_size, uint32_t *number) {
    FILE *f=fopen(path,"rb");
    if (!f) return 0;
    unsigned char data[65536];
    size_t n=fread(data,1,sizeof(data),f); fclose(f);
    if (n<20 || memcmp(data,"\0PSF",4)) return 0;
    uint32_t keys, values, count;
    memcpy(&keys,data+8,4); memcpy(&values,data+12,4); memcpy(&count,data+16,4);
    for (uint32_t i=0;i<count && 20+i*16+16<=n;++i) {
        const unsigned char *e=data+20+i*16;
        uint16_t key_offset, format; uint32_t length, offset;
        memcpy(&key_offset,e,2); memcpy(&format,e+2,2); memcpy(&length,e+4,4); memcpy(&offset,e+12,4);
        if (keys+key_offset>=n || values+offset+length>n || strcmp((const char *)data+keys+key_offset,key)) continue;
        if (format==0x0404 && number && length>=4) { memcpy(number,data+values+offset,4); return 1; }
        if (text && text_size) {
            size_t copy=length<text_size-1 ? length : text_size-1;
            memcpy(text,data+values+offset,copy); text[copy]=0;
        }
        return 1;
    }
    return 0;
}
static int mapped(Segment *segments, uint64_t count, uint64_t address, uint64_t bytes) {
    for (uint64_t i = 0; i < count; ++i)
        if (address >= segments[i].address && bytes <= segments[i].size &&
            address - segments[i].address <= segments[i].size - bytes) return 1;
    return 0;
}
static const char *command_line(int argc, char **argv) {
#ifdef _WIN32
    (void)argc; (void)argv;
    return GetCommandLineA();
#else
    static char line[4096];
    size_t used=0;
    for (int i=0;i<argc && used<sizeof(line)-1;++i)
        used+=(size_t)snprintf(line+used,sizeof(line)-used,"%s%s",i ? " " : "",argv[i]);
    return line;
#endif
}
/* The game is built for the PS4's AMD Jaguar CPU: AVX throughout, BMI1 (3,555 in the eboot), MOVBE,
 * LZCNT and POPCNT. Without them it would stop at the first one with an illegal instruction, except
 * LZCNT, which older Intel CPUs run as BSR (other results). A message and exit code 24 instead;
 * DCP_SKIP_CPU_CHECK=1 starts anyway. From Supermedo/bloodborne_pc (without its Legacy CPU
 * translations). */
static void check_cpu(void) {
    if (getenv("DCP_SKIP_CPU_CHECK")) return;
    unsigned a=0, b=0, c=0, d=0, basic=0, leaf7=0, extended=0;
    if (__get_cpuid(1,&a,&b,&c,&d)) basic=c;
    if (__get_cpuid_max(0,NULL)>=7) { __cpuid_count(7,0,a,b,c,d); leaf7=b; }
    if (__get_cpuid(0x80000001,&a,&b,&c,&d)) extended=c;
    int avx=0;
    if (((basic>>27)&1) && ((basic>>28)&1)) { /* OSXSAVE and AVX: the OS also has to save YMM state */
        unsigned low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        avx=(low&6)==6;
    }
    const struct { int present; const char *name; } features[]={
        {avx,"AVX"}, {(leaf7>>3)&1,"BMI1"}, {(basic>>22)&1,"MOVBE"}, {(extended>>5)&1,"LZCNT"},
        {(basic>>23)&1,"POPCNT"}, {(basic>>20)&1,"SSE4.2"},
    };
    char missing[64]="";
    for (size_t i=0;i<sizeof(features)/sizeof(*features);++i) {
        if (features[i].present) continue;
        if (*missing) strcat(missing,", ");
        strcat(missing,features[i].name);
    }
    if (!*missing) return;
    unsigned words[12]={0};
    char brand[49]="";
    if (__get_cpuid_max(0x80000000,NULL)>=0x80000004)
        for (unsigned i=0;i<3;++i) __get_cpuid(0x80000002+i,&words[i*4],&words[i*4+1],&words[i*4+2],&words[i*4+3]);
    memcpy(brand,words,48);
    for (size_t n=strlen(brand); n && brand[n-1]==' '; --n) brand[n-1]=0;
    const char *name=brand;
    while (*name==' ') ++name;
    if (!*name) name="unknown processor";
    fprintf(stderr,"STOP: unsupported CPU %s: missing %s (needs Intel Core 4th generation or newer, or AMD Ryzen)\n",name,missing);
#ifdef _WIN32
    char text[512];
    snprintf(text,sizeof(text),"This processor cannot run the game:\n%s\n\nMissing instructions: %s\n\n"
             "The game uses instructions of the PS4's processor. They need an Intel Core of the 4th "
             "generation (Haswell, 2013) or newer, or an AMD Ryzen.",name,missing);
    MessageBoxA(NULL,text,"Diablo III",MB_OK|MB_ICONERROR|MB_SETFOREGROUND);
#endif
    exit(24);
}
#ifdef _WIN32
/* DCP_MEMORY_MAP=<seconds>: where the process's own memory is, that many seconds after start (01-research, "Memory on
 * small machines"). The address space is walked once: committed memory by kind (private, mapped views such as the guest
 * section, images), then the private allocations grouped by allocation base, the biggest first, marked when the base is
 * one of the process heaps or lies in the guest range. */
typedef struct { uintptr_t base; uint64_t bytes; unsigned regions; DWORD protect; } MapEntry;
static int by_bytes(const void *a, const void *b) {
    const uint64_t x=((const MapEntry *)a)->bytes, y=((const MapEntry *)b)->bytes;
    return x<y ? 1 : x>y ? -1 : 0;
}
static DWORD WINAPI memory_map_thread(LPVOID arg) {
    Sleep((DWORD)(uintptr_t)arg*1000);
    static MapEntry entries[8192];
    unsigned count=0;
    uint64_t kinds[3]={0}, small=0;
    MEMORY_BASIC_INFORMATION m;
    for (uintptr_t at=0; VirtualQuery((void *)at,&m,sizeof(m))==sizeof(m); at=(uintptr_t)m.BaseAddress+m.RegionSize) {
        if ((uintptr_t)m.BaseAddress+m.RegionSize<=at) break;
        if (m.State!=MEM_COMMIT) continue;
        kinds[m.Type==MEM_PRIVATE ? 0 : m.Type==MEM_MAPPED ? 1 : 2]+=m.RegionSize;
        if (m.Type!=MEM_PRIVATE) continue;
        unsigned i=0;
        while (i<count && entries[i].base!=(uintptr_t)m.AllocationBase) ++i;
        if (i==count) {
            if (count==8192) { small+=m.RegionSize; continue; }
            entries[count++]=(MapEntry){(uintptr_t)m.AllocationBase,0,0,m.Protect};
        }
        entries[i].bytes+=m.RegionSize;
        ++entries[i].regions;
    }
    HANDLE heaps[256];
    const DWORD heap_count=GetProcessHeaps(256,heaps);
    qsort(entries,count,sizeof(*entries),by_bytes);
    printf("Memory map: committed private %.0f MB, mapped views %.0f MB, images %.0f MB; %u private allocations\n",
           kinds[0]/1048576.0,kinds[1]/1048576.0,kinds[2]/1048576.0,count);
    uint64_t shown=0, heap_bytes=0;
    for (unsigned i=0;i<count;++i)
        for (DWORD h=0;h<heap_count && h<256;++h) if ((uintptr_t)heaps[h]==entries[i].base) heap_bytes+=entries[i].bytes;
    for (unsigned i=0;i<count && i<40;++i) {
        int heap=0;
        for (DWORD h=0;h<heap_count && h<256;++h) heap|=(uintptr_t)heaps[h]==entries[i].base;
        const int guest=entries[i].base>=0x1000000000ull && entries[i].base<0xfc00000000ull;
        printf("Memory map:   %#014llx %8.1f MB in %u regions, protect %#lx%s%s\n",(unsigned long long)entries[i].base,
               entries[i].bytes/1048576.0,entries[i].regions,entries[i].protect,heap ? ", a heap" : "",
               guest ? ", in the guest range" : "");
        shown+=entries[i].bytes;
    }
    uint64_t sizes[4]={0}; /* allocations < 1 MB, < 16 MB, < 64 MB, larger */
    for (unsigned i=0;i<count;++i) {
        const uint64_t b=entries[i].bytes;
        sizes[b<(1u<<20) ? 0 : b<(16u<<20) ? 1 : b<(64u<<20) ? 2 : 3]+=b;
    }
    printf("Memory map: the 40 above %.0f MB; heap bases %.0f MB of %lu heaps; by allocation size: <1 MB %.0f, "
           "<16 MB %.0f, <64 MB %.0f, larger %.0f MB%s\n",shown/1048576.0,heap_bytes/1048576.0,heap_count,
           sizes[0]/1048576.0,sizes[1]/1048576.0,sizes[2]/1048576.0,sizes[3]/1048576.0,small ? " (table full)" : "");
    fflush(stdout);
    return 0;
}
#endif
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    /* tools\build.ps1: the launcher's boot image builder on a prepared game folder, without starting anything. */
    if (argc == 4 && !strcmp(argv[1], "--prepare-image")) {
        char error[1024];
        if (dcp_build_boot_image(argv[2], argv[3], error, sizeof(error))) {
            fprintf(stderr, "Boot image failed: %s\n", error);
            return 1;
        }
        printf("Boot image written to %s\n", argv[3]);
        return 0;
    }
#ifndef _WIN32
    /* Keep host heap objects handed to the guest (thread handles, TLS) in the
       non-PIE brk heap, i.e. below 1 TiB: the guest packs pointers into 40 bits. */
    mallopt(M_ARENA_MAX,1);
    mallopt(M_MMAP_THRESHOLD,32*1024*1024);
#endif
    check_cpu();
    /* The PS4 user range must stay free of host allocations (GPU driver, heaps). */
    runtime_memory_reserve();
    /* Video core optimizations switched off by default (bits in gpu/shim/dcp_toggles.h):
     * DrawPipeline (bit 37), ParallelCopies (bit 17), and ThreadedRecording (bit 4) = 0x2000020010.
     * DrawPipeline + ThreadedRecording stall in FlushLabels/WaitRegMem during map loads, and
     * ParallelCopies worker threads deadlock on GPU-protected pages under Precise readbacks
     * (required for DS2 FaceGen; docs/01-research.md). DCP_DISABLE_OPTIMIZATIONS=<mask> overrides. */
    {
        extern uint64_t runtime_disabled_optimizations;
        const char *off=getenv("DCP_DISABLE_OPTIMIZATIONS");
        runtime_disabled_optimizations=off && *off ? strtoull(off,NULL,0) : 0x2000020010ULL;
        printf("Video core optimizations disabled: %#llx%s\n",(unsigned long long)runtime_disabled_optimizations,
               off && *off ? " (DCP_DISABLE_OPTIMIZATIONS)" : " (default)");
    }
#ifdef _WIN32
    /* The guest TCB needs one of the 64 TEB TLS slots before DLLs (Vulkan drivers) take them. */
    runtime_thread_tcb_offset();
#endif
    int cpu_only = 0, strict_imports = 0, check_imports = 0;
    unsigned timeout_seconds = 0;
    int skip_launcher = 0, force_launcher = 0, no_launcher = 0;
    const char *boot=NULL, *content_profile=NULL, *app0=NULL, *user_dir=NULL, *logs_dir=NULL, *log_file=NULL;
    const char *install_source=NULL;
    int first_option = 1;
    if (argc > 1 && strncmp(argv[1], "--", 2)) { boot = argv[1]; first_option = 2; }
    for (int i = first_option; i < argc; ++i) {
        if (!strcmp(argv[i], "--cpu-only")) cpu_only = 1;
        else if (!strcmp(argv[i], "--strict-imports")) strict_imports = 1;
        else if (!strcmp(argv[i], "--check-imports")) check_imports = 1;
        else if (!strcmp(argv[i], "--content-profile") && i+1<argc) content_profile=argv[++i];
        else if (!strcmp(argv[i], "--app0") && i+1<argc) app0=argv[++i];
        else if (!strcmp(argv[i], "--user") && i+1<argc) user_dir=argv[++i];
        else if (!strcmp(argv[i], "--logs") && i+1<argc) logs_dir=argv[++i];
        else if (!strcmp(argv[i], "--log") && i+1<argc) log_file=argv[++i];
        else if (!strcmp(argv[i], "--dcp-skip-launcher")) skip_launcher = 1;
        else if (!strcmp(argv[i], "--launcher")) force_launcher = 1;
        else if (!strcmp(argv[i], "--no-launcher")) no_launcher = 1; /* bring-up and tests: never show the launcher */
        else if (!strcmp(argv[i], "--timeout") && i+1<argc) timeout_seconds=(unsigned)strtoul(argv[++i],NULL,10);
        else if (!strcmp(argv[i], "--install") && i+1<argc) install_source=argv[++i];
        else {
            fprintf(stderr, "Unknown option: %s\nUsage: %s [boot.bin] [--cpu-only] [--strict-imports] [--check-imports] [--content-profile file] [--app0 dir] [--user dir] [--logs dir] [--log file] [--dcp-skip-launcher] [--launcher] [--no-launcher] [--timeout seconds] [--install pkg]\n", argv[i], argv[0]);
            return 1;
        }
    }
    static DcpPaths paths;
    const DcpPathRequest request={boot,content_profile,app0,user_dir,logs_dir};
    if (!dcp_resolve_paths(&request,&paths)) fail("cannot locate the game folders");
    boot=paths.boot; content_profile=paths.content_profile; app0=paths.app0; user_dir=paths.user_dir;
    char log_path[4200];
    if (runtime_log_start(paths.logs_dir,log_file,log_path,sizeof(log_path))) {
        time_t now=time(NULL);
        char stamp[32];
        strftime(stamp,sizeof(stamp),"%Y-%m-%dT%H:%M:%S",localtime(&now));
        printf("[run] %s\n[run] %s\n[run] log %s\n[run] prepared root %s\n",stamp,command_line(argc,argv),log_path,app0);
        atexit(runtime_log_flush);
    } else fprintf(stderr,"Cannot create the log %s\n",log_file ? log_file : paths.logs_dir);
    /* --install <pkg>: the launcher's install without its window (scripted installs, tests). */
    if (install_source) {
        const int failed=dcp_install_game(install_source,paths.app0,paths.image_dir);
        runtime_log_flush();
        return failed;
    }
    static char settings_file[4200];
    snprintf(settings_file,sizeof(settings_file),"%s/ds2.ini",user_dir);
    if (!cpu_only && !check_imports && !no_launcher) {
        DcpGraphicsCheck check_graphics=NULL;
#ifndef _WIN32
        check_graphics=dcp_check_vulkan;
#endif
        DcpLauncherConfig launcher={app0,paths.image_dir,user_dir,settings_file,paths.logs_dir,skip_launcher,force_launcher,check_graphics};
        DcpLauncherResult launched=dcp_launcher_run(&launcher);
        if (launched==DCP_LAUNCHER_QUIT) exit(0);
        if (launched==DCP_LAUNCHER_BLOCKED) exit(1);
    }
    if (!dcp_resolve_paths(&request,&paths)) fail("cannot locate the game folders");
    boot=paths.boot; content_profile=paths.content_profile; app0=paths.app0;
    DcpGameBuild game_build;
    const int known_build=dcp_game_build(paths.image_dir,&game_build);
    printf("DCP: game build %s\n",known_build ? game_build.label : "not a supported build");
    render_resolution=&dcp_resolutions[dcp_render_resolution(settings_file)];
    aspect_ratio=&dcp_aspect_ratios[dcp_aspect_ratio(settings_file)];
    render_target=dcp_render_target(render_resolution,aspect_ratio);
    runtime_dcp_set_neo_mode(render_target.pro_memory);
    runtime_set_language(dcp_text_language(settings_file));
    runtime_pad_set_settings_file(settings_file);
    runtime_vonline_configure(dcp_virtual_online(settings_file), user_dir);
    if (content_profile) {
        FILE *profile=fopen(content_profile,"rb");
        unsigned char data[28];
        if (!profile) fail("cannot open content profile");
        if (fread(data,1,sizeof(data),profile)!=sizeof(data) || fgetc(profile)!=EOF || memcmp(data,"DCPCONT1",8)) fail("invalid content profile");
        fclose(profile);
        uint32_t values[5];
        for (unsigned i=0;i<5;++i) {
            unsigned char *p=data+8+i*4;
            values[i]=(uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
        }
        runtime_content_configure(values);
    }
    if (app0) {
        runtime_file_configure(app0, user_dir ? user_dir : "user");
        const char *spike = getenv("DCP_BASTILLE_SPIKE");
        if (runtime_vonline_enabled() && !(spike && !strcmp(spike, "1")))
            invader_configure(app0, dcp_invader_chance(settings_file));
        runtime_content_addons(app0);
        char sfo[4096], id[16]="";
        snprintf(sfo,sizeof(sfo),"%s/sce_sys/param.sfo",app0);
        if (sfo_value(sfo,"INSTALL_DIR_SAVEDATA",id,sizeof(id),NULL) || sfo_value(sfo,"TITLE_ID",id,sizeof(id),NULL))
            runtime_savedata_configure(id);
        trophy_runtime_configure(app0, user_dir ? user_dir : "user");
    }
    dcpgpu_register_kernel();
#ifdef _WIN32
    SYSTEM_INFO system_info; GetSystemInfo(&system_info); page_size = system_info.dwPageSize;
    AddVectoredExceptionHandler(1, vectored_fault);
    dcpgpu_watch_writes=watch_writes;
    SetUnhandledExceptionFilter(unhandled_fault);
    if (getenv("DCP_STRICT_HANDLES")) {
        PROCESS_MITIGATION_STRICT_HANDLE_CHECK_POLICY strict={0};
        strict.RaiseExceptionOnInvalidHandleReference=1;
        strict.HandleExceptionsPermanentlyEnabled=1;
        if (!SetProcessMitigationPolicy(ProcessStrictHandleCheckPolicy,&strict,sizeof(strict)))
            fprintf(stderr,"DCP_STRICT_HANDLES: policy not set (%lu)\n",GetLastError());
    }
    if (timeout_seconds && !CreateThread(NULL,0,watchdog,(LPVOID)(uintptr_t)timeout_seconds,0,NULL))
        fprintf(stderr,"--timeout: watchdog not started (%lu)\n",GetLastError());
    if (getenv("DCP_MEMORY_MAP") && atoi(getenv("DCP_MEMORY_MAP"))>0)
        CloseHandle(CreateThread(NULL,0,memory_map_thread,(LPVOID)(uintptr_t)atoi(getenv("DCP_MEMORY_MAP")),0,NULL));
#else
    page_size = (size_t)sysconf(_SC_PAGESIZE);
    struct sigaction sa = {0}; sa.sa_sigaction = fault; sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    Dl_info self_info;
    if (dladdr((void *)main,&self_info)) exe_base=(uintptr_t)self_info.dli_fbase;
    struct sigaction dump = {0}; dump.sa_sigaction = thread_dump; dump.sa_flags = SA_SIGINFO|SA_RESTART;
    sigemptyset(&dump.sa_mask); sigaction(SIGUSR2, &dump, NULL);
    struct sigaction alarm_action = {0}; alarm_action.sa_sigaction = watchdog; alarm_action.sa_flags = SA_SIGINFO;
    sigemptyset(&alarm_action.sa_mask); sigaction(SIGALRM, &alarm_action, NULL);
    alarm(timeout_seconds); /* 0 disables the watchdog */
#endif
    FILE *f = fopen(boot, "rb");
    if (!f) fail("cannot open boot file; install the game from the launcher first");
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "DCPBOOT1", 8)) fail("bad boot file signature");
    uint64_t size = read64(f), entry = read64(f), ns = read64(f), nr = read64(f);
    import_count = read64(f);
    uint64_t capabilities = read64(f);
    if (capabilities & ~UINT64_C(1)) fail("unknown runtime capabilities");
    runtime_start(strict_imports ? 0 : capabilities);
    if (!size || size > 512*1024*1024 || entry >= size || !ns || ns > 64 || nr > 1000000 || import_count > 100000)
        fail("boot file limits exceeded");
    int native_libc=!strict_imports && (capabilities&1);
    uint64_t main_tls[4]={0};
    uint64_t nb=0,procparam=0;
    uint64_t *bindings=calloc(import_count ? import_count : 1,sizeof(*bindings));
    uint64_t *binding_kinds=calloc(import_count ? import_count : 1,sizeof(*binding_kinds));
    if (!bindings || !binding_kinds) fail("allocation failed");
    procparam=read64(f);
    for (int i=0;i<4;++i) main_tls[i]=read64(f);
    module_count=read64(f);
    if (!module_count || module_count>sizeof(modules)/sizeof(*modules)) fail("invalid module count");
    for (uint64_t m=0;m<module_count;++m) {
        LinkedModule *x=&modules[m];
        x->base=read64(f); x->size=read64(f); x->init=read64(f); x->tls_address=read64(f);
        x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=read64(f);
    }
    nb=read64(f);
    if (main_tls[1]>main_tls[2] || main_tls[2]>1024*1024 || main_tls[0]>size ||
        main_tls[1]>size-main_tls[0] || (main_tls[3] & (main_tls[3]-1)) || main_tls[3]>4096)
        fail("invalid eboot TLS metadata");
    for (uint64_t m=0;m<module_count;++m) {
        LinkedModule *x=&modules[m];
        if (x->base>=size || !x->size || x->size>size-x->base || x->init<x->base || x->init-x->base>=x->size ||
            (x->tls_module && (x->tls_address>=size || x->tls_memsz>size-x->tls_address || x->tls_memsz>1024*1024 ||
                               x->tls_filesz>x->tls_memsz || x->tls_module<2 || x->tls_module>7)))
            fail("invalid linked module metadata");
    }
    if (nb>import_count) fail("invalid binding count");
    for (uint64_t i=0;i<nb;++i) {
        uint64_t index=read64(f),address=read64(f),kind=read64(f);
        int inside=0;
        for (uint64_t m=0;m<module_count;++m)
            if (address>=modules[m].base && address-modules[m].base<modules[m].size) inside=1;
        if (index>=import_count || !inside || (kind!=1 && kind!=2) || bindings[index]) fail("invalid native binding");
        bindings[index]=address; binding_kinds[index]=kind;
    }
    Segment *segments = calloc(ns, sizeof(*segments));
    Reloc *relocs = calloc(nr ? nr : 1, sizeof(*relocs));
    names = calloc(import_count ? import_count : 1, sizeof(*names));
    if (!segments || !relocs || !names) fail("allocation failed");
    for (uint64_t i = 0; i < ns; ++i) {
        segments[i].address = read64(f);
        segments[i].size = read64(f);
        segments[i].flags = read64(f);
        if (segments[i].address > size || segments[i].size > size - segments[i].address ||
            segments[i].address % page_size || segments[i].flags > 7) fail("bad segment");
    }
    if (fread(names, 128, import_count, f) != import_count) fail("truncated import names");
    for (uint64_t i = 0; i < import_count; ++i)
        if (!memchr(names[i], 0, 128)) fail("unterminated import name");
    for (uint64_t i = 0; i < nr; ++i) {
        relocs[i].target = read64(f);
        relocs[i].kind = read64(f);
        relocs[i].value = read64(f);
        relocs[i].addend = read64(f);
        if (!mapped(segments, ns, relocs[i].target, 8) || relocs[i].kind > 2 ||
            (relocs[i].kind && relocs[i].value >= import_count) ||
            (relocs[i].kind != 2 && relocs[i].addend) || relocs[i].addend >= page_size) fail("bad relocation");
    }
    for (uint64_t m=0;m<module_count;++m)
        if (!mapped(segments,ns,modules[m].init,1) || (modules[m].tls_module && !mapped(segments,ns,modules[m].tls_address,modules[m].tls_memsz)))
            fail("unmapped module metadata");
    if (module_count && !mapped(segments,ns,procparam,64)) fail("unmapped procparam");
    for (uint64_t i=0;i<import_count;++i) {
        if (!bindings[i]) continue;
        if (!mapped(segments,ns,bindings[i],1)) fail("unmapped native export");
        if (binding_kinds[i]==1) {
            int executable=0;
            for (uint64_t s=0;s<ns;++s)
                if ((segments[s].flags&1) && bindings[i]>=segments[s].address &&
                    bindings[i]-segments[s].address<segments[s].size) executable=1;
            if (!executable) fail("native function is not executable");
        }
    }
    /* After the image, within a rel32 jump of every site: the red-zone trampolines (Windows) and the game's
     * hook stubs (runtime_d3.c). */
    const size_t code_room = 8u << 20;
    image = allocate(round_page(size) + code_room);
    if (fread(image, 1, size, f) != size || fgetc(f) != EOF) fail("incorrect memory image size");
    fclose(f);
    runtime_vonline_patch_image(image, size);
    if (!cpu_only && !dcpgpu_available()) puts("GPU: no video core in this build; running CPU-side only");
    else if (!cpu_only) {
        char title[128]="Dark Souls II: Scholar of the First Sin", serial[16]="UNKNOWN", sfo[4096];
        uint32_t attributes=0;
        snprintf(sfo,sizeof(sfo),"%s/sce_sys/param.sfo",app0 ? app0 : ".");
        sfo_value(sfo,"TITLE",title,sizeof(title),NULL);
        sfo_value(sfo,"TITLE_ID",serial,sizeof(serial),NULL);
        sfo_value(sfo,"ATTRIBUTE",NULL,0,&attributes);
        uint64_t sdk=0;
        if (procparam) memcpy(&sdk,image+procparam+16,8); /* procparam: size, magic, count, sdk_version */
        DcpGpuConfig gpu={title,serial,user_dir,settings_file,(uint32_t)sdk,attributes,1920,1080};
        gpu_enabled=1; /* page tracking starts while the rasterizer registers guest memory */
        if (dcpgpu_init(&gpu)) fail("GPU initialization failed");
        printf("GPU: window and Vulkan presenter ready; SDK 0x%08x, %u HLE symbols\n",(unsigned)sdk,dcpgpu_symbol_count());
    }
    unsigned char *traps = allocate(round_page((import_count + 1) * 32));
    unsigned char *data_traps = allocate((import_count + 1) * page_size);
    protect(data_traps, (import_count + 1) * page_size, 0);
    for (uint64_t i = 0; i < import_count; ++i) {
        unsigned char *t = traps + i * 32;
        /* SysV: mov edi, index; movabs rax, handler; jmp rax. No fake return values. */
        uint32_t index = (uint32_t)i;
        uintptr_t handler = (uintptr_t)unresolved;
        t[0] = 0x48; t[1] = 0x89; t[2] = 0xfe; /* mov rsi,rdi: preserve arg0 */
        t[3] = 0xbf; memcpy(t + 4, &index, 4);
        t[8] = 0x48; t[9] = 0xb8; memcpy(t + 10, &handler, 8);
        t[18] = 0xff; t[19] = 0xe0;
    }
    for (uint64_t i = 0; i < nr; ++i) {
        uintptr_t value = relocs[i].kind == 2 ? (uintptr_t)(data_traps + page_size * relocs[i].value + relocs[i].addend)
                        : relocs[i].kind == 1 ? (uintptr_t)(traps + 32 * relocs[i].value)
                        : (uintptr_t)image + relocs[i].value;
        if (relocs[i].kind) {
            uintptr_t resolved = runtime_resolve(names[relocs[i].value], relocs[i].kind == 2);
            if (resolved) value = resolved + relocs[i].addend;
            else if (native_libc && bindings[relocs[i].value]) {
                uint64_t address=bindings[relocs[i].value];
                if (binding_kinds[relocs[i].value]!=relocs[i].kind || !mapped(segments,ns,address,relocs[i].addend+1)) fail("native export kind/range mismatch");
                value=(uintptr_t)image+address+relocs[i].addend;
            }
        }
        memcpy(image + relocs[i].target, &value, 8);
    }
    if (check_imports) {
        /* Lists every import the game would stop at, without running it (needs the GPU
         * library: without --cpu-only its symbols are registered above). */
        unsigned char *checked=calloc(import_count ? import_count : 1,1);
        if (!checked) fail("allocation failed");
        uint64_t missing=0;
        for (uint64_t i=0;i<nr;++i) {
            uint64_t index=relocs[i].value;
            if (!relocs[i].kind || checked[index]) continue;
            checked[index]=1;
            if (runtime_resolve(names[index],relocs[i].kind==2) || (native_libc && bindings[index])) continue;
            printf("MISSING: %s (%s)\n",names[index],runtime_import_name(names[index]));
            ++missing;
        }
        printf("Imports: %" PRIu64 " missing\n",missing);
        runtime_log_flush();
        _exit(missing ? 1 : 0); /* no destructors: GPU threads are running */
    }
    if (render_resolution!=&dcp_resolutions[0] || aspect_ratio!=&dcp_aspect_ratios[0]) {
        char error[320];
        if (!known_build) fail_running("render resolution and aspect ratio need a supported game build");
        if (!dcp_apply_resolution(image,size,game_build.resolution_sites,game_build.resolution_site_count,
                                  &render_target,error,sizeof(error))) {
            char message[400];
            snprintf(message,sizeof(message),"%s, game build %s",error,game_build.label);
            fail_running(message);
        }
    }
    printf("DCP: render resolution %dx%d (%s)%s\n",render_target.width,render_target.height,render_resolution->key,
           render_target.pro_memory ? ", PS4 Pro memory path" : "");
    printf("DCP: Aspect ratio: %s, render target %dx%d\n",aspect_ratio->name,render_target.width,render_target.height);
    unsigned char *code=image+round_page(size);
    size_t code_used=0;
#ifdef _WIN32
    printf("Guest TCB loads redirected to the TEB TLS slot: %" PRIu64 "\n", patch_tcb_loads(segments, ns));
    const char *red_zone=getenv("DCP_RED_ZONE");
    if (!red_zone || strcmp(red_zone,"0")) {
        size_t trampolines=0;
        for (uint64_t i=0;i<ns;++i) {
            if (!(segments[i].flags&1)) continue;
            RedzoneReport r;
            if (redzone_protect(image,segments[i].address,segments[i].address+segments[i].size,code+trampolines,
                                code_room-trampolines,&r)) {
                printf("Red zone: no .eh_frame_hdr in the code segment at 0x%" PRIx64 "\n",segments[i].address);
                continue;
            }
            trampolines+=r.trampoline_bytes;
            printf("Red zone: segment 0x%" PRIx64 ": %zu functions, %zu leaf functions use it, %zu sites redirected, "
                   "%zu with jump tables skipped, %zu sites unfit, %zu stores uncovered\n",segments[i].address,
                   r.functions,r.leaf_functions,r.sites,r.skipped,r.unfit,r.uncovered);
        }
        printf("Red zone: %zu bytes of trampolines\n",trampolines);
        code_used=(trampolines+15)&~(size_t)15;
    } else puts("Red zone: protection off (DCP_RED_ZONE=0)");
#endif
    if (known_build) {
        int mode = 0, chance = 0, signs = 0, gold = 0, duels = 0, covenants = 0;
        const char *test = getenv("DCP_BASTILLE_SPIKE");
        if (runtime_vonline_enabled() && !(test && !strcmp(test, "1"))) {
            mode = dcp_sentinel_mode(settings_file, &chance);
            signs = dcp_sign_mode(settings_file, &gold);
            duels = dcp_duel_sign_mode(settings_file);
            covenants = dcp_covenant_mode(settings_file);
        }
        code_used+=runtime_ds2_hooks(image,size,entry,code+code_used,code_room-code_used,
                                    mode, chance, app0, signs, gold, duels, covenants);
    }
    protect(code,code_room,5);
    protect(traps, round_page((import_count + 1) * 32), 5);
    protect(image, round_page(size), 0);
    int executable_entry = 0;
    for (uint64_t i = 0; i < ns; ++i) {
        protect(image + segments[i].address, round_page(segments[i].size), (unsigned)segments[i].flags);
        if ((segments[i].flags & 1) && entry >= segments[i].address && entry - segments[i].address < segments[i].size)
            executable_entry = 1;
    }
    if (!executable_entry) fail("entry is not executable");
    printf("Mapped %" PRIu64 " bytes, %" PRIu64 " segments; applied %" PRIu64 " relocations\n", size, ns, nr);
    if (native_libc) {
        for (uint64_t m=0;m<module_count;++m) {
            int init_executable=0;
            for (uint64_t i=0;i<ns;++i)
                if ((segments[i].flags&1) && modules[m].init>=segments[i].address && modules[m].init-segments[i].address<segments[i].size) init_executable=1;
            if (!init_executable) fail("module init is not executable");
            if (modules[m].tls_module)
                runtime_set_module_tls(modules[m].tls_module,image+modules[m].tls_address,modules[m].tls_filesz,modules[m].tls_memsz);
        }
        runtime_set_main_tls(image+main_tls[0],main_tls[1],main_tls[2],main_tls[3]);
        runtime_thread_attach_main();
        runtime_orbis_fpu(); /* the PS4's floating-point state from the first guest code on */
        runtime_set_procparam(image+procparam);
        /* Dependencies start in link order (libc first), as the PS4 dynamic linker does. */
        for (uint64_t m=0;m<module_count;++m) {
            printf("Starting linked module %" PRIu64 " at image offset 0x%" PRIx64 "; native bindings=%" PRIu64 "\n",m,modules[m].init,nb);
            typedef int (ABI *ModuleInit)(uint64_t,void *,void *);
            int result=((ModuleInit)(image+modules[m].init))(0,NULL,NULL);
            printf("Module %" PRIu64 " initializer returned %d\n",m,result);
            if (result) fail("module initializer failed");
        }
    }
    printf("Entering original x86-64 code at guest offset 0x%" PRIx64 "\n", entry);
    entered_game=1;
    struct { uint64_t argc; const char *argv[2]; } params = {1, {"/app0/eboot.bin", NULL}};
#ifdef _WIN32
    typedef void (ABI *Entry)(void *, void (ABI *)(void));
    ((Entry)(image + entry))(&params, guest_exit);
#else
    /* The guest main thread runs on a stack below 1 TiB like PS4 stacks. */
    enum { MAIN_STACK=8*1024*1024 };
    unsigned char *stack=runtime_low_map(MAIN_STACK,PROT_READ|PROT_WRITE);
    if (!stack) fail("cannot allocate guest main stack");
    enter_on_stack(image+entry,&params,(void *)guest_exit,stack+MAIN_STACK-64);
#endif
    fail("entry unexpectedly returned");
}
