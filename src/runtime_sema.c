/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Priority-ordered semaphores are approximated by FIFO order. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
typedef struct Waiter {
    int32_t need, result;
    int done;
    struct Waiter *next;
} Waiter;
typedef struct Sema {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned active;
    int deleted;
    Waiter *first;
} Sema;
enum { SEMA_SLOTS = 4096 };
static pthread_mutex_t create_lock=PTHREAD_MUTEX_INITIALIZER;
static Sema *slots[SEMA_SLOTS];
static uint32_t next_id=1;
static size_t created, deleted, acquired, signaled, timed_out;
static int trace_sema_cached = -1;
static int trace_sema_on(void) {
    int v = __atomic_load_n(&trace_sema_cached, __ATOMIC_RELAXED);
    if (v < 0) {
        v = getenv("DCP_TRACE_SEMA") ? 1 : 0;
        __atomic_store_n(&trace_sema_cached, v, __ATOMIC_RELAXED);
    }
    return v;
}
static inline Sema *find_slot(uint32_t id) {
    if (!id || id >= SEMA_SLOTS) return NULL;
    return __atomic_load_n(&slots[id], __ATOMIC_ACQUIRE);
}
static void host_check(int e) {
    if (e) { fprintf(stderr,"STOP: semaphore host error %d\n",e); exit(21); }
}
/* Waits use this clock for their deadlines. winpthreads condition variables accept only
 * CLOCK_REALTIME (pthread_condattr_setclock(CLOCK_MONOTONIC) fails with EINVAL). */
#if defined(_WIN32) || defined(__APPLE__)
#define WAIT_CLOCK CLOCK_REALTIME
#else
#define WAIT_CLOCK CLOCK_MONOTONIC
#endif
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(WAIT_CLOCK,&t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static ABI int32_t sem_create(uint32_t *out,const char *name,uint32_t attr,
                              int32_t initial,int32_t maximum,const void *options) {
    if (!out || !name || attr>2 || initial<0 || maximum<=0 || initial>maximum) return ERR(22);
    if (options) { fputs("STOP: semaphore options are not implemented\n",stderr); exit(21); }
    Sema *s=calloc(1,sizeof(*s));
    if (!s) return ERR(12);
    host_check(pthread_mutex_init(&s->lock, NULL));
    pthread_condattr_t cattr;
    host_check(pthread_condattr_init(&cattr));
#if !defined(__APPLE__)
    host_check(pthread_condattr_setclock(&cattr, WAIT_CLOCK));
#endif
    host_check(pthread_cond_init(&s->cond, &cattr));
    host_check(pthread_condattr_destroy(&cattr));
    pthread_mutex_lock(&create_lock);
    if (next_id >= SEMA_SLOTS) {
        pthread_mutex_unlock(&create_lock);
        pthread_cond_destroy(&s->cond);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return ERR(28);
    }
    uint32_t id = next_id++;
    s->id=id; s->attr=attr; s->count=s->initial=initial; s->maximum=maximum;
    __atomic_store_n(&slots[id], s, __ATOMIC_RELEASE);
    *out=id; ++created;
    printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n",s->id,attr,initial,maximum);
    pthread_mutex_unlock(&create_lock);
    return 0;
}
static int32_t wait_count(uint32_t id,int32_t need,uint32_t *timeout,int block) {
    Sema *s = find_slot(id);
    if (!s) return ERR(3);
    pthread_mutex_lock(&s->lock);
    int32_t result=0;
    if (s->deleted) result=ERR(3);
    else if (need<=0 || need>s->maximum) result=ERR(22);
    else if (s->count>=need) { s->count-=need; __atomic_add_fetch(&acquired,1,__ATOMIC_RELAXED); }
    else if (!block) result=ERR(16);
    else if (timeout && !*timeout) { result=ERR(60); __atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED); }
    else {
        /* Priority-ordered semaphores (attr 2) are served FIFO: there is no
           PS4 priority scheduler, host threads run at equal priority. */
        if (trace_sema_on()) fprintf(stderr,"Runtime: blocking wait on semaphore %u (need %d, count %d)\n",id,need,s->count);
        Waiter w={.need=need};
        Waiter **tail=&s->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w; ++s->active;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        while (!w.done) {
            int e=timeout ? pthread_cond_timedwait(&s->cond,&s->lock,&end) : pthread_cond_wait(&s->cond,&s->lock);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&s->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.done=1;
                __atomic_add_fetch(&timed_out,1,__ATOMIC_RELAXED);
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        result=w.result;
        if (!result) __atomic_add_fetch(&acquired,1,__ATOMIC_RELAXED);
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
        --s->active;
    }
    pthread_mutex_unlock(&s->lock);
    return result;
}
static ABI int32_t sem_wait(uint32_t id,int32_t need,uint32_t *timeout) {
    runtime_block("sceKernelWaitSema",__builtin_return_address(0));
    int32_t r=wait_count(id,need,timeout,1);
    runtime_unblock();
    return r;
}
static ABI int32_t sem_poll(uint32_t id,int32_t need) { return wait_count(id,need,NULL,0); }
static ABI int32_t sem_signal(uint32_t id,int32_t count) {
    Sema *s = find_slot(id);
    if (!s) return ERR(3);
    pthread_mutex_lock(&s->lock);
    int32_t result=0;
    if (s->deleted) result=ERR(3);
    else if (count<=0 || count>s->maximum-s->count) result=ERR(22);
    else {
        s->count+=count; __atomic_add_fetch(&signaled,1,__ATOMIC_RELAXED);
        unsigned woke=0;
        Waiter **p=&s->first;
        while (*p) {
            Waiter *w=*p;
            if (w->need>s->count) { p=&w->next; continue; }
            s->count-=w->need; *p=w->next; w->done=1; ++woke;
        }
        if (woke) {
            if (s->active == 1) host_check(pthread_cond_signal(&s->cond));
            else host_check(pthread_cond_broadcast(&s->cond));
        }
    }
    pthread_mutex_unlock(&s->lock);
    return result;
}
static int32_t wake_all(Sema *s,int32_t result) {
    int32_t count=0;
    while (s->first) {
        Waiter *w=s->first; s->first=w->next;
        w->result=result; w->done=1; ++count;
    }
    if (count) host_check(pthread_cond_broadcast(&s->cond));
    return count;
}
static ABI int32_t sem_cancel(uint32_t id,int32_t count,int32_t *waiters) {
    Sema *s = find_slot(id);
    if (!s) return ERR(3);
    pthread_mutex_lock(&s->lock);
    int32_t result=0;
    if (s->deleted) result=ERR(3);
    else if (count>s->maximum) result=ERR(22);
    else {
        int32_t n=wake_all(s,ERR(85));
        if (waiters) *waiters=n;
        s->count=count<0 ? s->initial : count;
    }
    pthread_mutex_unlock(&s->lock);
    return result;
}
static ABI int32_t sem_delete(uint32_t id) {
    Sema *s = find_slot(id);
    if (!s) return ERR(3);
    pthread_mutex_lock(&s->lock);
    if (s->deleted) { pthread_mutex_unlock(&s->lock); return ERR(3); }
    s->deleted=1; __atomic_add_fetch(&deleted,1,__ATOMIC_RELAXED);
    wake_all(s,ERR(13));
    pthread_mutex_unlock(&s->lock);
    return 0;
}
/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    Sema *s = find_slot(id);
    if (!s) return 0;
    pthread_mutex_lock(&s->lock);
    unsigned n=0;
    if (!s->deleted) for (Waiter *w=s->first;w;w=w->next) ++n;
    pthread_mutex_unlock(&s->lock);
    return n;
}
/* POSIX semaphores (sem_init ... sem_destroy, through libScePosix/libkernel). The guest's sem_t
 * holds a pointer to a host object, as in the PS4's libkernel; failures return -1 with errno. */
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t event;
    int64_t count;
} PosixSem;
typedef struct { int64_t sec, nsec; } GuestTimespec;
static size_t posix_created, posix_destroyed;
static int32_t posix_fail(int e) { *runtime_errno()=runtime_guest_errno(e); return -1; }
static ABI int32_t posix_sem_init(PosixSem **sem,int32_t pshared,uint32_t value) {
    (void)pshared;
    if (!sem || value>INT32_MAX) return posix_fail(EINVAL);
    PosixSem *s=calloc(1,sizeof(*s));
    if (!s) return posix_fail(ENOSPC);
    host_check(pthread_mutex_init(&s->lock,NULL));
    host_check(pthread_cond_init(&s->event,NULL));
    s->count=value;
    *sem=s;
    pthread_mutex_lock(&create_lock); ++posix_created; pthread_mutex_unlock(&create_lock);
    return 0;
}
static ABI int32_t posix_sem_destroy(PosixSem **sem) {
    if (!sem || !*sem) return posix_fail(EINVAL);
    PosixSem *s=*sem;
    host_check(pthread_cond_destroy(&s->event));
    host_check(pthread_mutex_destroy(&s->lock));
    free(s);
    *sem=NULL;
    pthread_mutex_lock(&create_lock); ++posix_destroyed; pthread_mutex_unlock(&create_lock);
    return 0;
}
static ABI int32_t posix_sem_post(PosixSem **sem) {
    if (!sem || !*sem) return posix_fail(EINVAL);
    PosixSem *s=*sem;
    pthread_mutex_lock(&s->lock);
    if (s->count==INT32_MAX) { pthread_mutex_unlock(&s->lock); return posix_fail(EOVERFLOW); }
    ++s->count;
    pthread_cond_signal(&s->event);
    pthread_mutex_unlock(&s->lock);
    return 0;
}
static ABI int32_t posix_sem_wait(PosixSem **sem) {
    if (!sem || !*sem) return posix_fail(EINVAL);
    PosixSem *s=*sem;
    pthread_mutex_lock(&s->lock);
    if (!s->count) runtime_block("sem_wait",__builtin_return_address(0));
    while (!s->count) pthread_cond_wait(&s->event,&s->lock);
    runtime_unblock();
    --s->count;
    pthread_mutex_unlock(&s->lock);
    return 0;
}
static ABI int32_t posix_sem_trywait(PosixSem **sem) {
    if (!sem || !*sem) return posix_fail(EINVAL);
    PosixSem *s=*sem;
    pthread_mutex_lock(&s->lock);
    const int ok=s->count>0;
    if (ok) --s->count;
    pthread_mutex_unlock(&s->lock);
    return ok ? 0 : posix_fail(EAGAIN);
}
/* abstime is an absolute CLOCK_REALTIME deadline, the clock WAIT_CLOCK uses on Windows. */
static ABI int32_t posix_sem_timedwait(PosixSem **sem,const GuestTimespec *abstime) {
    if (!sem || !*sem || !abstime || abstime->nsec<0 || abstime->nsec>=1000000000) return posix_fail(EINVAL);
    PosixSem *s=*sem;
    struct timespec end={(time_t)abstime->sec,(long)abstime->nsec};
    int e=0;
    pthread_mutex_lock(&s->lock);
    if (!s->count) runtime_block("sem_timedwait",__builtin_return_address(0));
    while (!s->count && e!=ETIMEDOUT) e=pthread_cond_timedwait(&s->event,&s->lock,&end);
    runtime_unblock();
    const int ok=s->count>0;
    if (ok) --s->count;
    pthread_mutex_unlock(&s->lock);
    return ok ? 0 : posix_fail(ETIMEDOUT);
}
static ABI int32_t posix_sem_getvalue(PosixSem **sem,int32_t *value) {
    if (!sem || !*sem || !value) return posix_fail(EINVAL);
    PosixSem *s=*sem;
    pthread_mutex_lock(&s->lock);
    *value=(int32_t)s->count;
    pthread_mutex_unlock(&s->lock);
    return 0;
}
static const RuntimeExport posix_sem_exports[]={
    {"sem_init",posix_sem_init},{"sem_destroy",posix_sem_destroy},{"sem_post",posix_sem_post},
    {"sem_wait",posix_sem_wait},{"sem_trywait",posix_sem_trywait},{"sem_timedwait",posix_sem_timedwait},
    {"sem_getvalue",posix_sem_getvalue},
};
uintptr_t runtime_sema_resolve(const char *name) {
    if (!strcmp(name,"188x57JYp0g#libkernel")) return (uintptr_t)sem_create;
    if (!strcmp(name,"Zxa0VhQVTsk#libkernel")) return (uintptr_t)sem_wait;
    if (!strcmp(name,"4czppHBiriw#libkernel")) return (uintptr_t)sem_signal;
    if (!strcmp(name,"12wOHk8ywb0#libkernel")) return (uintptr_t)sem_poll;
    if (!strcmp(name,"4DM06U2BNEY#libkernel")) return (uintptr_t)sem_cancel;
    if (!strcmp(name,"R1Jvn8bSCW8#libkernel")) return (uintptr_t)sem_delete;
    return runtime_lookup(posix_sem_exports,sizeof(posix_sem_exports)/sizeof(*posix_sem_exports),name);
}
void runtime_sema_report(void) {
    pthread_mutex_lock(&create_lock);
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu; "
           "POSIX semaphores created=%zu, destroyed=%zu\n",
           created,deleted,acquired,signaled,timed_out,posix_created,posix_destroyed);
    pthread_mutex_unlock(&create_lock);
}
