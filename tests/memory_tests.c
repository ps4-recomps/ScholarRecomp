/* Focused tests of the guest memory layer on Windows (tools/test.ps1): splitting mappings,
 * the flexible pool's accounting, writes through the backing view. Includes the
 * implementation so its tables can be checked directly. */
#include "runtime.h"
#include <stdio.h>
#include <string.h>
int32_t *runtime_errno(void) { static int32_t value; return &value; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    for (size_t i=0;i<count;++i) if (!strcmp(table[i].name,name)) return (uintptr_t)table[i].function;
    return 0;
}
#include "../src/runtime_memory.c"

static int checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL %d: %s\n",__LINE__,#x); } } while(0)

/* A flexible mapping split by a partial unmap keeps each half's own backing: the right half's
 * offset moves with it (it once stayed at the left half's, so unmapping the right half freed the
 * left half's pages and the next flexible map aliased them). */
static void test_flexible_split(void) {
    unsigned char *split=NULL;
    CHECK(map_flexible((void **)&split,8*PAGE,3,0)==0);
    if (!split) return;
    split[0]=0x11; split[3*PAGE]=0x33; split[7*PAGE]=0x77;
    CHECK(direct_unmap(split+4*PAGE,4*PAGE)==0);
    CHECK(flexible_bytes==4*PAGE);
    void *other=NULL;
    CHECK(map_flexible(&other,4*PAGE,3,0)==0);
    if (other) {
        memset(other,0x22,4*PAGE);
        CHECK(split[0]==0x11 && split[3*PAGE]==0x33);
        CHECK(direct_unmap(other,4*PAGE)==0);
    }
    /* Split again in the middle; the backing view writes where the guest reads. */
    CHECK(direct_unmap(split,2*PAGE)==0);
    unsigned char patch=0x5a;
    CHECK(runtime_memory_write_backing((uintptr_t)split+3*PAGE,&patch,1));
    CHECK(split[3*PAGE]==patch && split[2*PAGE]==0);
    CHECK(direct_unmap(split+2*PAGE,2*PAGE)==0);
    CHECK(flexible_bytes==0);
}

/* A fixed flexible map in the middle of another replaces only that part. */
static void test_flexible_hole(void) {
    unsigned char *middle=NULL;
    CHECK(map_flexible((void **)&middle,8*PAGE,3,0)==0);
    if (!middle) return;
    middle[0]=1; middle[7*PAGE]=7;
    void *hole=middle+3*PAGE;
    CHECK(map_flexible(&hole,2*PAGE,3,MAP_FIXED_FLAG)==0);
    CHECK(hole==middle+3*PAGE);
    CHECK(flexible_bytes==8*PAGE);
    CHECK(middle[0]==1 && middle[7*PAGE]==7 && middle[3*PAGE]==0);
    CHECK(direct_unmap(middle,8*PAGE)==0);
    CHECK(flexible_bytes==0);
}

/* A batch works on a copy of the game's entries: a map gets its start back, other entries are
 * left as they were, and the queries fill the game's structs after the lock. */
static void test_batch_and_queries(void) {
    BatchEntry entries[2];
    memset(entries,0,sizeof(entries));
    entries[0].operation=3; entries[0].length=2*PAGE; entries[0].prot=3;
    int processed=-1;
    CHECK(batch_map2(entries,1,&processed,0)==0);
    CHECK(processed==1 && entries[0].start);
    if (!entries[0].start) return;
    VirtualQueryInfo info;
    CHECK(virtual_query(entries[0].start,0,&info,sizeof(info))==0);
    CHECK(info.start==(uintptr_t)entries[0].start && info.end==info.start+2*PAGE && (info.flags & 1));
    void *start=NULL, *end=NULL; uint32_t prot=0;
    CHECK(query_protection(entries[0].start,&start,&end,&prot)==0);
    CHECK(start==entries[0].start && end==(char *)entries[0].start+2*PAGE && prot==3);
    entries[1]=entries[0]; entries[1].operation=1;
    void *mapped=entries[0].start;
    CHECK(batch_map2(entries+1,1,&processed,0)==0);
    CHECK(processed==1 && entries[1].start==mapped);
    CHECK(flexible_bytes==0);
}

/* GPU hooks that record what they were told; the unmap hook also reads the old contents, which
 * must still be mapped when it runs. */
typedef struct { int kind; uintptr_t address; uint64_t size; unsigned char seen; } HookCall;
static HookCall hook_log[16];
static int hook_count;
static void record(int kind, uintptr_t address, uint64_t size) {
    if (hook_count<16) hook_log[hook_count++]=(HookCall){kind,address,size,
        kind==HOOK_UNMAP ? *(volatile unsigned char *)address : 0};
}
static void hook_test_map(uintptr_t address, uint64_t size) { record(HOOK_MAP,address,size); }
static void hook_test_unmap(uintptr_t address, uint64_t size) { record(HOOK_UNMAP,address,size); }
static void hook_test_invalidate(uintptr_t address, uint64_t size) { record(HOOK_INVALIDATE,address,size); }

/* A fixed map over a mapping retires the GPU's view of it first, while the old pages are still
 * there; a refused map or one over reserved space leaves the GPU alone. */
static void test_fixed_map_retires(void) {
    unsigned char *base=NULL;
    CHECK(map_flexible((void **)&base,4*PAGE,3,0)==0);
    if (!base) return;
    base[PAGE]=0x5c;
    runtime_memory_set_gpu_hooks(hook_test_map,hook_test_unmap,hook_test_invalidate);
    hook_count=0;
    void *over=base+PAGE;
    CHECK(map_flexible(&over,2*PAGE,3,MAP_FIXED_FLAG)==0);
    CHECK(hook_count>=2);
    CHECK(hook_log[0].kind==HOOK_UNMAP && hook_log[0].address==(uintptr_t)base+PAGE && hook_log[0].size==2*PAGE);
    CHECK(hook_log[0].seen==0x5c);
    CHECK(hook_log[hook_count-1].kind==HOOK_MAP && hook_log[hook_count-1].address==(uintptr_t)base+PAGE);
    CHECK(base[PAGE]==0);
    hook_count=0;
    over=base+PAGE;
    CHECK(map_flexible(&over,2*PAGE,0x40,MAP_FIXED_FLAG)==INVALID);
    CHECK(hook_count==0);
    /* A batch: the fixed map runs only after its own retire. */
    BatchEntry entry; memset(&entry,0,sizeof(entry));
    entry.start=base+2*PAGE; entry.length=PAGE; entry.prot=3; entry.operation=3;
    int processed=-1;
    hook_count=0;
    CHECK(batch_map(&entry,1,&processed)==0 && processed==1);
    CHECK(hook_count>=2 && hook_log[0].kind==HOOK_UNMAP && hook_log[0].address==(uintptr_t)base+2*PAGE);
    runtime_memory_set_gpu_hooks(NULL,NULL,NULL);
    CHECK(direct_unmap(base,4*PAGE)==0);
    void *reserved=NULL;
    CHECK(reserve_range(&reserved,2*PAGE,0,0)==0);
    if (reserved) {
        runtime_memory_set_gpu_hooks(hook_test_map,hook_test_unmap,hook_test_invalidate);
        hook_count=0;
        void *at=reserved;
        CHECK(map_flexible(&at,2*PAGE,3,MAP_FIXED_FLAG)==0);
        CHECK(hook_count==1 && hook_log[0].kind==HOOK_MAP);
        runtime_memory_set_gpu_hooks(NULL,NULL,NULL);
        CHECK(direct_unmap(reserved,2*PAGE)==0);
    }
    CHECK(flexible_bytes==0);
}

/* Backing writes of every small size land whole at every alignment, and nothing around them. */
static void test_backing_writes(void) {
    unsigned char *page=NULL;
    CHECK(map_flexible((void **)&page,PAGE,3,0)==0);
    if (!page) return;
    unsigned char data[80];
    for (int i=0;i<80;++i) data[i]=(unsigned char)(0xa0+i);
    int whole=1;
    for (int n=1;n<=72 && whole;++n) for (int offset=0;offset<16 && whole;++offset) {
        memset(page,0,256);
        whole=runtime_memory_write_backing((uintptr_t)page+64+offset,data,(uint64_t)n);
        whole=whole && !memcmp(page+64+offset,data,(size_t)n);
        for (int i=0;i<256 && whole;++i) if ((i<64+offset || i>=64+offset+n) && page[i]) whole=0;
    }
    CHECK(whole);
    CHECK(direct_unmap(page,PAGE)==0);
}

int main(void) {
    runtime_memory_reserve();
    test_flexible_split();
    test_flexible_hole();
    test_batch_and_queries();
    test_fixed_map_retires();
    test_backing_writes();
    printf("%d checks, %d failures\n",checks,failures);
    return failures!=0;
}
