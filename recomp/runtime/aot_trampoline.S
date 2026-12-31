/* ARM64 AOT Runtime Trampolines (Android ARM64, macOS Apple Silicon, iOS, Linux ARM64).
 *
 * Implements the narrow boundaries between host AAPCS64 C code and lifted guest code:
 *   1. ds2_aot_enter(GuestContext *ctx, void *native_fn)
 *      - Saves host callee-saved registers, loads guest state into X0..X15 / V0..V15 / X26..X28,
 *        calls lifted `native_fn` with expected_guest_ret = DS2_SENTINEL_RET, saves guest state back.
 *   2. ds2_call_dispatch / ds2_tail_dispatch / ds2_ret_mismatch
 *      - O(1) open-addressed hash table lookup mapping guest VA -> native ARM64 function pointer.
 *   3. ds2_call_host_import (universal SysV-AMD64 <-> AAPCS64 trampoline)
 *      - Marshals guest RDI,RSI,RDX,RCX,R8,R9 + guest stack [RSP+8..+80] + XMM0..7 -> host AAPCS64,
 *        invokes host HLE C function, writes back X0->RAX, X1->RDX, V0->XMM0, restores guest state!
 *   4. ds2_helper_call (register-preserving C helper trampoline for 128-bit div, x87, cpuid)
 *      - Preserves ALL guest GPRs (X0..X15), XMMs (V0..V15), NZCV, X26..X28 across a C helper call
 *        taking (GuestContext *ctx, uint64_t arg0, uint64_t arg1).
 */

#if defined(__APPLE__)
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

#define CTX_GPR_OFF          0x000
#define CTX_XMM_OFF          0x080
#define CTX_IMAGE_BASE_OFF   0x280
#define CTX_TLS_BASE_OFF     0x288
#define CTX_DISPATCH_TBL_OFF 0x290
#define CTX_DISPATCH_MSK_OFF 0x298
#define CTX_IMPORT_TBL_OFF   0x2A0
#define CTX_NZCV_OFF         0x2B4

/* DispatchEntry layout (16 bytes): { uint64_t guest_offset; void *native_fn; } */
/* Sentinel return address pushed on guest stack by ds2_aot_enter: 0xDEAD0000DEAD0000 */

.text
.align 4

/* ============================================================================
 * void ds2_aot_enter(GuestContext *ctx [x0], void *native_fn [x1])
 * ============================================================================ */
.globl SYM(ds2_aot_enter)
SYM(ds2_aot_enter):
    /* Save host AAPCS64 callee-saved GPRs (x19..x30) + SIMD (d8..d15). Never touch x18! */
    stp x29, x30, [sp, #-160]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8,  d9,  [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]

    /* x28 = ctx, x19 = native_fn */
    mov x28, x0
    mov x19, x1

    /* Load pinned runtime state */
    ldr x26, [x28, #CTX_IMAGE_BASE_OFF]
    ldr x27, [x28, #CTX_TLS_BASE_OFF]

    /* Load guest XMM0..XMM15 */
    add x24, x28, #CTX_XMM_OFF
    ldp q0,  q1,  [x24, #0x00]
    ldp q2,  q3,  [x24, #0x20]
    ldp q4,  q5,  [x24, #0x40]
    ldp q6,  q7,  [x24, #0x60]
    ldp q8,  q9,  [x24, #0x80]
    ldp q10, q11, [x24, #0xA0]
    ldp q12, q13, [x24, #0xC0]
    ldp q14, q15, [x24, #0xE0]

    /* Load guest NZCV */
    ldr w24, [x28, #CTX_NZCV_OFF]
    msr nzcv, x24

    /* Load guest GPRs X0..X15 */
    ldp x0,  x1,  [x28, #0x00]
    ldp x2,  x3,  [x28, #0x10]
    ldp x4,  x5,  [x28, #0x20]
    ldp x6,  x7,  [x28, #0x30]
    ldp x8,  x9,  [x28, #0x40]
    ldp x10, x11, [x28, #0x50]
    ldp x12, x13, [x28, #0x60]
    ldp x14, x15, [x28, #0x70]

    /* Push sentinel guest return address onto guest stack (X4) and pass in X16 */
    movz x16, #0xDEAD, lsl #48
    movk x16, #0xDEAD, lsl #16
    str  x16, [x4, #-8]!

    /* Invoke lifted guest function */
    blr x19

    /* Save guest GPRs back to ctx */
    stp x0,  x1,  [x28, #0x00]
    stp x2,  x3,  [x28, #0x10]
    stp x4,  x5,  [x28, #0x20]
    stp x6,  x7,  [x28, #0x30]
    stp x8,  x9,  [x28, #0x40]
    stp x10, x11, [x28, #0x50]
    stp x12, x13, [x28, #0x60]
    stp x14, x15, [x28, #0x70]

    /* Save NZCV */
    mrs x24, nzcv
    str w24, [x28, #CTX_NZCV_OFF]

    /* Save guest XMM0..XMM15 */
    add x24, x28, #CTX_XMM_OFF
    stp q0,  q1,  [x24, #0x00]
    stp q2,  q3,  [x24, #0x20]
    stp q4,  q5,  [x24, #0x40]
    stp q6,  q7,  [x24, #0x60]
    stp q8,  q9,  [x24, #0x80]
    stp q10, q11, [x24, #0xA0]
    stp q12, q13, [x24, #0xC0]
    stp q14, q15, [x24, #0xE0]

    /* Restore host AAPCS64 callee-saved registers */
    ldp d14, d15, [sp, #144]
    ldp d12, d13, [sp, #128]
    ldp d10, d11, [sp, #112]
    ldp d8,  d9,  [sp, #96]
    ldp x27, x28, [sp, #80]
    ldp x25, x26, [sp, #64]
    ldp x23, x24, [sp, #48]
    ldp x21, x22, [sp, #32]
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #160
    ret

/* ============================================================================
 * O(1) Indirect-Branch Dispatch:
 *   Input:  x17 = target guest VA (image_base + guest_offset, OR synthetic import VA)
 *           x16 = expected_guest_ret (MUST BE PRESERVED for callee prologue!)
 *           x30 = caller LR (MUST BE PRESERVED for callee prologue!)
 *   Clobbers: x17, x24, x25
 * ============================================================================ */
.globl SYM(ds2_call_dispatch)
.globl SYM(ds2_tail_dispatch)
SYM(ds2_call_dispatch):
SYM(ds2_tail_dispatch):
    /* Convert guest VA -> guest offset = x17 - image_base (x26) */
    sub x24, x17, x26
    /* Load dispatch table base (x25) and mask (x17) */
    ldr x25, [x28, #CTX_DISPATCH_TBL_OFF]
    ldr x17, [x28, #CTX_DISPATCH_MSK_OFF]
    /* Fast multiplicative hash: slot = ((off >> 2) * 0x9e3779b1) & mask -> use xor-shift */
    lsr x19, x24, #2
    eor x19, x19, x19, lsr #16
    and x19, x19, x17
1:
    add x20, x25, x19, lsl #4    /* &table[slot] (16 bytes/entry) */
    ldp x21, x22, [x20]          /* x21 = entry.guest_offset, x22 = entry.native_fn */
    cbz x22, 2f                  /* empty slot -> miss! */
    cmp x21, x24
    b.eq 3f
    add x19, x19, #1
    and x19, x19, x17
    b 1b
3:
    br x22                       /* tail-branch to native lifted fn (x16, x30 intact!) */
2:
    /* Dispatch miss: spill live guest GPRs into ctx so diagnostics see live guest RSP/caller! */
    stp x0,  x1,  [x28, #0x00]
    stp x2,  x3,  [x28, #0x10]
    stp x4,  x5,  [x28, #0x20]
    stp x6,  x7,  [x28, #0x30]
    stp x8,  x9,  [x28, #0x40]
    stp x10, x11, [x28, #0x50]
    stp x12, x13, [x28, #0x60]
    stp x14, x15, [x28, #0x70]
    add x1, x24, x26
    mov x0, x28
    b SYM(ds2_aot_dispatch_miss)

/* ============================================================================
 * Return address mismatch handler (push tgt; ret / computed ret / longjmp):
 *   Input: x17 = popped guest VA from [x4]
 *          x16 = expected_guest_ret, x30 = native LR (already popped from native sp)
 * ============================================================================ */
.globl SYM(ds2_ret_mismatch)
SYM(ds2_ret_mismatch):
    /* Treat as an indirect tail-branch to x17 (preserving x30/x16 for ultimate return) */
    b SYM(ds2_tail_dispatch)

/* ============================================================================
 * Universal SysV-AMD64 <-> AAPCS64 Host HLE Import Trampoline
 *   Entered via a tiny per-import thunk:
 *     mov w17, #import_index
 *     b ds2_call_host_import
 *   Caller pushed guest return VA onto [x4] and called the thunk via `bl`.
 *   Note: `x30` is caller LR! We pop guest return VA from [x4] before returning via `ret`.
 * ============================================================================ */
.globl SYM(ds2_call_host_import)
SYM(ds2_call_host_import):
    /* Fast SysV-AMD64 <-> AAPCS64 HLE trampoline:
     *   SysV-AMD64 callee-saved GPRs are ONLY RBX(x3), RSP(x4), RBP(x5), R12..R15(x12..x15);
     *   RAX/RCX/RDX/RSI/RDI/R8..R11 and ALL XMM0..XMM15 (q0..q15) are caller-saved, and
     *   V0..V7 already hold XMM0..XMM7 (return in V0 = XMM0).
     *   Host stack frame (128 bytes):
     *     [sp+0..+63]   = guest stack args 8..15
     *     [sp+64..+127] = saved {x3, x4, x5, x12, x13, x14, x15, x30} */
    sub sp, sp, #128
    stp x3,  x4,  [sp, #64]
    stp x5,  x12, [sp, #80]
    stp x13, x14, [sp, #96]
    stp x15, x30, [sp, #112]

    /* Keep ctx->gpr[4] (guest RSP) current in case the HLE function calls back via ds2_aot_call. */
    str x4, [x28, #0x20]

    /* Look up host C function pointer: fn = ((void**)ctx->import_table)[import_index] */
    ldr x25, [x28, #CTX_IMPORT_TBL_OFF]
    ldr x19, [x25, x17, lsl #3]  /* x19 = host C function pointer (callee-saved in AAPCS64) */
    cbz x19, 9f                  /* unresolved import -> diagnostic abort */

    /* Copy up to 8 guest stack args [RSP+24..+80] to host [sp+0..+56] for >8-arg HLE functions.
     * Guest RSP (x4) points at pushed return address ([x4+0]), so arg6=[x4+8], arg7=[x4+16], arg8=[x4+24]... */
    ldp x20, x21, [x4, #24]
    stp x20, x21, [sp, #0]
    ldp x20, x21, [x4, #40]
    stp x20, x21, [sp, #16]
    ldp x20, x21, [x4, #56]
    stp x20, x21, [sp, #32]
    ldp x20, x21, [x4, #72]
    stp x20, x21, [sp, #48]

    /* Marshal SysV AMD64 args -> AAPCS64 args directly from live registers:
     *   X0 = RDI (x7), X1 = RSI (x6), X2 = RDX (x2, already in place!),
     *   X3 = RCX (x1), X4 = R8 (x8), X5 = R9 (x9), X6..X7 = [guest_rsp+8..+16].
     *   V0..V7 are ALREADY loaded with XMM0..XMM7! */
    mov x24, x4                  /* save guest RSP before overwriting x4 */
    mov x0, x7                   /* RDI -> X0 */
    mov x3, x1                   /* RCX -> X3 */
    mov x1, x6                   /* RSI -> X1 */
    mov x4, x8                   /* R8  -> X4 */
    mov x5, x9                   /* R9  -> X5 */
    ldp x6, x7, [x24, #8]        /* guest stack args 6 & 7 */

    /* Call host C HLE function! (x28, x26, x27 are AAPCS64 callee-saved so preserved automatically!) */
    blr x19

    /* Return values: X0 -> RAX (already x0), X1 -> RDX (x2), V0 -> XMM0 (already v0) */
    mov x2, x1

    /* Restore guest callee-saved GPRs and caller LR */
    ldp x3,  x4,  [sp, #64]
    ldp x5,  x12, [sp, #80]
    ldp x13, x14, [sp, #96]
    ldp x15, x30, [sp, #112]

    /* Pop guest return address from guest RSP (x4) as x86 `ret` would, and return to caller */
    add x4, x4, #8
    add sp, sp, #128
    ret
9:
    /* Unresolved host import: spill live GPRs for diagnostics and call ds2_aot_unresolved_import */
    stp x0,  x1,  [x28, #0x00]
    stp x2,  x3,  [x28, #0x10]
    stp x4,  x5,  [x28, #0x20]
    stp x6,  x7,  [x28, #0x30]
    stp x8,  x9,  [x28, #0x40]
    stp x10, x11, [x28, #0x50]
    stp x12, x13, [x28, #0x60]
    stp x14, x15, [x28, #0x70]
    mov x0, x28
    mov x1, x17
    b SYM(ds2_aot_unresolved_import)

/* ============================================================================
 * Register-Preserving C Helper Trampoline (for 128-bit div/idiv, x87, cpuid):
 *   Input:  x17 = C helper fn ptr: void helper(GuestContext *ctx, uint64_t arg0, uint64_t arg1)
 *           x24 = arg0, x25 = arg1
 *   Preserves ALL guest GPRs (reflecting any mutations the helper makes to ctx->gpr/xmm/nzcv/x87),
 *   XMM0..15, NZCV, X26..X28!
 * ============================================================================ */
.globl SYM(ds2_helper_call)
SYM(ds2_helper_call):
    stp x29, x30, [sp, #-16]!
    mov x29, sp

    /* Spill guest GPRs, NZCV, and XMM0..15 into ctx (x28) */
    stp x0,  x1,  [x28, #0x00]
    stp x2,  x3,  [x28, #0x10]
    stp x4,  x5,  [x28, #0x20]
    stp x6,  x7,  [x28, #0x30]
    stp x8,  x9,  [x28, #0x40]
    stp x10, x11, [x28, #0x50]
    stp x12, x13, [x28, #0x60]
    stp x14, x15, [x28, #0x70]

    mrs x19, nzcv
    str w19, [x28, #CTX_NZCV_OFF]

    add x19, x28, #CTX_XMM_OFF
    stp q0,  q1,  [x19, #0x00]
    stp q2,  q3,  [x19, #0x20]
    stp q4,  q5,  [x19, #0x40]
    stp q6,  q7,  [x19, #0x60]
    stp q8,  q9,  [x19, #0x80]
    stp q10, q11, [x19, #0xA0]
    stp q12, q13, [x19, #0xC0]
    stp q14, q15, [x19, #0xE0]

    /* Call C helper(ctx=x28, arg0=x24, arg1=x25) */
    mov x0, x28
    mov x1, x24
    mov x2, x25
    blr x17
    mov x17, x0  /* Optional helper result, independent of guest RAX. */

    /* Reload guest XMM0..15, NZCV, and GPRs X0..X15 (picking up any updates written by helper) */
    add x19, x28, #CTX_XMM_OFF
    ldp q0,  q1,  [x19, #0x00]
    ldp q2,  q3,  [x19, #0x20]
    ldp q4,  q5,  [x19, #0x40]
    ldp q6,  q7,  [x19, #0x60]
    ldp q8,  q9,  [x19, #0x80]
    ldp q10, q11, [x19, #0xA0]
    ldp q12, q13, [x19, #0xC0]
    ldp q14, q15, [x19, #0xE0]

    ldr w19, [x28, #CTX_NZCV_OFF]
    msr nzcv, x19

    ldp x0,  x1,  [x28, #0x00]
    ldp x2,  x3,  [x28, #0x10]
    ldp x4,  x5,  [x28, #0x20]
    ldp x6,  x7,  [x28, #0x30]
    ldp x8,  x9,  [x28, #0x40]
    ldp x10, x11, [x28, #0x50]
    ldp x12, x13, [x28, #0x60]
    ldp x14, x15, [x28, #0x70]

    ldp x29, x30, [sp], #16
    ret
