/* Guest execution boundary: decouples the portable Orbis HLE runtime (src/runtime_*.c)
 * from the CPU execution backend (Phase 0 x86-64 native loader vs. Phase 1+ ARM64 AOT
 * static recompiler).
 *
 * All offsets in GuestContext are part of the ARM64 AOT ABI contract (docs/decisions.md D6)
 * and verified with _Static_assert below. */
#ifndef DCP_GUEST_EXEC_H
#define DCP_GUEST_EXEC_H

#include "runtime.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Exact GuestContext field offsets shared with recomp/ ARM64 assembly codegen. */
#define DS2_CTX_GPR_OFF          0x000
#define DS2_CTX_XMM_OFF          0x080
#define DS2_CTX_YMM_HI_OFF       0x180
#define DS2_CTX_IMAGE_BASE_OFF   0x280
#define DS2_CTX_TLS_BASE_OFF     0x288
#define DS2_CTX_DISPATCH_TBL_OFF 0x290
#define DS2_CTX_DISPATCH_MSK_OFF 0x298
#define DS2_CTX_IMPORT_TBL_OFF   0x2A0
#define DS2_CTX_MXCSR_OFF        0x2A8
#define DS2_CTX_DF_OFF           0x2AC
#define DS2_CTX_PF_OFF           0x2B0
#define DS2_CTX_NZCV_OFF         0x2B4
#define DS2_CTX_X87_ST_OFF       0x2B8
#define DS2_CTX_X87_CW_OFF       0x2F8
#define DS2_CTX_X87_SW_OFF       0x2FA
#define DS2_CTX_X87_TW_OFF       0x2FC
#define DS2_CTX_STACK_BASE_OFF   0x300
#define DS2_CTX_STACK_SIZE_OFF   0x308
#define DS2_CTX_SIZE             0x310

typedef struct GuestContext {
#ifdef __cplusplus
    alignas(16) uint64_t gpr[16];
#else
    _Alignas(16) uint64_t gpr[16];
#endif
                               /* RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8..R15 */
    uint8_t  xmm[16][16];      /* XMM0..XMM15 (low 128 bits) */
    uint8_t  ymm_hi[16][16];   /* YMM0_hi..YMM15_hi (upper 128 bits for 256-bit AVX1) */
    uint64_t image_base;       /* Guest boot.bin image base (pinned in X26) */
    uint64_t tls_base;         /* Per-thread guest TCB / gs:[0] (pinned in X27) */
    void    *dispatch_table;   /* Indirect-branch hash table (guest_offset -> native_fn) */
    uint64_t dispatch_mask;    /* Hash table slot mask (capacity - 1) */
    void    *import_table;     /* Resolved host import function pointer table */
    uint32_t mxcsr;            /* PS4 default: 0x9fc0 (FTZ + DAZ) */
    uint32_t df;               /* x86 Direction Flag (0 = forward, 1 = backward) */
    uint32_t pf;               /* x86 Parity Flag (0 or 1) */
    uint32_t nzcv;             /* Saved ARM64 NZCV flags across boundaries */
    double   x87_st[8];        /* Software x87 stack registers r0..r7 */
    uint16_t x87_cw;           /* x87 control word (PS4 default: 0x037f) */
    uint16_t x87_sw;           /* x87 status word (TOP in bits 13:11) */
    uint16_t x87_tw;           /* x87 tag word */
    uint16_t x87_pad;
    uint64_t guest_stack_base; /* Separate guest stack base (mapped to X4) */
    uint64_t guest_stack_size;
} GuestContext;

#ifndef __cplusplus
_Static_assert(offsetof(GuestContext, gpr) == DS2_CTX_GPR_OFF, "gpr offset");
_Static_assert(offsetof(GuestContext, xmm) == DS2_CTX_XMM_OFF, "xmm offset");
_Static_assert(offsetof(GuestContext, ymm_hi) == DS2_CTX_YMM_HI_OFF, "ymm_hi offset");
_Static_assert(offsetof(GuestContext, image_base) == DS2_CTX_IMAGE_BASE_OFF, "image_base offset");
_Static_assert(offsetof(GuestContext, tls_base) == DS2_CTX_TLS_BASE_OFF, "tls_base offset");
_Static_assert(offsetof(GuestContext, dispatch_table) == DS2_CTX_DISPATCH_TBL_OFF, "dispatch_table offset");
_Static_assert(offsetof(GuestContext, dispatch_mask) == DS2_CTX_DISPATCH_MSK_OFF, "dispatch_mask offset");
_Static_assert(offsetof(GuestContext, import_table) == DS2_CTX_IMPORT_TBL_OFF, "import_table offset");
_Static_assert(offsetof(GuestContext, mxcsr) == DS2_CTX_MXCSR_OFF, "mxcsr offset");
_Static_assert(offsetof(GuestContext, df) == DS2_CTX_DF_OFF, "df offset");
_Static_assert(offsetof(GuestContext, pf) == DS2_CTX_PF_OFF, "pf offset");
_Static_assert(offsetof(GuestContext, nzcv) == DS2_CTX_NZCV_OFF, "nzcv offset");
_Static_assert(offsetof(GuestContext, x87_st) == DS2_CTX_X87_ST_OFF, "x87_st offset");
_Static_assert(offsetof(GuestContext, x87_cw) == DS2_CTX_X87_CW_OFF, "x87_cw offset");
_Static_assert(offsetof(GuestContext, x87_sw) == DS2_CTX_X87_SW_OFF, "x87_sw offset");
_Static_assert(offsetof(GuestContext, guest_stack_base) == DS2_CTX_STACK_BASE_OFF, "guest_stack_base offset");
_Static_assert(sizeof(GuestContext) == DS2_CTX_SIZE, "GuestContext size");
#endif

#ifdef DCP_AOT_BACKEND

/* Implemented by the ARM64 AOT runtime (recomp/runtime/aot_runtime.c + aot_trampoline.S). */
uint64_t ds2_aot_call(uintptr_t guest_fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
uint64_t ds2_aot_call6(uintptr_t guest_fn, uint64_t a0, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4, uint64_t a5);
void ds2_aot_set_tls_base(void *tcb);

static inline uint64_t guest_exec_call0(uintptr_t fn) {
    return ds2_aot_call(fn, 0, 0, 0, 0);
}
static inline uint64_t guest_exec_call1(uintptr_t fn, uintptr_t a0) {
    return ds2_aot_call(fn, (uint64_t)a0, 0, 0, 0);
}
static inline uint64_t guest_exec_call2(uintptr_t fn, uintptr_t a0, uintptr_t a1) {
    return ds2_aot_call(fn, (uint64_t)a0, (uint64_t)a1, 0, 0);
}
static inline uint64_t guest_exec_call4(uintptr_t fn, uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return ds2_aot_call(fn, (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3);
}
static inline void guest_exec_set_tls_base(void *tcb) {
    ds2_aot_set_tls_base(tcb);
}

#else /* Native x86-64 direct execution (Phase 0 oracle / Steam Deck) */

static inline uint64_t guest_exec_call0(uintptr_t fn) {
    uint64_t (ABI *f)(void) = (uint64_t (ABI *)(void))fn;
    return f();
}
static inline uint64_t guest_exec_call1(uintptr_t fn, uintptr_t a0) {
    uint64_t (ABI *f)(uintptr_t) = (uint64_t (ABI *)(uintptr_t))fn;
    return f(a0);
}
static inline uint64_t guest_exec_call2(uintptr_t fn, uintptr_t a0, uintptr_t a1) {
    uint64_t (ABI *f)(uintptr_t, uintptr_t) = (uint64_t (ABI *)(uintptr_t, uintptr_t))fn;
    return f(a0, a1);
}
static inline uint64_t guest_exec_call4(uintptr_t fn, uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    uint64_t (ABI *f)(uintptr_t, uintptr_t, uintptr_t, uintptr_t) =
        (uint64_t (ABI *)(uintptr_t, uintptr_t, uintptr_t, uintptr_t))fn;
    return f(a0, a1, a2, a3);
}
static inline void guest_exec_set_tls_base(void *tcb) {
    (void)tcb;
}

#endif

#ifdef __cplusplus
}
#endif

#endif /* DCP_GUEST_EXEC_H */
