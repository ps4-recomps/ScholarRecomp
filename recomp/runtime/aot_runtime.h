/* ARM64 AOT Runtime initialization & lifecycle interface (recomp/runtime/aot_runtime.c). */
#ifndef DS2_AOT_RUNTIME_H
#define DS2_AOT_RUNTIME_H

#include "guest_exec.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *(*Ds2StackAllocFn)(size_t size);
typedef void (*Ds2UnresolvedImportFn)(GuestContext *ctx, uint64_t import_index);

/* Low-level ARM64 assembly entry point (aot_trampoline.S). */
void ds2_aot_enter(GuestContext *ctx, void *native_fn);

/* Build an O(1) open-addressed dispatch table from (guest_offset, native_fn) arrays. */
void ds2_aot_build_dispatch_table(GuestContext *ctx, const uint64_t *offsets, void *const *fns, size_t count);

/* Initialize global AOT runtime state shared by all guest threads. */
void ds2_aot_init_runtime(uint64_t image_base, void *dispatch_table, uint64_t dispatch_mask,
                          void **import_table, Ds2StackAllocFn stack_alloc,
                          Ds2UnresolvedImportFn unresolved_handler);

/* Override the calling thread's guest stack (e.g., 8 MiB main thread stack). */
void ds2_aot_set_thread_stack(void *base, size_t size);

/* Look up a lifted/synthetic guest offset in the global dispatch table (NULL if absent). */
void *ds2_aot_lookup_offset(uint64_t guest_offset);

/* Return the calling thread's active GuestContext (or NULL if not inside guest code). */
GuestContext *ds2_aot_current_context(void);

#ifdef __cplusplus
}
#endif

#endif /* DS2_AOT_RUNTIME_H */
