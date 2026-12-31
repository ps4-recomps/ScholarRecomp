/* Portable C helpers for the ARM64 AOT Static Recompiler Runtime:
 *   - 128-by-64 unsigned/signed division (DIV r64 / IDIV r64)
 *   - CPUID emulation (PS4 Jaguar / AVX1 + BMI1 feature flags)
 *   - Software x87 FPU stack helpers (used by libc.prx long-double math)
 *   - O(1) indirect-branch dispatch table builder & miss diagnostics
 */
#include "aot_runtime.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t guest_offset;
    void    *native_fn;
} Ds2DispatchEntry;

static uint64_t              g_image_base;
static Ds2DispatchEntry     *g_dispatch_table;
static uint64_t              g_dispatch_mask;
static void                **g_import_table;
static Ds2StackAllocFn       g_stack_alloc;
static Ds2UnresolvedImportFn g_unresolved_handler;

static _Thread_local GuestContext *tl_ctx;
static _Thread_local uint64_t      tl_tls_base;
static _Thread_local void         *tl_guest_stack;
static _Thread_local size_t        tl_guest_stack_size;

void ds2_aot_init_runtime(uint64_t image_base, void *dispatch_table, uint64_t dispatch_mask,
                          void **import_table, Ds2StackAllocFn stack_alloc,
                          Ds2UnresolvedImportFn unresolved_handler) {
    g_image_base = image_base;
    g_dispatch_table = (Ds2DispatchEntry *)dispatch_table;
    g_dispatch_mask = dispatch_mask;
    g_import_table = import_table;
    g_stack_alloc = stack_alloc;
    g_unresolved_handler = unresolved_handler;
}

void ds2_aot_set_thread_stack(void *base, size_t size) {
    tl_guest_stack = base;
    tl_guest_stack_size = size;
}

void ds2_aot_set_tls_base(void *tcb) {
    tl_tls_base = (uint64_t)(uintptr_t)tcb;
    if (tl_ctx) tl_ctx->tls_base = tl_tls_base;
}

GuestContext *ds2_aot_current_context(void) {
    return tl_ctx;
}

void *ds2_aot_lookup_offset(uint64_t guest_offset) {
    if (!g_dispatch_table) return NULL;
    uint64_t h = guest_offset >> 2;
    h ^= h >> 16;
    uint64_t slot = h & g_dispatch_mask;
    for (;;) {
        void *fn = g_dispatch_table[slot].native_fn;
        if (!fn) return NULL;
        if (g_dispatch_table[slot].guest_offset == guest_offset) return fn;
        slot = (slot + 1) & g_dispatch_mask;
    }
}

uint64_t ds2_aot_call(uintptr_t guest_fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    return ds2_aot_call6(guest_fn, a0, a1, a2, a3, 0, 0);
}

uint64_t ds2_aot_call6(uintptr_t guest_fn, uint64_t a0, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4, uint64_t a5) {
    uint64_t off = (uint64_t)guest_fn - g_image_base;
    void *native_fn = ds2_aot_lookup_offset(off);
    if (!native_fn) {
        fprintf(stderr, "FATAL [ds2-aot]: ds2_aot_call miss for guest_va=0x%llx (off=0x%llx)\n",
                (unsigned long long)guest_fn, (unsigned long long)off);
        fflush(stderr);
        abort();
    }

    GuestContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.image_base = g_image_base;
    ctx.tls_base = tl_tls_base;
    ctx.dispatch_table = g_dispatch_table;
    ctx.dispatch_mask = g_dispatch_mask;
    ctx.import_table = g_import_table;
    ctx.mxcsr = 0x9fc0u;
    ctx.x87_cw = 0x037fu;
    ctx.x87_tw = 0xffffu;

    if (tl_ctx) {
        ctx.guest_stack_base = tl_ctx->guest_stack_base;
        ctx.guest_stack_size = tl_ctx->guest_stack_size;
        ctx.gpr[4] = (tl_ctx->gpr[4] - 128ULL) & ~15ULL;
    } else {
        if (!tl_guest_stack) {
            const size_t def_size = 2u * 1024u * 1024u;
            tl_guest_stack = g_stack_alloc ? g_stack_alloc(def_size) : malloc(def_size);
            if (!tl_guest_stack) {
                fprintf(stderr, "FATAL [ds2-aot]: cannot allocate guest stack (%zu bytes)\n", def_size);
                abort();
            }
            tl_guest_stack_size = def_size;
        }
        ctx.guest_stack_base = (uint64_t)(uintptr_t)tl_guest_stack;
        ctx.guest_stack_size = tl_guest_stack_size;
        ctx.gpr[4] = (ctx.guest_stack_base + ctx.guest_stack_size - 64ULL) & ~15ULL;
    }

    /* SysV AMD64 integer arguments: RDI, RSI, RDX, RCX, R8, R9. */
    ctx.gpr[7] = a0;
    ctx.gpr[6] = a1;
    ctx.gpr[2] = a2;
    ctx.gpr[1] = a3;
    ctx.gpr[8] = a4;
    ctx.gpr[9] = a5;

    GuestContext *prev = tl_ctx;
    tl_ctx = &ctx;
    ds2_aot_enter(&ctx, native_fn);
    tl_ctx = prev;
    return ctx.gpr[0];
}

void ds2_aot_unresolved_import(GuestContext *ctx, uint64_t import_index) {
    if (g_unresolved_handler) {
        g_unresolved_handler(ctx, import_index);
    }
    fprintf(stderr, "FATAL [ds2-aot]: unresolved host import index=%llu\n",
            (unsigned long long)import_index);
    fflush(stderr);
    abort();
}

void ds2_aot_dispatch_miss(GuestContext *ctx, uint64_t guest_va) {
    uint64_t off = guest_va - ctx->image_base;
    fprintf(stderr, "FATAL [ds2-aot]: indirect dispatch miss for guest_va=0x%llx (off=0x%llx)\n",
            (unsigned long long)guest_va, (unsigned long long)off);
    if (ctx->gpr[4] >= ctx->guest_stack_base &&
        ctx->gpr[4] + 8 <= ctx->guest_stack_base + ctx->guest_stack_size) {
        uint64_t ret_va = 0;
        memcpy(&ret_va, (const void *)(uintptr_t)ctx->gpr[4], 8);
        fprintf(stderr, "  [guest_rsp+0] = 0x%llx (off=0x%llx)\n",
                (unsigned long long)ret_va, (unsigned long long)(ret_va - ctx->image_base));
    }
    fflush(stderr);
    abort();
}

void ds2_aot_build_dispatch_table(GuestContext *ctx, const uint64_t *offsets, void *const *fns, size_t count) {
    size_t cap = 64;
    while (cap < count * 2 + 16) cap <<= 1;
    Ds2DispatchEntry *tbl = (Ds2DispatchEntry *)calloc(cap, sizeof(Ds2DispatchEntry));
    if (!tbl) {
        fprintf(stderr, "FATAL [ds2-aot]: out of memory allocating dispatch table (%zu slots)\n", cap);
        abort();
    }
    uint64_t mask = (uint64_t)(cap - 1);
    for (size_t i = 0; i < count; ++i) {
        uint64_t off = offsets[i];
        uint64_t h = off >> 2;
        h ^= h >> 16;
        uint64_t slot = h & mask;
        while (tbl[slot].native_fn != NULL) {
            slot = (slot + 1) & mask;
        }
        tbl[slot].guest_offset = off;
        tbl[slot].native_fn = fns[i];
    }
    ctx->dispatch_table = tbl;
    ctx->dispatch_mask = mask;
}

/* ============================================================================
 * 128-by-64 Division Helpers (x86-64 DIV r64 / IDIV r64)
 *   Input:  ctx->gpr[0] = RAX (lo), ctx->gpr[2] = RDX (hi), arg0 = divisor
 *   Output: ctx->gpr[0] = quotient, ctx->gpr[2] = remainder
 * ============================================================================ */
void ds2_helper_udiv128(GuestContext *ctx, uint64_t divisor, uint64_t unused) {
    (void)unused;
    if (divisor == 0) {
        fprintf(stderr, "FATAL [ds2-aot]: 64-bit unsigned divide by zero\n");
        abort();
    }
    unsigned __int128 num = ((unsigned __int128)ctx->gpr[2] << 64) | ctx->gpr[0];
    ctx->gpr[0] = (uint64_t)(num / divisor);
    ctx->gpr[2] = (uint64_t)(num % divisor);
}

void ds2_helper_sdiv128(GuestContext *ctx, uint64_t divisor_u, uint64_t unused) {
    (void)unused;
    int64_t divisor = (int64_t)divisor_u;
    if (divisor == 0) {
        fprintf(stderr, "FATAL [ds2-aot]: 64-bit signed divide by zero\n");
        abort();
    }
    __int128 num = ((__int128)(int64_t)ctx->gpr[2] << 64) | ctx->gpr[0];
    ctx->gpr[0] = (uint64_t)(int64_t)(num / divisor);
    ctx->gpr[2] = (uint64_t)(int64_t)(num % divisor);
}

/* ============================================================================
 * CPUID Emulation (PS4 AMD Jaguar profile: SSE1-4.2 + AVX1 + BMI1 + POPCNT + MOVBE)
 * ============================================================================ */
void ds2_helper_cpuid(GuestContext *ctx, uint64_t unused0, uint64_t unused1) {
    (void)unused0;
    (void)unused1;
    uint32_t leaf = (uint32_t)ctx->gpr[0];
    uint32_t subleaf = (uint32_t)ctx->gpr[1];
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    switch (leaf) {
    case 0:
        eax = 0x0d;
        ebx = 0x68747541u; /* "Auth" */
        edx = 0x69746e65u; /* "enti" */
        ecx = 0x444d4163u; /* "cAMD" */
        break;
    case 1:
        eax = 0x00700f01u;
        ebx = 0x00080800u;
        ecx = 0x1e98220bu; /* SSE3, PCLMUL, SSSE3, SSE4.1, SSE4.2, MOVBE, POPCNT, XSAVE, OSXSAVE, AVX */
        edx = 0x178bfbffu; /* FPU, TSC, CMPXCHG8B, CMOV, MMX, FXSR, SSE, SSE2 */
        break;
    case 7:
        if (subleaf == 0) {
            ebx = (1u << 3); /* BMI1 */
        }
        break;
    case 0x80000000u:
        eax = 0x80000008u;
        ebx = 0x68747541u;
        edx = 0x69746e65u;
        ecx = 0x444d4163u;
        break;
    case 0x80000001u:
        ecx = (1u << 5); /* LZCNT (ABM) */
        edx = (1u << 29) | (1u << 27); /* LM, RDTSCP */
        break;
    default:
        break;
    }
    ctx->gpr[0] = eax;
    ctx->gpr[3] = ebx;
    ctx->gpr[1] = ecx;
    ctx->gpr[2] = edx;
}

/* ============================================================================
 * Software x87 FPU Helpers (IEEE-754 double approximation; sufficient for libc.prx)
 *   Encoding passed in `arg0` = (op << 8) | reg_index, `arg1` = memory addr (for mem ops).
 * ============================================================================ */
static inline int x87_top(const GuestContext *ctx) { return (ctx->x87_sw >> 11) & 7; }
static inline void x87_set_top(GuestContext *ctx, int top) {
    ctx->x87_sw = (uint16_t)((ctx->x87_sw & ~(7u << 11)) | (((unsigned)top & 7u) << 11));
}
static inline double *x87_st(GuestContext *ctx, int i) {
    return &ctx->x87_st[(x87_top(ctx) + i) & 7];
}
static inline void x87_push(GuestContext *ctx, double v) {
    int t = (x87_top(ctx) - 1) & 7;
    x87_set_top(ctx, t);
    ctx->x87_st[t] = v;
}
static inline double x87_pop(GuestContext *ctx) {
    int t = x87_top(ctx);
    double v = ctx->x87_st[t];
    x87_set_top(ctx, (t + 1) & 7);
    return v;
}

/* Decode 80-bit extended x87 float from memory to IEEE double */
static double x87_load_f80(const uint8_t *p) {
    uint64_t mant = 0;
    uint16_t se = 0;
    memcpy(&mant, p, 8);
    memcpy(&se, p + 8, 2);
    int sign = (se >> 15) & 1;
    int exp = (se & 0x7fff);
    double val = 0.0;
    if (exp == 0 && mant == 0) {
        val = 0.0;
    } else if (exp == 0x7fff) {
        val = (mant & 0x7fffffffffffffffULL) ? NAN : INFINITY;
    } else {
        val = ldexp((double)mant, exp - 16383 - 63);
    }
    return sign ? -val : val;
}

/* Encode IEEE double to 80-bit extended x87 float in memory */
static void x87_store_f80(uint8_t *p, double v) {
    uint64_t mant = 0;
    uint16_t se = 0;
    int sign = signbit(v) ? 1 : 0;
    double av = fabs(v);
    if (isnan(v)) {
        se = 0x7fff;
        mant = 0xc000000000000000ULL;
    } else if (isinf(v)) {
        se = (uint16_t)((sign << 15) | 0x7fff);
        mant = 0x8000000000000000ULL;
    } else if (av == 0.0) {
        se = (uint16_t)(sign << 15);
        mant = 0;
    } else {
        int e = 0;
        double m = frexp(av, &e); /* m in [0.5, 1.0) */
        mant = (uint64_t)ldexp(m, 64);
        int exp80 = (e - 1) + 16383;
        if (exp80 < 0) exp80 = 0;
        if (exp80 > 0x7ffe) exp80 = 0x7ffe;
        se = (uint16_t)((sign << 15) | exp80);
    }
    memcpy(p, &mant, 8);
    memcpy(p + 8, &se, 2);
}

/* x87 opcodes shared with recomp/lifter.cpp */
enum {
    X87_FLD_F32 = 1, X87_FLD_F64, X87_FLD_F80, X87_FLD_ST,
    X87_FLDZ, X87_FLD1, X87_FLDPI,
    X87_FILD_I16, X87_FILD_I32, X87_FILD_I64,
    X87_FST_F32, X87_FST_F64, X87_FST_ST,
    X87_FSTP_F32, X87_FSTP_F64, X87_FSTP_F80, X87_FSTP_ST,
    X87_FISTTP_I16, X87_FISTTP_I32, X87_FISTTP_I64,
    X87_FISTP_I16, X87_FISTP_I32, X87_FISTP_I64,
    X87_FXCH, X87_FCHS, X87_FABS, X87_FSQRT, X87_FRNDINT,
    X87_FSIN, X87_FCOS, X87_FSINCOS, X87_FSCALE, X87_FPREM1, X87_FPREM, X87_FXTRACT,
    X87_FADD, X87_FADDP, X87_FSUB, X87_FSUBP, X87_FSUBR, X87_FSUBRP,
    X87_FMUL, X87_FMULP, X87_FDIV, X87_FDIVP, X87_FDIVR, X87_FDIVRP,
    X87_FUCOMI, X87_FUCOMIP,
    X87_FCMOVNE, X87_FCMOVNBE, X87_FCMOVBE, X87_FCMOVNB, X87_FCMOVNU, X87_FCMOVU,
    X87_FNSTCW, X87_FLDCW, X87_FNSTSW_AX, X87_FNSTSW_MEM, X87_FNCLEX, X87_FNINIT,
};

static double x87_read_mem_fp(uint64_t addr, int sz) {
    if (sz == 4) { float f; memcpy(&f, (const void *)(uintptr_t)addr, 4); return (double)f; }
    if (sz == 8) { double d; memcpy(&d, (const void *)(uintptr_t)addr, 8); return d; }
    return x87_load_f80((const uint8_t *)(uintptr_t)addr);
}

void ds2_helper_x87(GuestContext *ctx, uint64_t encoded, uint64_t mem_addr) {
    unsigned op = (unsigned)(encoded >> 16);
    int dst_idx = (int)((encoded >> 8) & 0xffu);
    int src_idx = (int)(encoded & 0xffu); /* or byte size for mem ops */
    int is_mem = (mem_addr != 0);

    switch (op) {
    case X87_FLD_F32: x87_push(ctx, x87_read_mem_fp(mem_addr, 4)); break;
    case X87_FLD_F64: x87_push(ctx, x87_read_mem_fp(mem_addr, 8)); break;
    case X87_FLD_F80: x87_push(ctx, x87_read_mem_fp(mem_addr, 10)); break;
    case X87_FLD_ST:  { double v = *x87_st(ctx, src_idx); x87_push(ctx, v); } break;
    case X87_FLDZ:    x87_push(ctx, 0.0); break;
    case X87_FLD1:    x87_push(ctx, 1.0); break;
    case X87_FLDPI:   x87_push(ctx, 3.14159265358979323846); break;
    case X87_FILD_I16: { int16_t v; memcpy(&v, (const void *)(uintptr_t)mem_addr, 2); x87_push(ctx, (double)v); } break;
    case X87_FILD_I32: { int32_t v; memcpy(&v, (const void *)(uintptr_t)mem_addr, 4); x87_push(ctx, (double)v); } break;
    case X87_FILD_I64: { int64_t v; memcpy(&v, (const void *)(uintptr_t)mem_addr, 8); x87_push(ctx, (double)v); } break;
    case X87_FST_F32:  { float f = (float)*x87_st(ctx, 0); memcpy((void *)(uintptr_t)mem_addr, &f, 4); } break;
    case X87_FST_F64:  { double d = *x87_st(ctx, 0); memcpy((void *)(uintptr_t)mem_addr, &d, 8); } break;
    case X87_FST_ST:   *x87_st(ctx, dst_idx) = *x87_st(ctx, 0); break;
    case X87_FSTP_F32: { float f = (float)x87_pop(ctx); memcpy((void *)(uintptr_t)mem_addr, &f, 4); } break;
    case X87_FSTP_F64: { double d = x87_pop(ctx); memcpy((void *)(uintptr_t)mem_addr, &d, 8); } break;
    case X87_FSTP_F80: x87_store_f80((uint8_t *)(uintptr_t)mem_addr, x87_pop(ctx)); break;
    case X87_FSTP_ST:  { double v = *x87_st(ctx, 0); *x87_st(ctx, dst_idx) = v; x87_pop(ctx); } break;
    case X87_FISTTP_I16: { int16_t v = (int16_t)trunc(x87_pop(ctx)); memcpy((void *)(uintptr_t)mem_addr, &v, 2); } break;
    case X87_FISTTP_I32: { int32_t v = (int32_t)trunc(x87_pop(ctx)); memcpy((void *)(uintptr_t)mem_addr, &v, 4); } break;
    case X87_FISTTP_I64: { int64_t v = (int64_t)trunc(x87_pop(ctx)); memcpy((void *)(uintptr_t)mem_addr, &v, 8); } break;
    case X87_FISTP_I16:  { int16_t v = (int16_t)lrint(x87_pop(ctx)); memcpy((void *)(uintptr_t)mem_addr, &v, 2); } break;
    case X87_FISTP_I32:  { int32_t v = (int32_t)lrint(x87_pop(ctx)); memcpy((void *)(uintptr_t)mem_addr, &v, 4); } break;
    case X87_FISTP_I64:  { int64_t v = (int64_t)llrint(x87_pop(ctx)); memcpy((void *)(uintptr_t)mem_addr, &v, 8); } break;
    case X87_FXCH: { double *a = x87_st(ctx, 0), *b = x87_st(ctx, src_idx); double t = *a; *a = *b; *b = t; } break;
    case X87_FCHS: *x87_st(ctx, 0) = -(*x87_st(ctx, 0)); break;
    case X87_FABS: *x87_st(ctx, 0) = fabs(*x87_st(ctx, 0)); break;
    case X87_FSQRT: *x87_st(ctx, 0) = sqrt(*x87_st(ctx, 0)); break;
    case X87_FRNDINT: *x87_st(ctx, 0) = rint(*x87_st(ctx, 0)); break;
    case X87_FSIN: *x87_st(ctx, 0) = sin(*x87_st(ctx, 0)); break;
    case X87_FCOS: *x87_st(ctx, 0) = cos(*x87_st(ctx, 0)); break;
    case X87_FSINCOS: { double a = *x87_st(ctx, 0); *x87_st(ctx, 0) = sin(a); x87_push(ctx, cos(a)); } break;
    case X87_FSCALE: *x87_st(ctx, 0) = ldexp(*x87_st(ctx, 0), (int)trunc(*x87_st(ctx, 1))); break;
    case X87_FPREM1: *x87_st(ctx, 0) = remainder(*x87_st(ctx, 0), *x87_st(ctx, 1)); break;
    case X87_FPREM:  *x87_st(ctx, 0) = fmod(*x87_st(ctx, 0), *x87_st(ctx, 1)); break;
    case X87_FXTRACT: {
        int e = 0; double m = frexp(*x87_st(ctx, 0), &e);
        *x87_st(ctx, 0) = (double)(e - 1); x87_push(ctx, m * 2.0);
    } break;
    case X87_FADD:   *x87_st(ctx, dst_idx) += is_mem ? x87_read_mem_fp(mem_addr, src_idx) : *x87_st(ctx, src_idx); break;
    case X87_FADDP:  *x87_st(ctx, dst_idx) += *x87_st(ctx, 0); x87_pop(ctx); break;
    case X87_FSUB:   *x87_st(ctx, dst_idx) -= is_mem ? x87_read_mem_fp(mem_addr, src_idx) : *x87_st(ctx, src_idx); break;
    case X87_FSUBP:  *x87_st(ctx, dst_idx) -= *x87_st(ctx, 0); x87_pop(ctx); break;
    case X87_FSUBR:  *x87_st(ctx, dst_idx) = (is_mem ? x87_read_mem_fp(mem_addr, src_idx) : *x87_st(ctx, src_idx)) - *x87_st(ctx, dst_idx); break;
    case X87_FSUBRP: *x87_st(ctx, dst_idx) = *x87_st(ctx, 0) - *x87_st(ctx, dst_idx); x87_pop(ctx); break;
    case X87_FMUL:   *x87_st(ctx, dst_idx) *= is_mem ? x87_read_mem_fp(mem_addr, src_idx) : *x87_st(ctx, src_idx); break;
    case X87_FMULP:  *x87_st(ctx, dst_idx) *= *x87_st(ctx, 0); x87_pop(ctx); break;
    case X87_FDIV:   *x87_st(ctx, dst_idx) /= is_mem ? x87_read_mem_fp(mem_addr, src_idx) : *x87_st(ctx, src_idx); break;
    case X87_FDIVP:  *x87_st(ctx, dst_idx) /= *x87_st(ctx, 0); x87_pop(ctx); break;
    case X87_FDIVR:  *x87_st(ctx, dst_idx) = (is_mem ? x87_read_mem_fp(mem_addr, src_idx) : *x87_st(ctx, src_idx)) / *x87_st(ctx, dst_idx); break;
    case X87_FDIVRP: *x87_st(ctx, dst_idx) = *x87_st(ctx, 0) / *x87_st(ctx, dst_idx); x87_pop(ctx); break;
    case X87_FUCOMI:
    case X87_FUCOMIP: {
        double a = *x87_st(ctx, 0), b = *x87_st(ctx, src_idx);
        /* Set canonical SubBorrow NZCV (Z = ZF, C = !CF, N = 0, V = 0) + ctx->pf */
        uint32_t nzcv = 0;
        if (isnan(a) || isnan(b)) {
            nzcv = (1u << 30); /* Z=1, C=0 (CF=1) */
            ctx->pf = 1;
        } else if (a == b) {
            nzcv = (1u << 30) | (1u << 29); /* Z=1, C=1 (CF=0) */
            ctx->pf = 0;
        } else if (a < b) {
            nzcv = 0; /* Z=0, C=0 (CF=1) */
            ctx->pf = 0;
        } else {
            nzcv = (1u << 29); /* Z=0, C=1 (CF=0) */
            ctx->pf = 0;
        }
        ctx->nzcv = nzcv;
        if (op == X87_FUCOMIP) x87_pop(ctx);
    } break;
    case X87_FNSTCW: memcpy((void *)(uintptr_t)mem_addr, &ctx->x87_cw, 2); break;
    case X87_FLDCW:  memcpy(&ctx->x87_cw, (const void *)(uintptr_t)mem_addr, 2); break;
    case X87_FNSTSW_AX: ctx->gpr[0] = (ctx->gpr[0] & ~0xffffULL) | ctx->x87_sw; break;
    case X87_FNSTSW_MEM: memcpy((void *)(uintptr_t)mem_addr, &ctx->x87_sw, 2); break;
    case X87_FNCLEX: ctx->x87_sw &= 0x7f00u; break;
    case X87_FNINIT: ctx->x87_cw = 0x037fu; ctx->x87_sw = 0; ctx->x87_tw = 0xffffu; break;
    default: break;
    }
}
