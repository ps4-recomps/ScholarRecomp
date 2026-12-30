/* ARM64 Hardware Runner (Android ARM64 / macOS / Linux ARM64):
 * Loads the flat guest image (for RIP-relative .rodata / jump tables) and invokes
 * every lifted ARM64 kernel through ds2_aot_enter(&ctx, fn). */
#include "guest_exec.h"
#include "kernels_symtab.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void ds2_aot_enter(GuestContext *ctx, void *native_fn);
extern void ds2_aot_build_dispatch_table(GuestContext *ctx, const uint64_t *offsets, void *const *fns, size_t count);

/* Lifted ARM64 kernel symbols */
extern void kern_alu_flags(void);
extern void kern_mul_div(void);
extern void kern_shifts_bitops(void);
extern void kern_bmi1(void);
extern void kern_avx1_fp128(void);
extern void kern_avx1_fp256(void);
extern void kern_avx1_int(void);
extern void kern_fp_edges(void);
extern void kern_atomics(void);
extern void kern_switch_loop(void);
extern void kern_x87_math(void);
extern void kern_helper_mix(void);
extern void kern_fib_rec(void);
extern void kern_calls_indirect(void);

#include "driver_common.h"

static uint8_t *g_guest_img = NULL;
static _Alignas(16) uint8_t g_guest_stack[65536];
static void *g_dispatch_tbl = NULL;
static uint64_t g_dispatch_mask = 0;

static void *lookup_lifted(const char *name) {
    if (!strcmp(name, "kern_alu_flags")) return (void *)kern_alu_flags;
    if (!strcmp(name, "kern_mul_div")) return (void *)kern_mul_div;
    if (!strcmp(name, "kern_shifts_bitops")) return (void *)kern_shifts_bitops;
    if (!strcmp(name, "kern_bmi1")) return (void *)kern_bmi1;
    if (!strcmp(name, "kern_avx1_fp128")) return (void *)kern_avx1_fp128;
    if (!strcmp(name, "kern_avx1_fp256")) return (void *)kern_avx1_fp256;
    if (!strcmp(name, "kern_avx1_int")) return (void *)kern_avx1_int;
    if (!strcmp(name, "kern_fp_edges")) return (void *)kern_fp_edges;
    if (!strcmp(name, "kern_atomics")) return (void *)kern_atomics;
    if (!strcmp(name, "kern_switch_loop")) return (void *)kern_switch_loop;
    if (!strcmp(name, "kern_x87_math")) return (void *)kern_x87_math;
    if (!strcmp(name, "kern_helper_mix")) return (void *)kern_helper_mix;
    if (!strcmp(name, "kern_fib_rec")) return (void *)kern_fib_rec;
    if (!strcmp(name, "kern_calls_indirect")) return (void *)kern_calls_indirect;
    fprintf(stderr, "missing lifted symbol %s\n", name);
    exit(1);
}

static void init_ctx(GuestContext *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->image_base = (uint64_t)(uintptr_t)g_guest_img;
    ctx->dispatch_table = g_dispatch_tbl;
    ctx->dispatch_mask = g_dispatch_mask;
    ctx->gpr[4] = (uint64_t)(uintptr_t)(g_guest_stack + sizeof(g_guest_stack) - 128); /* RSP (16B aligned) */
    ctx->mxcsr = 0x9fc0;
    ctx->x87_cw = 0x037f;
}

static uint64_t call_u64_3(const char *name, uint64_t a, uint64_t b, uint64_t c) {
    GuestContext ctx;
    init_ctx(&ctx);
    ctx.gpr[7] = a; /* RDI */
    ctx.gpr[6] = b; /* RSI */
    ctx.gpr[2] = c; /* RDX */
    ds2_aot_enter(&ctx, lookup_lifted(name));
    return ctx.gpr[0];
}

static uint64_t call_u64_2(const char *name, uint64_t a, uint64_t b) {
    GuestContext ctx;
    init_ctx(&ctx);
    ctx.gpr[7] = a; /* RDI */
    ctx.gpr[6] = b; /* RSI */
    ds2_aot_enter(&ctx, lookup_lifted(name));
    return ctx.gpr[0];
}

static void call_ptr_3(const char *name, const void *p0, const void *p1, void *p2) {
    GuestContext ctx;
    init_ctx(&ctx);
    ctx.gpr[7] = (uint64_t)(uintptr_t)p0; /* RDI */
    ctx.gpr[6] = (uint64_t)(uintptr_t)p1; /* RSI */
    ctx.gpr[2] = (uint64_t)(uintptr_t)p2; /* RDX */
    ds2_aot_enter(&ctx, lookup_lifted(name));
}

static uint64_t call_fp4(const char *name, float a, float b, double da, double db) {
    GuestContext ctx;
    init_ctx(&ctx);
    if (!strcmp(name, "kern_x87_math")) {
        memcpy(ctx.xmm[0], &da, 8);
        memcpy(ctx.xmm[1], &db, 8);
    } else {
        memcpy(ctx.xmm[0], &a, 4);
        memcpy(ctx.xmm[1], &b, 4);
        memcpy(ctx.xmm[2], &da, 8);
        memcpy(ctx.xmm[3], &db, 8);
    }
    ds2_aot_enter(&ctx, lookup_lifted(name));
    return ctx.gpr[0];
}

extern void ds2_call_host_import(void);

/* Host C function with 10 integer args (6 reg + 4 guest stack -> 8 AAPCS64 reg + 2 host stack) + 4 floats */
static uint64_t mock_host_hle(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                              uint64_t a8, uint64_t a9,
                              float f0, float f1, float f2, float f3) {
    uint64_t sum_i = a0 + a1 * 3 + a2 * 5 + a3 * 7 + a4 * 11 + a5 * 13 + a6 * 17 + a7 * 19 + a8 * 23 + a9 * 29;
    uint32_t fb = f2u(f0 + f1 * 2.0f + f2 * 3.0f + f3 * 4.0f);
    return sum_i ^ ((uint64_t)fb << 32);
}

/* Tiny ARM64 thunk matching ds2-recomp's generated ds2_imp_0 */
__asm__(
    ".text\n.align 4\n"
    "mock_imp_thunk:\n"
    "    mov w17, #0\n"
    "    b ds2_call_host_import\n"
);
extern void mock_imp_thunk(void);

static void test_universal_hle_trampoline(void) {
    void *imports[1] = { (void *)mock_host_hle };
    GuestContext ctx;
    init_ctx(&ctx);
    ctx.import_table = imports;

    /* Set SysV AMD64 args 0..5 (RDI, RSI, RDX, RCX, R8, R9) and callee-saved canary regs (RBX, RBP, R12..R15) */
    ctx.gpr[7] = 10; ctx.gpr[6] = 20; ctx.gpr[2] = 30; ctx.gpr[1] = 40; ctx.gpr[8] = 50; ctx.gpr[9] = 60;
    ctx.gpr[3] = 0x1111222233334444ULL; /* RBX */
    ctx.gpr[5] = 0x5555666677778888ULL; /* RBP */
    ctx.gpr[12] = 0xaaaa0000bbbb1111ULL;
    ctx.gpr[15] = 0xcccc2222dddd3333ULL;

    /* Push guest stack args 6, 7, 8, 9 right above RSP (ds2_aot_enter will push return sentinel at [RSP-8]) */
    uint64_t *gsp = (uint64_t *)(uintptr_t)ctx.gpr[4];
    gsp[0] = 70; gsp[1] = 80; gsp[2] = 90; gsp[3] = 100;

    float f0 = 1.5f, f1 = -2.25f, f2 = 3.75f, f3 = 0.5f;
    memcpy(ctx.xmm[0], &f0, 4); memcpy(ctx.xmm[1], &f1, 4);
    memcpy(ctx.xmm[2], &f2, 4); memcpy(ctx.xmm[3], &f3, 4);

    ds2_aot_enter(&ctx, (void *)mock_imp_thunk);

    uint64_t expect = mock_host_hle(10, 20, 30, 40, 50, 60, 70, 80, 90, 100, f0, f1, f2, f3);
    if (ctx.gpr[0] != expect ||
        ctx.gpr[3] != 0x1111222233334444ULL ||
        ctx.gpr[5] != 0x5555666677778888ULL ||
        ctx.gpr[12] != 0xaaaa0000bbbb1111ULL ||
        ctx.gpr[15] != 0xcccc2222dddd3333ULL) {
        fprintf(stderr, "FAIL: universal HLE trampoline mismatch! got=%016llx expect=%016llx\n",
                (unsigned long long)ctx.gpr[0], (unsigned long long)expect);
        exit(2);
    }
    fprintf(stderr, "PASS: universal SysV-AMD64 <-> AAPCS64 HLE trampoline (10 int + 4 float args) verified!\n");
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: runner_arm64 <flat_image.bin>\n"); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen"); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_guest_img = (uint8_t *)malloc((size_t)sz);
    if (!g_guest_img || fread(g_guest_img, 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "read image failed\n");
        return 1;
    }
    fclose(f);

    /* Populate O(1) indirect-branch dispatch table for all lifted kernels */
    uint64_t offs[32];
    void *fns[32];
    size_t cnt = 0;
    for (size_t i = 0; kKernelSyms[i].name && cnt < 32; ++i) {
        offs[cnt] = kKernelSyms[i].offset;
        fns[cnt] = lookup_lifted(kKernelSyms[i].name);
        ++cnt;
    }
    GuestContext tmp_ctx;
    memset(&tmp_ctx, 0, sizeof(tmp_ctx));
    ds2_aot_build_dispatch_table(&tmp_ctx, offs, fns, cnt);
    g_dispatch_tbl = tmp_ctx.dispatch_table;
    g_dispatch_mask = tmp_ctx.dispatch_mask;

    run_all_diff_tests();
    test_universal_hle_trampoline();
    return 0;
}
