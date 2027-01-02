/* PS4 virtual memory: direct (physical) pool, flexible memory, reservations,
 * protection changes and queries. One sparse memfd backs the whole direct
 * pool, so any mapping of any physical range aliases the same storage.
 * Windows: a pagefile-backed section plays the memfd's part, and the PS4 user range is
 * reserved as one placeholder that views of the section replace (VirtualAlloc2/MapViewOfFile3,
 * as shadPS4 does); see the "host mappings" section below.
 * Guest addresses are placed below 1 TiB (PS4 user range): GPU descriptors
 * encode 40-bit addresses, so host-default 0x7f... addresses would not fit. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/falloc.h>
#elif defined(__APPLE__)
#include "orbis_pal/compat_macos.h"
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#endif
/* sceKernelGetDirectMemorySize on retail PS4: 5056 MiB. DCP_DMEM_MB raises it. */
static uint64_t pool_size_bytes(void) {
    static uint64_t size;
    if (!size) {
        const char *env = getenv("DCP_DMEM_MB");
        uint64_t mb = env ? strtoull(env, NULL, 10) : 0;
        if (mb < 5056 || mb > 16384) mb = 5056;
        size = mb * 1024 * 1024;
    }
    return size;
}
#define POOL_SIZE pool_size_bytes()
#define FLEXIBLE_SIZE (UINT64_C(448) * 1024 * 1024)
#define PAGE UINT64_C(16384)
#if defined(__ANDROID__) && defined(__aarch64__)
/* Android ARM64 kernels commonly use 39-bit user VA (512 GiB): keep host-low [16 GiB..32 GiB)
 * and PS4 user [32 GiB..256 GiB) cleanly below linker/stack (~0x7800000000) and inside 40-bit GCN. */
#define LOW_MIN  UINT64_C(0x0400000000)
#define USER_MIN UINT64_C(0x0800000000)
#define USER_MAX UINT64_C(0x4000000000)
#elif defined(__APPLE__)
/* Apple Silicon macOS reserves 4..~480 GiB for dyld shared cache / libmalloc / GPU carveouts;
 * 512..1008 GiB (0x80_0000_0000..0xFC_0000_0000) is 496 GiB of contiguous free < 1 TiB (40-bit) VA. */
#define LOW_MIN  UINT64_C(0x8000000000)
#define USER_MIN UINT64_C(0x8800000000)
#define USER_MAX UINT64_C(0xfc00000000)
#else
#define LOW_MIN  UINT64_C(0x0800000000)
#define USER_MIN UINT64_C(0x1000000000)
#define USER_MAX UINT64_C(0xfc00000000)
#endif
#define LIMIT 4096
#define INVALID ((int32_t)UINT32_C(0x80020016))
#define NO_MEMORY ((int32_t)UINT32_C(0x8002000c))
#define ACCESS ((int32_t)UINT32_C(0x8002000d))
#define NO_SPACE ((int32_t)UINT32_C(0x80020023))
#define MAP_FIXED_FLAG 0x10
#define MAP_NO_OVERWRITE 0x80
enum { KIND_RESERVED=1, KIND_DIRECT, KIND_FLEXIBLE };
typedef struct { uint64_t start, size; int type, used; } Block;
typedef struct { uintptr_t start, end; int kind, prot, type; uint64_t phys; } Vma;
typedef struct {
    uintptr_t start, end; uint64_t offset; int32_t protection, memory_type;
    uint32_t flags; char name[32];
} VirtualQueryInfo; /* flags: flexible, direct, stack, pooled, committed */
typedef struct { void *start; uint64_t offset, length; int8_t prot, type; int16_t reserved; int32_t operation; } BatchEntry;
_Static_assert(sizeof(VirtualQueryInfo)==72,"PS4 virtual query info layout");
_Static_assert(sizeof(BatchEntry)==32,"PS4 batch map entry layout");

/* Region table lock. Lookups (GPU per-draw queries, VirtualQuery, GPU page
 * protection) share it; map/unmap/protect take it exclusively. Both nest: code
 * under the lock may write guest memory, and a GPU-tracked page then faults into
 * runtime_memory_gpu_protect on the same thread. Readers nest because glibc's
 * default rwlock prefers readers; a thread holding it exclusively skips relocking.
 * The game's own arguments and results (pointers it passes in) are read before the lock and
 * written after it: such a page may be GPU-tracked, and its fault drains the draw pipe, whose
 * recording thread looks regions up here for every draw (a freeze while the game maps). */
/* A reader-preferring lock (glibc's default rwlock policy, which this design assumes): a new
 * reader waits only while a writer holds the lock, never for a writer that is merely waiting.
 * winpthread's rwlock (the Pthreads-w32 design) blocks new readers behind a waiting writer, and
 * with the GPU fault handler that made cycles: thread A holds a read lock and waits for a cache
 * lock, thread B holds that cache lock and needs a new read lock, writer C waits for A. Seen as
 * Diablo III's render threads hanging in WaitForSingle/MultipleObjects after the intro. */
static struct {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    unsigned readers, waiting;
    int writer;
} lock={PTHREAD_MUTEX_INITIALIZER,PTHREAD_COND_INITIALIZER,0,0,0};
static void table_rdlock(void) {
    pthread_mutex_lock(&lock.mutex);
    while (lock.writer) { ++lock.waiting; pthread_cond_wait(&lock.changed,&lock.mutex); --lock.waiting; }
    ++lock.readers;
    pthread_mutex_unlock(&lock.mutex);
}
static void table_wrlock(void) {
    pthread_mutex_lock(&lock.mutex);
    while (lock.writer || lock.readers) { ++lock.waiting; pthread_cond_wait(&lock.changed,&lock.mutex); --lock.waiting; }
    lock.writer=1;
    pthread_mutex_unlock(&lock.mutex);
}
static void table_unlock(void) {
    pthread_mutex_lock(&lock.mutex);
    if (lock.writer) lock.writer=0; else --lock.readers;
    /* A released writer lets readers in; the last reader out lets a writer in. */
    if (lock.waiting && !lock.readers) pthread_cond_broadcast(&lock.changed);
    pthread_mutex_unlock(&lock.mutex);
}
static __thread unsigned exclusive_depth;
/* Odd while a writer holds the lock; readers' region caches are valid for one even value. */
static uint64_t table_generation;
static void write_lock(void) {
    if (!exclusive_depth++) { table_wrlock(); __atomic_add_fetch(&table_generation,1,__ATOMIC_ACQ_REL); }
}
static void write_unlock(void) {
    if (!--exclusive_depth) { __atomic_add_fetch(&table_generation,1,__ATOMIC_RELEASE); table_unlock(); }
}
/* Read locks nest by count: only the outermost takes the lock. */
static __thread unsigned read_depth;
static void read_lock(void) { if (!exclusive_depth && !read_depth++) table_rdlock(); }
static void read_unlock(void) { if (!exclusive_depth && !--read_depth) table_unlock(); }
static Block blocks[LIMIT];
static Vma *vmas; static size_t vma_count, vma_capacity;
#if !defined(_WIN32) && !defined(__APPLE__)
static int pool_fd=-1;
#endif
static unsigned char *backing_base; /* second view of the pool: host writes bypass guest/GPU page protection */
#define FLEX_SPAN (UINT64_C(1024) * 1024 * 1024)
static uint64_t flex_bitmap[FLEX_SPAN/PAGE/64];
/* GPU hooks (dcpgpu): notified outside the lock, in order, after each operation. */
typedef void (*GpuRange)(uintptr_t address, uint64_t size);
static GpuRange hook_map, hook_unmap, hook_invalidate;
enum { HOOK_MAP, HOOK_UNMAP, HOOK_INVALIDATE };
typedef struct { int kind; uintptr_t address; uint64_t size; } PendingHook;
/* Grows: one locked operation (a batch map) can queue a notification per entry. */
static PendingHook *pending; static size_t pending_count, pending_capacity;
static size_t allocations, maps, flexible_maps, protects, queries, fixed_replaced;
static uint64_t live_bytes, flexible_bytes;

static int valid_alignment(uint64_t a) { return a >= PAGE && a <= POOL_SIZE && !(a & (a-1)); }
static uint64_t align_up(uint64_t n, uint64_t a) { return (n+a-1) & ~(a-1); }
static int host_prot(int prot) {
    /* GPU read/write bits (0x10/0x20) need host access for the future GPU backend. */
    return ((prot & 0x11) ? PROT_READ : 0) | ((prot & 0x22) ? PROT_WRITE|PROT_READ : 0) | ((prot & 4) ? PROT_EXEC|PROT_READ : 0);
}
#ifdef _WIN32
/* ---- host mappings (Windows) ----
 * [USER_MIN,USER_MAX) is covered by regions, each one placeholder or one view of the
 * section. Mapping a range carves it out as a single placeholder first: views overlapping
 * it are unmapped, placeholders coalesced and split, and the parts of views outside the
 * range mapped again with the page protections they had (GPU page tracking included). */
typedef struct { uintptr_t start, end; uint64_t phys; int mapped; } HostRegion;
typedef struct { uintptr_t start, end; DWORD protect; } ProtRun;
static HostRegion *regions; static size_t region_count, region_capacity;
static HANDLE section;
static DWORD win_prot(int prot) {
    if (prot & PROT_EXEC) return (prot & PROT_WRITE) ? PAGE_EXECUTE_READWRITE : (prot & PROT_READ) ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    if (prot & PROT_WRITE) return PAGE_READWRITE;
    return (prot & PROT_READ) ? PAGE_READONLY : PAGE_NOACCESS;
}
static void win_fail(const char *what, uintptr_t address, uint64_t size) {
    fprintf(stderr,"STOP: %s failed at %p (+0x%" PRIx64 "), error %lu\n",what,(void *)address,size,GetLastError());
    exit(21);
}
static size_t region_index(uintptr_t a) { /* first region with end > a */
    size_t lo=0, hi=region_count;
    while (lo<hi) { size_t mid=(lo+hi)/2; if (regions[mid].end<=a) lo=mid+1; else hi=mid; }
    return lo;
}
static void region_insert(size_t at, HostRegion r) {
    if (region_count==region_capacity) {
        size_t capacity=region_capacity ? region_capacity*2 : 256;
        HostRegion *next=realloc(regions,capacity*sizeof(*regions));
        if (!next) { fputs("Out of memory (host regions)\n",stderr); exit(1); }
        regions=next; region_capacity=capacity;
    }
    memmove(regions+at+1,regions+at,(region_count-at)*sizeof(*regions));
    regions[at]=r; ++region_count;
}
static void region_erase(size_t at, size_t n) {
    memmove(regions+at,regions+at+n,(region_count-at-n)*sizeof(*regions)); region_count-=n;
}
/* The guest range is reserved before anything else can be placed there (runtime_start). */
void runtime_memory_reserve(void) {
    if (region_count) return;
    if (!VirtualAlloc2(NULL,(void *)USER_MIN,USER_MAX-USER_MIN,MEM_RESERVE|MEM_RESERVE_PLACEHOLDER,PAGE_NOACCESS,NULL,0))
        win_fail("reserving the PS4 address range (link with --disable-high-entropy-va)",USER_MIN,USER_MAX-USER_MIN);
    region_insert(0,(HostRegion){USER_MIN,USER_MAX,0,0});
}
/* Guest memory committed only as the game maps it (pool(); from Supermedo/bloodborne_pc, where it was the fallback
 * for a pool that did not fit Windows' commit limit, RAM + page file, at once). */
static int commit_on_map;
static void commit_backing(uint64_t phys, uint64_t size) {
    if (!commit_on_map || VirtualAlloc(backing_base+phys,size,MEM_COMMIT,PAGE_READWRITE)) return;
    fprintf(stderr,"Runtime: cannot commit %" PRIu64 " MiB more guest memory (error %lu): Windows' "
            "page file is too small; let Windows manage its size\n",size>>20,GetLastError());
    win_fail("committing guest memory",(uintptr_t)(backing_base+phys),size);
}
static void view_map(const HostRegion *r, DWORD protect) {
    DWORD initial=protect==PAGE_NOACCESS ? PAGE_READWRITE : protect, old;
    commit_backing(r->phys,r->end-r->start);
    if (!MapViewOfFile3(section,GetCurrentProcess(),(void *)r->start,r->phys,r->end-r->start,MEM_REPLACE_PLACEHOLDER,initial,NULL,0))
        win_fail("MapViewOfFile3",r->start,r->end-r->start);
    if (initial!=protect && !VirtualProtect((void *)r->start,r->end-r->start,protect,&old))
        win_fail("VirtualProtect",r->start,r->end-r->start);
}
static size_t save_protections(uintptr_t start, uintptr_t end, ProtRun **runs, size_t count, size_t *capacity) {
    for (uintptr_t at=start; at<end;) {
        MEMORY_BASIC_INFORMATION m;
        if (!VirtualQuery((void *)at,&m,sizeof(m))) win_fail("VirtualQuery",at,0);
        uintptr_t next=(uintptr_t)m.BaseAddress+m.RegionSize;
        if (next>end) next=end;
        if (count==*capacity) { *capacity=*capacity ? *capacity*2 : 16; *runs=realloc(*runs,*capacity*sizeof(**runs)); }
        (*runs)[count++]=(ProtRun){at,next,m.Protect};
        at=next;
    }
    return count;
}
/* Leaves [a,b) as exactly one unmapped placeholder; returns its region index. */
static size_t carve_host(uintptr_t a, uintptr_t b) {
    size_t first=region_index(a), last=first;
    if (first==region_count || regions[first].start>a) win_fail("guest range outside the reservation",a,b-a);
    while (last<region_count && regions[last].start<b) ++last;
    if (regions[last-1].end<b) win_fail("guest range outside the reservation",a,b-a);
    uintptr_t lo=regions[first].start, hi=regions[last-1].end;
    HostRegion left=regions[first], right=regions[last-1];
    int keep_left=left.mapped && lo<a, keep_right=right.mapped && b<hi;
    if (first==last-1 && !left.mapped && lo==a && hi==b) return first;
    ProtRun *runs=NULL; size_t nruns=0, capacity=0, left_runs=0;
    if (keep_left) left_runs=nruns=save_protections(lo,a,&runs,nruns,&capacity);
    if (keep_right) nruns=save_protections(b,hi,&runs,nruns,&capacity);
    for (size_t i=first;i<last;++i) if (regions[i].mapped) {
        if (!UnmapViewOfFile2(GetCurrentProcess(),(void *)regions[i].start,MEM_PRESERVE_PLACEHOLDER))
            win_fail("UnmapViewOfFile2",regions[i].start,regions[i].end-regions[i].start);
    }
    if (last-first>1 && !VirtualFree((void *)lo,hi-lo,MEM_RELEASE|MEM_COALESCE_PLACEHOLDERS))
        win_fail("coalescing placeholders",lo,hi-lo);
    region_erase(first,last-first);
    region_insert(first,(HostRegion){lo,hi,0,0});
    size_t at=first;
    if (lo<a) {
        if (!VirtualFree((void *)lo,a-lo,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)) win_fail("splitting a placeholder",lo,a-lo);
        regions[at].end=a;
        region_insert(at+1,(HostRegion){a,hi,0,0});
        if (keep_left) {
            regions[at].phys=left.phys; regions[at].mapped=1;
            view_map(&regions[at],PAGE_READWRITE);
        }
        ++at;
    }
    if (b<hi) {
        if (!VirtualFree((void *)a,b-a,MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)) win_fail("splitting a placeholder",a,b-a);
        regions[at].end=b;
        region_insert(at+1,(HostRegion){b,hi,0,0});
        if (keep_right) {
            regions[at+1].phys=right.phys+(b-right.start); regions[at+1].mapped=1;
            view_map(&regions[at+1],PAGE_READWRITE);
        }
    }
    for (size_t i=0;i<nruns;++i) {
        DWORD old;
        if (runs[i].protect!=PAGE_READWRITE && !VirtualProtect((void *)runs[i].start,runs[i].end-runs[i].start,runs[i].protect,&old))
            win_fail("restoring page protection",runs[i].start,runs[i].end-runs[i].start);
    }
    (void)left_runs;
    free(runs);
    return at;
}
static int host_map(uintptr_t address, uint64_t size, int prot, int reserved, uint64_t phys) {
    size_t i=carve_host(address,address+size);
    if (reserved) return 0;
    regions[i].phys=phys; regions[i].mapped=1;
    view_map(&regions[i],win_prot(prot));
    return 0;
}
static int host_unmap(uintptr_t address, uint64_t size) { carve_host(address,address+size); return 0; }
static int host_protect(uintptr_t address, uint64_t size, int prot) {
    DWORD protect=win_prot(prot), old;
    uintptr_t end=address+size;
    for (size_t i=region_index(address); i<region_count && regions[i].start<end; ++i) {
        if (!regions[i].mapped) continue;
        uintptr_t a=regions[i].start>address ? regions[i].start : address, b=regions[i].end<end ? regions[i].end : end;
        if (!VirtualProtect((void *)a,b-a,protect,&old)) return -1;
    }
    return 0;
}
/* Released pages read as zero when reused, like the memfd's punched holes. */
static void host_discard(uint64_t phys, uint64_t size) { commit_backing(phys,size); memset(backing_base+phys,0,size); }
/* Direct memory occupies [0,POOL_SIZE) of the section, flexible memory [POOL_SIZE,+FLEX_SPAN). */
static int pool(void) {
    if (backing_base) return 0;
    runtime_memory_reserve();
    uint64_t bytes=POOL_SIZE+FLEX_SPAN;
    /* The pool is reserved and committed as the game maps it (commit_backing). Committed whole, the 6 GB section
     * charged Windows' commit limit (RAM + page file) for what the game never maps: Diablo III maps about 4.7 GB of
     * direct memory and a little flexible memory, and its process took about 10 GB of commit on a 16 GB machine
     * (2026-11-10; 01-research, "Memory on small machines"). DCP_GUEST_COMMIT_AT_ONCE=1 commits it whole, as
     * before, when it fits. */
    const char *at_once=getenv("DCP_GUEST_COMMIT_AT_ONCE");
    if (at_once && at_once[0]=='1')
        section=CreateFileMapping2(INVALID_HANDLE_VALUE,NULL,FILE_MAP_ALL_ACCESS,PAGE_EXECUTE_READWRITE,SEC_COMMIT,bytes,NULL,NULL,0);
    if (!section) {
        section=CreateFileMapping2(INVALID_HANDLE_VALUE,NULL,FILE_MAP_ALL_ACCESS,PAGE_EXECUTE_READWRITE,SEC_RESERVE,bytes,NULL,NULL,0);
        if (section) {
            commit_on_map=1;
            printf("Runtime: %" PRIu64 " MiB of guest memory reserved, committed as the game maps it\n",bytes>>20);
        }
    }
    if (!section) { fprintf(stderr,"Runtime: cannot create %" PRIu64 " MiB of guest memory (error %lu); is the page file large enough?\n",bytes>>20,GetLastError()); return -1; }
    backing_base=MapViewOfFile3(section,GetCurrentProcess(),NULL,0,bytes,0,PAGE_READWRITE,NULL,0);
    return backing_base ? 0 : -1;
}
#elif defined(__APPLE__)
static int pool(void) {
    if (backing_base) return 0;
    runtime_memory_reserve();
    void *view = NULL;
    if (orbis_mach_pool_create((size_t)(POOL_SIZE + FLEX_SPAN), &view) != 0) return -1;
    backing_base = (unsigned char *)view;
    return 0;
}
void runtime_memory_reserve(void) {}
static int in_user_range(uintptr_t address, uint64_t size) {
    return address >= USER_MIN && address < USER_MAX && size <= USER_MAX - address;
}
static int host_map(uintptr_t address, uint64_t size, int prot, int reserved, uint64_t phys) {
    if (!in_user_range(address, size)) return -1;
    int rc = !reserved
        ? orbis_mach_pool_alias(backing_base, phys, (void *)address, (size_t)size, prot)
        : orbis_mach_unalias_guard((void *)address, (size_t)size);
    if (rc != 0) fprintf(stderr, "Runtime: Mach VM mapping of %p (+0x%" PRIx64 ") failed: %s\n",
                         (void *)address, size, strerror(errno));
    return rc;
}
static int host_unmap(uintptr_t address, uint64_t size) { return host_map(address, size, PROT_NONE, 1, 0); }
static int host_protect(uintptr_t address, uint64_t size, int prot) {
    if (!in_user_range(address, size)) return -1;
    static uintptr_t apple_page = 0;
    if (!apple_page) {
        long ps = sysconf(_SC_PAGESIZE);
        apple_page = ps > 4096 ? (uintptr_t)ps : 4096u;
    }
    uintptr_t pa = address & ~(apple_page - 1);
    uintptr_t pb = (address + size + apple_page - 1) & ~(apple_page - 1);
    if (pa < USER_MIN) pa = USER_MIN;
    if (pb > USER_MAX) pb = USER_MAX;
    return pb > pa ? mprotect((void *)pa, pb - pa, prot) : 0;
}
static void host_discard(uint64_t phys, uint64_t size) {
    if (backing_base) madvise(backing_base + phys, (size_t)size, MADV_FREE);
}
#else
/* Direct memory occupies [0,POOL_SIZE) of the memfd, flexible memory [POOL_SIZE,+FLEX_SPAN). */
static int pool(void) {
    if (pool_fd>=0) return 0;
    runtime_memory_reserve();
    pool_fd=memfd_create("dcp-guest-memory", MFD_CLOEXEC);
    if (pool_fd<0 || ftruncate(pool_fd,(off_t)(POOL_SIZE+FLEX_SPAN))) return -1;
    void *view=mmap(NULL,POOL_SIZE+FLEX_SPAN,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_NORESERVE,pool_fd,0);
    if (view==MAP_FAILED) return -1;
    backing_base=view;
    return 0;
}
/* The whole PS4 user range is claimed up front, so a host allocation can never land inside it;
 * every later guest mapping replaces part of this reservation (MAP_FIXED stays inside it). */
void runtime_memory_reserve(void) {
    static int reserved;
    if (reserved) return;
    void *base=mmap((void *)USER_MIN,USER_MAX-USER_MIN,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE|MAP_FIXED_NOREPLACE,-1,0);
    if (base!=(void *)USER_MIN) {
        fprintf(stderr,"STOP: cannot reserve the PS4 address range %p-%p (%s)\n",(void *)USER_MIN,(void *)USER_MAX,
                base==MAP_FAILED ? strerror(errno) : "the kernel placed it elsewhere");
        exit(21);
    }
    reserved=1;
}
static int in_user_range(uintptr_t address, uint64_t size) {
    return address>=USER_MIN && address<USER_MAX && size<=USER_MAX-address;
}
static int host_map(uintptr_t address, uint64_t size, int prot, int reserved, uint64_t phys) {
    if (!in_user_range(address,size)) return -1;
    void *mapped = !reserved
        ? mmap((void *)address,size,prot,MAP_SHARED|MAP_FIXED,pool_fd,(off_t)phys)
        : mmap((void *)address,size,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE|MAP_FIXED,-1,0);
    if (mapped==MAP_FAILED) fprintf(stderr,"Runtime: host mapping of %p (+0x%" PRIx64 ") failed: %s\n",(void *)address,size,strerror(errno));
    return mapped==MAP_FAILED ? -1 : 0;
}
static int host_unmap(uintptr_t address, uint64_t size) { return host_map(address,size,PROT_NONE,1,0); }
static int host_protect(uintptr_t address, uint64_t size, int prot) {
    return in_user_range(address,size) ? mprotect((void *)address,size,prot) : -1;
}
static void host_discard(uint64_t phys, uint64_t size) {
    fallocate(pool_fd,FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,(off_t)phys,(off_t)size);
}
#endif
static void queue_hook(int kind, uintptr_t address, uint64_t size) {
    GpuRange hook = kind==HOOK_MAP ? hook_map : kind==HOOK_UNMAP ? hook_unmap : hook_invalidate;
    if (!hook) return;
    if (pending_count==pending_capacity) {
        size_t capacity=pending_capacity ? pending_capacity*2 : 64;
        PendingHook *grown=realloc(pending,capacity*sizeof(*grown));
        if (!grown) { fputs("STOP: GPU hook queue allocation failed\n",stderr); exit(21); }
        pending=grown; pending_capacity=capacity;
    }
    pending[pending_count++]=(PendingHook){kind,address,size};
}
/* Runs queued GPU notifications; callers invoke it after dropping the lock. */
static void flush_hooks(void) {
    for (;;) {
        write_lock();
        if (!pending_count) { write_unlock(); return; }
        PendingHook h=pending[0];
        memmove(pending,pending+1,--pending_count*sizeof(*pending));
        GpuRange hook = h.kind==HOOK_MAP ? hook_map : h.kind==HOOK_UNMAP ? hook_unmap : hook_invalidate;
        write_unlock();
        if (hook) hook(h.address,h.size);
    }
}
static int flex_test(uint64_t page) { return (int)((flex_bitmap[page/64]>>(page%64))&1); }
static void flex_set(uint64_t first, uint64_t count, int used) {
    for (uint64_t p=first;p<first+count;++p) {
        if (used) flex_bitmap[p/64]|=UINT64_C(1)<<(p%64); else flex_bitmap[p/64]&=~(UINT64_C(1)<<(p%64));
    }
}
static uint64_t flex_alloc(uint64_t size) {
    uint64_t pages=size/PAGE, total=FLEX_SPAN/PAGE, run=0;
    for (uint64_t p=0;p<total;++p) {
        run = flex_test(p) ? 0 : run+1;
        if (run==pages) { flex_set(p+1-pages,pages,1); return POOL_SIZE+(p+1-pages)*PAGE; }
    }
    return UINT64_MAX;
}
static void flex_free(uint64_t phys, uint64_t size) {
    flex_set((phys-POOL_SIZE)/PAGE,size/PAGE,0);
    host_discard(phys,size);
}
static size_t vma_index(uintptr_t a) { /* first VMA with end > a */
    size_t lo=0, hi=vma_count;
    while (lo<hi) { size_t mid=(lo+hi)/2; if (vmas[mid].end<=a) lo=mid+1; else hi=mid; }
    return lo;
}
static int vma_insert(size_t at, Vma v) {
    if (vma_count==vma_capacity) {
        size_t capacity=vma_capacity ? vma_capacity*2 : 256;
        Vma *next=realloc(vmas,capacity*sizeof(*vmas));
        if (!next) return -1;
        vmas=next; vma_capacity=capacity;
    }
    memmove(vmas+at+1,vmas+at,(vma_count-at)*sizeof(*vmas));
    vmas[at]=v; ++vma_count; return 0;
}
static void vma_erase(size_t at, size_t n) {
    memmove(vmas+at,vmas+at+n,(vma_count-at-n)*sizeof(*vmas)); vma_count-=n;
}
static int split_at(uintptr_t a) {
    size_t i=vma_index(a);
    if (i==vma_count || vmas[i].start>=a) return 0;
    Vma right=vmas[i];
    right.start=a;
    /* Direct and flexible mappings both have a backing offset (flexible: in the pool's flexible span). */
    if (right.kind!=KIND_RESERVED) right.phys+=a-vmas[i].start;
    vmas[i].end=a;
    return vma_insert(i+1,right);
}
/* Range [start,end) split on its edges; returns the first index inside it. */
static size_t carve(uintptr_t start, uintptr_t end, int *error) {
    *error = split_at(start) || split_at(end);
    return vma_index(start);
}
static int covered(uintptr_t start, uintptr_t end, int allow_reserved) {
    size_t i=vma_index(start); uintptr_t at=start;
    for (; at<end; ++i) {
        if (i==vma_count || vmas[i].start>at || (!allow_reserved && vmas[i].kind==KIND_RESERVED)) return 0;
        at=vmas[i].end;
    }
    return 1;
}
static int overlaps(uintptr_t start, uintptr_t end, int ignore_reserved) {
    for (size_t i=vma_index(start); i<vma_count && vmas[i].start<end; ++i)
        if (!ignore_reserved || vmas[i].kind!=KIND_RESERVED) return 1;
    return 0;
}
/* First-fit search in the PS4 user range, starting from the hint. */
static uintptr_t find_free(uintptr_t hint, uint64_t size, uint64_t alignment) {
    uintptr_t at=align_up(hint<USER_MIN ? USER_MIN : hint, alignment);
    for (size_t i=vma_index(at); at+size<=USER_MAX; ++i) {
        if (i==vma_count || vmas[i].start>=at+size) return at;
        at=align_up(vmas[i].end,alignment);
    }
    return 0;
}
static void drop_range(uintptr_t start, uintptr_t end) {
    int error; size_t i=carve(start,end,&error), n=0;
    while (i+n<vma_count && vmas[i+n].end<=end && vmas[i+n].start>=start) {
        if (vmas[i+n].kind==KIND_FLEXIBLE) {
            flexible_bytes-=vmas[i+n].end-vmas[i+n].start;
            flex_free(vmas[i+n].phys,vmas[i+n].end-vmas[i+n].start);
        }
        ++n;
    }
    vma_erase(i,n);
}
/* A MAP_FIXED over guest mappings replaces them, so the GPU retires its view of the range first,
 * while the old pages are still mapped, as direct_unmap does: the GPU's unmap can write
 * GPU-modified data back to the guest, and that has to land in the old pages, not in the mapping
 * that replaces them. Without the lock, since the GPU's unmap waits for threads that take it. The
 * GPU's unmap cannot be undone (its texture cache frees the images), so callers run the map's own
 * checks first and retire only a map that passes them. Returns whether the GPU was told; when the
 * map still fails, the caller calls announce_mapped_locked so the GPU gets back what stays. */
static int retire_fixed(const void *address, uint64_t size, int flags) {
    if (!hook_unmap || !(flags & MAP_FIXED_FLAG) || (flags & MAP_NO_OVERWRITE)) return 0;
    uintptr_t start=(uintptr_t)address;
    if (!start || start%PAGE || !size) return 0;
    uint64_t length=align_up(size,PAGE);
    read_lock();
    int mapped=overlaps(start,start+length,1);
    read_unlock();
    if (mapped) hook_unmap(start,length);
    return mapped;
}
/* The GPU hears again about the mappings in a range retire_fixed retired for a map that failed. */
static void announce_mapped_locked(const void *address, uint64_t size) {
    uintptr_t start=(uintptr_t)address, end=start+align_up(size,PAGE);
    for (size_t i=vma_index(start); i<vma_count && vmas[i].start<end; ++i)
        if (vmas[i].kind!=KIND_RESERVED) {
            uintptr_t a=vmas[i].start>start ? vmas[i].start : start, b=vmas[i].end<end ? vmas[i].end : end;
            queue_hook(HOOK_MAP,a,b-a);
        }
}
/* Places a host mapping; with MAP_FIXED it replaces what the guest had there. Callers that map
 * memory the GPU can see with MAP_FIXED call retire_fixed first. */
static int32_t place(void **inout, uint64_t size, int prot, int flags, uint64_t alignment,
                     int kind, int type, uint64_t phys) {
    uintptr_t address=(uintptr_t)*inout;
    if (flags & MAP_FIXED_FLAG) {
        if (!address || address%PAGE) return INVALID;
        if ((flags & MAP_NO_OVERWRITE) && overlaps(address,address+size,1)) return NO_MEMORY;
    } else {
        address=find_free(address,size,alignment);
        if (!address) return NO_MEMORY;
    }
    if (host_map(address,size,host_prot(prot),kind==KIND_RESERVED,phys)) return NO_MEMORY;
    if ((flags & MAP_FIXED_FLAG) && kind!=KIND_RESERVED)
        for (size_t i=vma_index(address); i<vma_count && vmas[i].start<address+size; ++i)
            if (vmas[i].kind!=KIND_RESERVED) ++fixed_replaced;
    void *mapped=(void *)address;
    drop_range(address,address+size);
    if (vma_insert(vma_index(address),(Vma){address,address+size,kind,prot,type,phys})) return NO_MEMORY;
    if (kind==KIND_FLEXIBLE) flexible_bytes+=size;
    if (kind!=KIND_RESERVED) queue_hook(HOOK_MAP,address,size);
    *inout=mapped;
    return 0;
}
static int block_type(uint64_t phys) {
    for (int i=0;i<LIMIT;++i)
        if (blocks[i].used && phys>=blocks[i].start && phys-blocks[i].start<blocks[i].size) return blocks[i].type;
    return -1;
}
static int direct_range_allocated(uint64_t phys, uint64_t size) {
    for (uint64_t at=phys; at<phys+size;) {
        int found=0;
        for (int i=0;i<LIMIT;++i) if (blocks[i].used && at>=blocks[i].start && at-blocks[i].start<blocks[i].size) {
            at=blocks[i].start+blocks[i].size; found=1; break;
        }
        if (!found) return 0;
    }
    return 1;
}

static ABI uint64_t direct_size(void) { return POOL_SIZE; }
uint64_t runtime_memory_flexible_available(void) {
    read_lock();
    uint64_t used=flexible_bytes;
    read_unlock();
    return used<FLEXIBLE_SIZE ? FLEXIBLE_SIZE-used : 0;
}
static ABI int32_t direct_allocate(int64_t low, int64_t high, uint64_t size,
                                  uint64_t alignment, int type, int64_t *out) {
    if (!alignment) alignment = PAGE;
    if (!out || low < 0 || high < 0 || !size || size % PAGE || !valid_alignment(alignment) || type < 0 || type > 10)
        return INVALID;
    uint64_t end = (uint64_t)high < POOL_SIZE ? (uint64_t)high : POOL_SIZE;
    if ((uint64_t)low >= end || size > end - (uint64_t)low) return NO_SPACE;
    write_lock();
    if (pool()) { write_unlock(); return NO_MEMORY; }
    uint64_t start = align_up((uint64_t)low, alignment);
    int slot = -1;
    for (int i=0; i<LIMIT; ++i) if (!blocks[i].used) { slot=i; break; }
    for (;;) {
        if (slot<0 || start > end || size > end-start) { write_unlock(); return NO_SPACE; }
        int overlap = 0;
        for (int i=0; i<LIMIT; ++i) {
            Block b = blocks[i];
            if (b.used && start < b.start+b.size && b.start < start+size) {
                start = align_up(b.start+b.size, alignment); overlap = 1; break;
            }
        }
        if (!overlap) break;
    }
    blocks[slot] = (Block){start, size, type, 1};
    ++allocations; live_bytes += size;
    write_unlock();
    *out = (int64_t)start;
    printf("Runtime: direct allocation offset=0x%" PRIx64 ", size=%" PRIu64 " bytes, type=%d\n", start, size, type);
    return 0;
}
/* The checks map_direct_locked makes before it changes anything; also run before retire_fixed. */
static int32_t direct_map_refused_locked(uint64_t size, int prot, int64_t physical, uint64_t alignment) {
    if (!alignment) alignment=PAGE;
    if (physical < 0 || (uint64_t)physical % PAGE || !size || size % PAGE || !valid_alignment(alignment) ||
        (prot & ~0x37)) return INVALID;
    if (!direct_range_allocated((uint64_t)physical,size)) return INVALID;
    return 0;
}
static int32_t map_direct_locked(void **out, uint64_t size, int prot, int flags, int64_t physical, uint64_t alignment) {
    if (!out) return INVALID;
    int32_t refused=direct_map_refused_locked(size,prot,physical,alignment);
    if (refused) return refused;
    if (!alignment) alignment=PAGE;
    int32_t result=place(out,size,prot,flags,alignment,KIND_DIRECT,block_type((uint64_t)physical),(uint64_t)physical);
    if (!result) ++maps;
    return result;
}
static ABI int32_t direct_map(void **out, uint64_t size, int prot, int flags, int64_t physical, uint64_t alignment) {
    if (!out) return INVALID;
    void *address=*out, *fixed=address;
    read_lock();
    int32_t refused=direct_map_refused_locked(size,prot,physical,alignment);
    read_unlock();
    int retired=!refused && retire_fixed(fixed,size,flags);
    write_lock();
    size_t replaced=fixed_replaced;
    int32_t result=map_direct_locked(&address,size,prot,flags,physical,alignment);
    replaced=fixed_replaced-replaced;
    if (result && retired) announce_mapped_locked(fixed,size);
    write_unlock();
    flush_hooks();
    if (!result) {
        *out=address;
        printf("Runtime: mapped direct memory %p, size=%" PRIu64 ", prot=0x%x%s\n", address, size, prot,
               replaced ? " (over a mapping)" : "");
    }
    return result;
}
static ABI int32_t direct_map_named(void **out, uint64_t size, int prot, int flags, int64_t physical,
                                    uint64_t alignment, const char *name) {
    (void)name; return direct_map(out,size,prot,flags,physical,alignment);
}
static int32_t unmap_locked(uintptr_t start, uint64_t size) {
    if (start%PAGE || !size) return INVALID;
    uint64_t end=start+align_up(size,PAGE);
    for (size_t i=vma_index(start); i<vma_count && vmas[i].start<end; ++i)
        if (vmas[i].kind!=KIND_RESERVED) {
            uintptr_t a=vmas[i].start>start ? vmas[i].start : start, b=vmas[i].end<end ? vmas[i].end : end;
            queue_hook(HOOK_UNMAP,a,b-a);
        }
    for (size_t i=vma_index(start); i<vma_count && vmas[i].start<end; ++i) {
        uintptr_t a=vmas[i].start>start ? vmas[i].start : start, b=vmas[i].end<end ? vmas[i].end : end;
        if (host_unmap(a,b-a)) return INVALID;
    }
    drop_range(start,end);
    return 0;
}
static ABI int32_t direct_unmap(void *address, uint64_t size) {
    /* The GPU forgets the range before it disappears (as shadPS4's early GPU unmap). */
    if (hook_unmap && !((uintptr_t)address%PAGE) && size) hook_unmap((uintptr_t)address,align_up(size,PAGE));
    write_lock();
    size_t before=pending_count;
    int32_t result=unmap_locked((uintptr_t)address,size);
    pending_count=before; /* already notified above */
    write_unlock();
    return result;
}
static ABI int32_t direct_release(uint64_t start, uint64_t size) {
    if (start % PAGE || size % PAGE) return INVALID;
    if (!size) return 0;
    write_lock();
    if (!direct_range_allocated(start,size)) { write_unlock(); return INVALID; }
    /* Mappings of released physical pages disappear with them. */
    for (size_t i=0; i<vma_count;) {
        Vma v=vmas[i];
        uint64_t length=v.end-v.start;
        if (v.kind==KIND_DIRECT && v.phys<start+size && start<v.phys+length) {
            uint64_t a=v.phys>start ? v.phys : start, b=v.phys+length<start+size ? v.phys+length : start+size;
            unmap_locked(v.start+(a-v.phys),b-a);
            i=vma_index(v.start);
            continue;
        }
        ++i;
    }
    for (int i=0; i<LIMIT; ++i) {
        Block *b=&blocks[i];
        if (!b->used || b->start>=start+size || start>=b->start+b->size) continue;
        uint64_t a=b->start>start ? b->start : start, e=b->start+b->size<start+size ? b->start+b->size : start+size;
        Block left=*b, right=*b;
        left.size=a-b->start; right.start=e; right.size=b->start+b->size-e;
        b->used=0;
        if (left.size) *b=left;
        if (right.size) for (int j=0;j<LIMIT;++j) if (!blocks[j].used) { blocks[j]=right; break; }
        live_bytes-=e-a;
    }
    host_discard(start,size); /* zero on reuse */
    write_unlock();
    flush_hooks();
    return 0;
}
/* The checks map_flexible_locked makes before it changes anything (pool() aside: it needs the
 * write lock); also run before retire_fixed. */
static int32_t flexible_map_refused_locked(uint64_t size, int prot) {
    if (!size || size%PAGE || (prot & ~0x37)) return INVALID;
    if (flexible_bytes+size>FLEXIBLE_SIZE) return NO_MEMORY;
    return 0;
}
static int32_t map_flexible_locked(void **inout, uint64_t size, int prot, int flags) {
    if (!inout) return INVALID;
    int32_t refused=flexible_map_refused_locked(size,prot);
    if (refused) return refused;
    if (pool()) return NO_MEMORY;
    uint64_t phys=flex_alloc(size);
    if (phys==UINT64_MAX) return NO_MEMORY;
    int32_t result=place(inout,size,prot,flags,PAGE,KIND_FLEXIBLE,0,phys);
    if (result) flex_free(phys,size); else ++flexible_maps;
    return result;
}
static ABI int32_t map_flexible(void **inout, uint64_t size, int prot, int flags) {
    if (!inout) return INVALID;
    void *address=*inout, *fixed=address;
    read_lock();
    int32_t refused=flexible_map_refused_locked(size,prot);
    read_unlock();
    int retired=!refused && retire_fixed(fixed,size,flags);
    write_lock();
    int32_t result=map_flexible_locked(&address,size,prot,flags);
    if (result && retired) announce_mapped_locked(fixed,size);
    write_unlock();
    flush_hooks();
    if (!result) {
        *inout=address;
        printf("Runtime: mapped flexible memory %p, size=%" PRIu64 ", prot=0x%x\n", address, size, prot);
    } else fprintf(stderr,"Runtime: flexible map of %" PRIu64 " bytes failed (0x%x), in use=%" PRIu64 "\n",
                 size, (unsigned)result, flexible_bytes);
    return result;
}
static ABI int32_t map_flexible_named(void **inout, uint64_t size, int prot, int flags, const char *name) {
    (void)name; return map_flexible(inout,size,prot,flags);
}
static ABI int32_t release_flexible(void *address, uint64_t size) { return direct_unmap(address,size); }
/* POSIX mmap as libc uses it: anonymous memory from the flexible pool. File mappings fail with
 * ENODEV (no guest file descriptor can be mapped). */
static ABI void *posix_mmap(void *address, uint64_t size, int prot, int flags, int fd, int64_t offset) {
    if (!(flags & 0x1000) || fd!=-1 || offset) { *runtime_errno()=19; return (void *)-1; }
    void *out=address;
    int32_t r=map_flexible(&out,(size+PAGE-1)&~(PAGE-1),prot,flags & 0x10);
    if (r) { *runtime_errno()=12; return (void *)-1; }
    return out;
}
static ABI int32_t posix_msync(void *address, uint64_t size, int flags) { (void)address; (void)size; (void)flags; return 0; }
static ABI int32_t reserve_range(void **inout, uint64_t size, int flags, uint64_t alignment) {
    if (!alignment) alignment=PAGE;
    if (!inout || !size || size%PAGE || !valid_alignment(alignment)) return INVALID;
    void *address=*inout;
    write_lock();
    if ((flags & MAP_FIXED_FLAG) && overlaps((uintptr_t)address,(uintptr_t)address+size,0)) {
        write_unlock(); return NO_MEMORY;
    }
    int32_t result=place(&address,size,0,flags,alignment,KIND_RESERVED,0,0);
    write_unlock();
    if (!result) {
        *inout=address;
        printf("Runtime: reserved virtual range %p, size=%" PRIu64 "\n", address, size);
    }
    return result;
}
static int32_t protect_locked(uintptr_t start, uint64_t size, int prot, int type) {
    uintptr_t end=start+align_up(size,PAGE);
    start&=~(uintptr_t)(PAGE-1);
    if ((prot & ~0x37) || !covered(start,end,0)) return INVALID;
    if (host_protect(start,end-start,host_prot(prot))) return INVALID;
    int error; size_t i=carve(start,end,&error);
    if (error) return NO_MEMORY;
    for (; i<vma_count && vmas[i].start<end; ++i) { vmas[i].prot=prot; if (type>=0) vmas[i].type=type; }
    queue_hook(HOOK_INVALIDATE,start,end-start);
    ++protects;
    return 0;
}
static ABI int32_t kernel_mprotect(const void *address, uint64_t size, int prot) {
    write_lock();
    int32_t result=protect_locked((uintptr_t)address,size,prot,-1);
    write_unlock();
    flush_hooks();
    return result;
}
static ABI int32_t query_protection(void *address, void **start, void **end, uint32_t *prot) {
    read_lock();
    size_t i=vma_index((uintptr_t)address);
    if (i==vma_count || vmas[i].start>(uintptr_t)address || vmas[i].kind==KIND_RESERVED) {
        read_unlock(); return ACCESS;
    }
    /* Report the whole contiguous run with identical protection. */
    size_t first=i, last=i;
    while (first && vmas[first-1].end==vmas[first].start && vmas[first-1].kind!=KIND_RESERVED && vmas[first-1].prot==vmas[i].prot) --first;
    while (last+1<vma_count && vmas[last+1].start==vmas[last].end && vmas[last+1].kind!=KIND_RESERVED && vmas[last+1].prot==vmas[i].prot) ++last;
    const uintptr_t run_start=vmas[first].start, run_end=vmas[last].end;
    const uint32_t run_prot=(uint32_t)vmas[i].prot;
    __atomic_add_fetch(&queries,1,__ATOMIC_RELAXED);
    read_unlock();
    if (start) *start=(void *)run_start;
    if (end) *end=(void *)run_end;
    if (prot) *prot=run_prot;
    return 0;
}
static ABI int32_t virtual_query(const void *address, int flags, VirtualQueryInfo *info, uint64_t info_size) {
    if (!info || info_size!=sizeof(*info)) return INVALID;
    read_lock();
    size_t i=vma_index((uintptr_t)address);
    if (i==vma_count || (vmas[i].start>(uintptr_t)address && !(flags & 1))) { read_unlock(); return ACCESS; }
    Vma v=vmas[i];
    __atomic_add_fetch(&queries,1,__ATOMIC_RELAXED);
    read_unlock();
    memset(info,0,sizeof(*info));
    info->start=v.start; info->end=v.end;
    info->offset=v.kind==KIND_DIRECT ? v.phys : 0;
    info->protection=v.prot; info->memory_type=v.type;
    info->flags=(v.kind==KIND_FLEXIBLE ? 1u : 0) | (v.kind==KIND_DIRECT ? 2u : 0) | (v.kind!=KIND_RESERVED ? 16u : 0);
    strcpy(info->name, v.kind==KIND_RESERVED ? "reserved" : v.kind==KIND_DIRECT ? "direct" : "flexible");
    return 0;
}
static ABI int32_t direct_memory_type(uint64_t phys, int *type, void **start, void **end) {
    read_lock();
    for (int i=0;i<LIMIT;++i) if (blocks[i].used && phys>=blocks[i].start && phys-blocks[i].start<blocks[i].size) {
        const Block b=blocks[i];
        read_unlock();
        if (type) *type=b.type;
        if (start) *start=(void *)(uintptr_t)b.start;
        if (end) *end=(void *)(uintptr_t)(b.start+b.size);
        return 0;
    }
    read_unlock();
    return ACCESS;
}
static ABI int32_t batch_map2(BatchEntry *entries, int count, int *processed, int flags) {
    if (!entries || count<0) return INVALID;
    /* One entry at a time, each copied from the game's memory before the locks and a map's start
     * written back after them. A fixed map retires the GPU's view of what it replaces (without the
     * lock, retire_fixed) only when it passes its checks and is about to run; the entries after a
     * failed one never touch the GPU. */
    int32_t result=0; int done=0;
    for (; done<count; ++done) {
        BatchEntry entry=entries[done], *e=&entry;
        void *fixed=e->start;
        int retired=0, map=e->operation==0 || e->operation==3;
        if (map) {
            read_lock();
            int32_t refused=e->operation==0
                ? direct_map_refused_locked(e->length,(uint8_t)e->prot,(int64_t)e->offset,0)
                : flexible_map_refused_locked(e->length,(uint8_t)e->prot);
            read_unlock();
            retired=!refused && retire_fixed(fixed,e->length,flags);
        }
        write_lock();
        switch (e->operation) {
        case 0: result=map_direct_locked(&e->start,e->length,(uint8_t)e->prot,flags,(int64_t)e->offset,0); break;
        case 1: result=unmap_locked((uintptr_t)e->start,e->length); break;
        case 2: result=protect_locked((uintptr_t)e->start,e->length,(uint8_t)e->prot,-1); break;
        case 3: result=map_flexible_locked(&e->start,e->length,(uint8_t)e->prot,flags); break;
        case 4: result=protect_locked((uintptr_t)e->start,e->length,(uint8_t)e->prot,e->type); break;
        default: result=INVALID;
        }
        if (result && retired) announce_mapped_locked(fixed,e->length);
        write_unlock();
        flush_hooks();
        if (result) break;
        if (map) entries[done].start=e->start;
    }
    if (processed) *processed=done;
    return result;
}
static ABI int32_t batch_map(BatchEntry *entries, int count, int *processed) {
    return batch_map2(entries,count,processed,MAP_FIXED_FLAG);
}
static ABI int32_t main_allocate(uint64_t size, uint64_t alignment, int type, int64_t *out) {
    return direct_allocate(0,(int64_t)POOL_SIZE,size,alignment,type,out);
}
/* Largest free direct-memory range in [low,high) at the given alignment. */
static ABI int32_t direct_available(int64_t low, int64_t high, uint64_t alignment, int64_t *out_start, uint64_t *out_size) {
    if (!alignment) alignment=PAGE;
    if (!out_start || !out_size || low<0 || high<=low || !valid_alignment(alignment)) return INVALID;
    uint64_t end=(uint64_t)high<POOL_SIZE ? (uint64_t)high : POOL_SIZE, best=0, best_start=0;
    read_lock();
    for (uint64_t at=(uint64_t)low; at<end;) {
        uint64_t next=end, resume=end;
        for (int i=0;i<LIMIT;++i) if (blocks[i].used && blocks[i].start+blocks[i].size>at && blocks[i].start<next) {
            next=blocks[i].start>at ? blocks[i].start : at; resume=blocks[i].start+blocks[i].size;
        }
        uint64_t start=align_up(at,alignment);
        if (next>start && next-start>best) { best=next-start; best_start=start; }
        if (next==end) break;
        at=resume>at ? resume : at+PAGE;
    }
    read_unlock();
    if (!best) return NO_SPACE;
    *out_start=(int64_t)best_start; *out_size=best;
    return 0;
}
/* Memory pools: Expand adds direct memory to the pool, Reserve takes virtual space, Commit maps
 * free pool pages into it (possibly as several physical runs), Decommit gives them back. */
#define POOL_CHUNKS 64
static struct { uint64_t phys, pages; unsigned char *used; } pool_chunks[POOL_CHUNKS];
static ABI int32_t pool_expand(int64_t low, int64_t high, uint64_t size, uint64_t alignment, int64_t *out) {
    if (!out || !size || size%(64*1024)) return INVALID;
    int64_t start;
    int32_t r=direct_allocate(low,high,size,alignment ? alignment : 64*1024,0,&start);
    if (r) return r;
    *out=start;
    write_lock();
    int slot=-1;
    for (int i=0;i<POOL_CHUNKS;++i) if (!pool_chunks[i].pages) { slot=i; break; }
    unsigned char *used=slot>=0 ? calloc(size/PAGE,1) : NULL;
    if (used) pool_chunks[slot].phys=(uint64_t)start, pool_chunks[slot].pages=size/PAGE, pool_chunks[slot].used=used;
    write_unlock();
    if (!used) return NO_MEMORY;
    printf("Runtime: memory pool expanded by %" PRIu64 " bytes at 0x%" PRIx64 "\n",size,(uint64_t)start);
    return 0;
}
static ABI int32_t pool_reserve(void *address, uint64_t size, uint64_t alignment, int flags, void **out) {
    if (!out) return INVALID;
    *out=address;
    return reserve_range(out,size,flags,alignment ? alignment : 64*1024);
}
/* Longest free run (at most want pages) in the pool; marks it used. */
static int pool_take_locked(uint64_t want, uint64_t *phys, uint64_t *pages) {
    for (int c=0;c<POOL_CHUNKS;++c) for (uint64_t p=0;p<pool_chunks[c].pages;) {
        if (pool_chunks[c].used[p]) { ++p; continue; }
        uint64_t n=0;
        while (p+n<pool_chunks[c].pages && n<want && !pool_chunks[c].used[p+n]) ++n;
        memset(pool_chunks[c].used+p,1,n);
        *phys=pool_chunks[c].phys+p*PAGE; *pages=n;
        return 1;
    }
    return 0;
}
static void pool_give_locked(uint64_t phys, uint64_t size) {
    for (int c=0;c<POOL_CHUNKS;++c)
        if (pool_chunks[c].pages && phys>=pool_chunks[c].phys && phys<pool_chunks[c].phys+pool_chunks[c].pages*PAGE) {
            memset(pool_chunks[c].used+(phys-pool_chunks[c].phys)/PAGE,0,size/PAGE);
            return;
        }
}
static ABI int32_t pool_commit(void *address, uint64_t size, int type, int prot, int flags) {
    (void)flags;
    if (!address || (uintptr_t)address%PAGE || !size || size%PAGE) return INVALID;
    /* One physical run per step; GPU notifications drain between steps (bounded queue). */
    for (uint64_t done=0; done<size;) {
        uint64_t phys, pages;
        write_lock();
        if (!pool_take_locked((size-done)/PAGE,&phys,&pages)) { write_unlock(); return NO_MEMORY; }
        void *at=(char *)address+done;
        int32_t r=place(&at,pages*PAGE,prot,MAP_FIXED_FLAG,PAGE,KIND_DIRECT,type,phys);
        if (r) pool_give_locked(phys,pages*PAGE);
        write_unlock();
        flush_hooks();
        if (r) return r;
        done+=pages*PAGE;
    }
    return 0;
}
static ABI int32_t pool_decommit(void *address, uint64_t size, int flags) {
    (void)flags;
    uintptr_t start=(uintptr_t)address, end=start+size;
    if (start%PAGE || !size || size%PAGE) return INVALID;
    /* One mapped region per step, returned to the pool and left reserved. */
    for (uintptr_t at=start; at<end;) {
        write_lock();
        size_t i=vma_index(at);
        while (i<vma_count && vmas[i].end<=at) ++i;
        if (i>=vma_count || vmas[i].start>=end) { write_unlock(); break; }
        uintptr_t a=vmas[i].start>at ? vmas[i].start : at, b=vmas[i].end<end ? vmas[i].end : end;
        int32_t r=0;
        if (vmas[i].kind!=KIND_RESERVED) {
            if (vmas[i].kind==KIND_DIRECT) pool_give_locked(vmas[i].phys+(a-vmas[i].start),b-a);
            r=unmap_locked(a,b-a);
            void *p=(void *)a;
            if (!r) r=place(&p,b-a,0,MAP_FIXED_FLAG,PAGE,KIND_RESERVED,0,0);
        }
        write_unlock();
        flush_hooks();
        if (r) return r;
        at=b;
    }
    return 0;
}
/* Names a range for the debugger only. */
static ABI int32_t set_virtual_range_name(void *address,uint64_t size,const char *name) {
    (void)address; (void)size;
    return name ? 0 : (int32_t)UINT32_C(0x8002000e); /* EFAULT */
}
static const RuntimeExport exports[]={
    {"mmap",posix_mmap}, {"msync",posix_msync},
    {"sceKernelAllocateMainDirectMemory",main_allocate}, {"sceKernelAvailableDirectMemorySize",direct_available},
    {"sceKernelMemoryPoolExpand",pool_expand}, {"sceKernelMemoryPoolReserve",pool_reserve},
    {"sceKernelMemoryPoolCommit",pool_commit}, {"sceKernelMemoryPoolDecommit",pool_decommit},
    {"sceKernelGetDirectMemorySize",direct_size}, {"sceKernelAllocateDirectMemory",direct_allocate},
    {"sceKernelMapDirectMemory",direct_map}, {"sceKernelMapNamedDirectMemory",direct_map_named},
    {"sceKernelReleaseDirectMemory",direct_release}, {"sceKernelMunmap",direct_unmap}, {"munmap",direct_unmap},
    {"sceKernelMapFlexibleMemory",map_flexible}, {"sceKernelMapNamedFlexibleMemory",map_flexible_named},
    {"sceKernelReleaseFlexibleMemory",release_flexible}, {"sceKernelReserveVirtualRange",reserve_range},
    {"sceKernelMprotect",kernel_mprotect}, {"sceKernelQueryMemoryProtection",query_protection},
    {"sceKernelVirtualQuery",virtual_query}, {"sceKernelGetDirectMemoryType",direct_memory_type},
    {"sceKernelBatchMap",batch_map}, {"sceKernelBatchMap2",batch_map2},
    {"sceKernelSetVirtualRangeName",set_virtual_range_name},
};
uintptr_t runtime_memory_resolve(const char *name) {
    /* Direct-memory NIDs are exercised by test_runtime.c before names are loaded. */
    if (!strcmp(name, "pO96TwzOm5E#libkernel")) return (uintptr_t)direct_size;
    if (!strcmp(name, "rTXw65xmLIA#libkernel")) return (uintptr_t)direct_allocate;
    if (!strcmp(name, "L-Q3LEjIbgA#libkernel")) return (uintptr_t)direct_map;
    if (!strcmp(name, "MBuItvba6z8#libkernel")) return (uintptr_t)direct_release;
    if (!strcmp(name, "cQke9UuBQOk#libkernel")) return (uintptr_t)direct_unmap;
    return RUNTIME_LOOKUP(exports,name);
}
/* Host-owned memory the guest can see (image, stacks, trampolines) lives in
 * [LOW_MIN, USER_MIN): PS4 code packs pointers into 40-bit fields. */
static uintptr_t low_next=LOW_MIN;
void *runtime_low_map(size_t size, int prot) {
    size=align_up(size,PAGE);
    write_lock();
#ifdef _WIN32
    void *p=NULL;
    while (!p && low_next+size<=USER_MIN) {
        p=VirtualAlloc((void *)low_next,size,MEM_RESERVE|MEM_COMMIT,win_prot(prot));
        low_next+=size+UINT64_C(65536); /* unmapped gap catches overruns; allocation granularity */
    }
    write_unlock();
    return p;
#elif defined(__APPLE__)
    void *p = orbis_mach_alloc_low(&low_next, LOW_MIN, USER_MIN, size, prot);
    if (p && low_next + PAGE <= USER_MIN) low_next += PAGE; /* unmapped guard gap */
    write_unlock();
    return p;
#else
    void *p=MAP_FAILED;
    while (low_next+size<=USER_MIN) {
        p=mmap((void *)low_next,size,prot,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
        if (p!=MAP_FAILED && p!=(void *)low_next) { munmap(p,size); p=MAP_FAILED; } /* kernel without MAP_FIXED_NOREPLACE */
        low_next+=size+PAGE; /* unmapped gap catches overruns */
        if (p!=MAP_FAILED) break;
    }
    write_unlock();
    return p==MAP_FAILED ? NULL : p;
#endif
}
#ifndef _WIN32
/* Thread and fiber stacks are never unmapped, which would give the address back to nothing but this allocator;
 * released ones wait here by size, with their pages returned to the kernel. */
typedef struct IdleStack { size_t size; struct IdleStack *next; } IdleStack;
static pthread_mutex_t stacks_lock=PTHREAD_MUTEX_INITIALIZER;
static IdleStack *idle_stacks;
#define STACK_GUARD ((size_t)16384)
void *runtime_stack_acquire(size_t size) {
    size=align_up(size,PAGE);
    pthread_mutex_lock(&stacks_lock);
    for (IdleStack **at=&idle_stacks;*at;at=&(*at)->next)
        if ((*at)->size==size) {
            char *stack=(char *)*at-STACK_GUARD;
            *at=(*at)->next;
            pthread_mutex_unlock(&stacks_lock);
            return stack;
        }
    pthread_mutex_unlock(&stacks_lock);
    void *stack=runtime_low_map(size,PROT_READ|PROT_WRITE);
    if (stack && mprotect(stack,STACK_GUARD,PROT_NONE)) return NULL;
    return stack;
}
/* The caller's thread must have stopped running on the stack. */
void runtime_stack_release(void *stack,size_t size) {
    size=align_up(size,PAGE);
    char *usable=(char *)stack+STACK_GUARD;
#ifdef __APPLE__
    madvise(usable,size-STACK_GUARD,MADV_FREE);
#else
    madvise(usable,size-STACK_GUARD,MADV_DONTNEED);
#endif
    IdleStack *idle=(IdleStack *)usable;
    idle->size=size;
    pthread_mutex_lock(&stacks_lock);
    idle->next=idle_stacks;
    idle_stacks=idle;
    pthread_mutex_unlock(&stacks_lock);
}
#endif
/* ---- GPU library interface (the video core registers its page hooks here) ---- */
/* Video core optimizations switched off for diagnostics (gpu/shim/dcp_toggles.h); 0: all on. */
uint64_t runtime_disabled_optimizations;
/* Speculative readers of guest memory (GPU draw-preparation workers) register a recovery
 * point: a fault on that thread jumps back to it instead of terminating (loader.c). */
__thread sigjmp_buf *runtime_fault_recover;
void runtime_memory_set_gpu_hooks(GpuRange map, GpuRange unmap, GpuRange invalidate) {
    write_lock();
    hook_map=map; hook_unmap=unmap; hook_invalidate=invalidate;
    for (size_t i=0;i<vma_count;++i) if (vmas[i].kind!=KIND_RESERVED) queue_hook(HOOK_MAP,vmas[i].start,vmas[i].end-vmas[i].start);
    write_unlock();
    flush_hooks();
}
/* Small writes (labels, fences, WriteData) store each byte once, in aligned single stores of 8,
 * 4, 2 or 1 bytes. A C runtime memcpy may copy 4 to 7 bytes as two overlapping stores; a copy
 * thread preempted between them can store part of a label again after the guest saw it and freed
 * the block that held it (heap corruption). Larger writes still use memcpy. */
static void store_once(unsigned char *dst, const unsigned char *src, uint64_t n) {
    if (n > 64) { memcpy(dst,src,n); return; }
    while (n) {
        const uintptr_t at=(uintptr_t)dst;
        if (n>=8 && !(at&7)) {
            uint64_t v; memcpy(&v,src,8); __atomic_store_n((uint64_t *)dst,v,__ATOMIC_RELEASE); dst+=8; src+=8; n-=8;
        } else if (n>=4 && !(at&3)) {
            uint32_t v; memcpy(&v,src,4); __atomic_store_n((uint32_t *)dst,v,__ATOMIC_RELEASE); dst+=4; src+=4; n-=4;
        } else if (n>=2 && !(at&1)) {
            uint16_t v; memcpy(&v,src,2); __atomic_store_n((uint16_t *)dst,v,__ATOMIC_RELEASE); dst+=2; src+=2; n-=2;
        } else {
            __atomic_store_n(dst,*src,__ATOMIC_RELEASE); ++dst; ++src; --n;
        }
    }
}
/* Writes through the backing view; 0 when part of the range has no backing. */
int runtime_memory_write_backing(uintptr_t address, const void *data, uint64_t size) {
    read_lock();
    int ok=1;
    for (uintptr_t at=address, end=address+size; at<end && ok;) {
        size_t i=vma_index(at);
        if (i==vma_count || vmas[i].start>at || vmas[i].kind==KIND_RESERVED) { ok=0; break; }
        uint64_t n=(vmas[i].end<end ? vmas[i].end : end)-at;
        store_once(backing_base+vmas[i].phys+(at-vmas[i].start),(const unsigned char *)data+(at-address),n);
        at+=n;
    }
    read_unlock();
    return ok;
}
/* Per-thread cache of recently found regions for the GPU's per-draw queries:
 * entries hold for as long as the table generation they were read at. */
typedef struct { uint64_t generation; uintptr_t start, end; int kind; } CachedRegion;
static __thread CachedRegion region_cache[8];
static __thread unsigned region_cache_next;
static const CachedRegion *cached_region(uintptr_t address) {
    uint64_t generation=__atomic_load_n(&table_generation,__ATOMIC_ACQUIRE);
    if (generation & 1) return NULL;
    for (unsigned i=0;i<8;++i) {
        const CachedRegion *c=&region_cache[i];
        if (c->generation==generation && c->end && c->start<=address && address<c->end) return c;
    }
    return NULL;
}
/* Called under the read lock after a lookup of address. */
static void cache_region(size_t i) {
    uint64_t generation=__atomic_load_n(&table_generation,__ATOMIC_ACQUIRE);
    if (i==vma_count || (generation & 1)) return;
    region_cache[region_cache_next++ % 8]=(CachedRegion){generation,vmas[i].start,vmas[i].end,vmas[i].kind};
}
/* Mapped length from address, up to size, across adjacent mappings. */
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size) {
    const CachedRegion *c=cached_region(address);
    if (c && c->kind!=KIND_RESERVED && size<=c->end-address) return size;
    read_lock();
    { size_t i=vma_index(address); if (i<vma_count && vmas[i].start<=address) cache_region(i); }
    uint64_t length=0;
    for (size_t i=vma_index(address); i<vma_count && length<size; ++i) {
        if (vmas[i].start>address+length || vmas[i].kind==KIND_RESERVED) break;
        length=vmas[i].end-address;
    }
    read_unlock();
    return length<size ? length : size;
}
/* Region around address: [start,end) mapped or a gap; 0 past the last mapping. */
int runtime_memory_region(uintptr_t address, uintptr_t *start, uintptr_t *end, int *mapped) {
    const CachedRegion *c=cached_region(address);
    if (c) { *start=c->start; *end=c->end; *mapped=c->kind!=KIND_RESERVED; return 1; }
    read_lock();
    size_t i=vma_index(address);
    int found=i<vma_count;
    if (found && vmas[i].start<=address) {
        cache_region(i);
        *start=vmas[i].start; *end=vmas[i].end; *mapped=vmas[i].kind!=KIND_RESERVED;
    } else if (found) {
        *start=i ? vmas[i-1].end : 0; *end=vmas[i].start; *mapped=0;
    }
    read_unlock();
    return found;
}
/* GPU page tracking: restrict host access, never beyond the guest's own protection. */
void runtime_memory_gpu_protect(uintptr_t address, uint64_t size, int read, int write) {
    read_lock();
    for (size_t i=vma_index(address); i<vma_count && vmas[i].start<address+size; ++i) {
        if (vmas[i].kind==KIND_RESERVED) continue;
        uintptr_t a=vmas[i].start>address ? vmas[i].start : address;
        uintptr_t b=vmas[i].end<address+size ? vmas[i].end : address+size;
        int guest=host_prot(vmas[i].prot);
        int want=(read ? PROT_READ : 0)|(write ? PROT_WRITE|PROT_READ : 0)|(guest & PROT_EXEC);
        host_protect(a,b-a,guest & want);
    }
    read_unlock();
}
/* Host view of a guest range, for the GPU backend: the range must be mapped. */
int runtime_memory_is_mapped(uintptr_t address, uint64_t size) {
    const CachedRegion *c=cached_region(address);
    if (c && c->kind!=KIND_RESERVED && size<=c->end-address) return 1;
    read_lock();
    int result=covered(address,address+size,0);
    read_unlock();
    return result;
}
void runtime_memory_report(void) {
    printf("Runtime: direct memory allocations=%zu, maps=%zu, live=%" PRIu64 ", budget=%" PRIu64 "\n",
           allocations, maps, live_bytes, POOL_SIZE);
    printf("Runtime: flexible maps=%zu, in use=%" PRIu64 ", protects=%zu, queries=%zu, regions=%zu\n",
           flexible_maps, flexible_bytes, protects, queries, vma_count);
    printf("Runtime: fixed maps over mapped memory=%zu\n", fixed_replaced);
}
