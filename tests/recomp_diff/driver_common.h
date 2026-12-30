/* Shared differential test driver: executes all 10 kernels across diverse edge-case inputs
 * and prints deterministic hex output lines so x86-64 native (oracle) and lifted ARM64
 * (running on real Android ARM64 hardware) can be diffed bit-for-bit! */
#ifndef DS2_DIFF_DRIVER_H
#define DS2_DIFF_DRIVER_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

/* Backend-implemented dispatch hooks */
static uint64_t call_u64_3(const char *name, uint64_t a, uint64_t b, uint64_t c);
static uint64_t call_u64_2(const char *name, uint64_t a, uint64_t b);
static void     call_ptr_3(const char *name, const void *p0, const void *p1, void *p2);
static uint64_t call_fp4(const char *name, float a, float b, double da, double db);

static uint32_t f2u(float f) { uint32_t u = 0; memcpy(&u, &f, 4); return u; }

static void run_all_diff_tests(void) {
    /* 1. ALU + flags (multiple vectors including 0, signed/unsigned boundaries, max) */
    const uint64_t alu_v[][3] = {
        {0x0000000000000000ULL, 0x0000000000000000ULL, 0},
        {0xffffffffffffffffULL, 0x0000000000000001ULL, 1},
        {0x7fffffffffffffffULL, 0x8000000000000000ULL, 0x55},
        {0x123456789abcdef0ULL, 0xfedcba9876543210ULL, 0xdeadbeefULL},
        {0x000000000000007fULL, 0x0000000000000080ULL, 0xff},
    };
    for (int i = 0; i < 5; ++i) {
        uint64_t r = call_u64_3("kern_alu_flags", alu_v[i][0], alu_v[i][1], alu_v[i][2]);
        printf("alu_flags[%d] = %016llx\n", i, (unsigned long long)r);
    }

    /* 2. MUL / IMUL / 128-by-64 DIV & IDIV */
    const uint64_t md_v[][3] = {
        {0x123456789abcdef0ULL, 0xfedcba9876543210ULL, 0x100000003ULL},
        {0xffffffffffffffffULL, 0x8000000000000001ULL, 0x7fffffffULL},
        {0x0000000000000000ULL, 0x000000000000002aULL, 13},
        {0x5555aaaa3333ccccULL, 0x999966661111eeeeULL, 0x0123456789abcdefULL},
    };
    for (int i = 0; i < 4; ++i) {
        uint64_t r = call_u64_3("kern_mul_div", md_v[i][0], md_v[i][1], md_v[i][2]);
        printf("mul_div[%d] = %016llx\n", i, (unsigned long long)r);
    }

    /* 3. Shifts, Rotates, SHLD/SHRD, BT/BTS/BTR/BTC */
    const uint64_t sh_v[][3] = {
        {0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0},
        {0x0123456789abcdefULL, 0xfedcba9876543210ULL, 1},
        {0x8000000000000001ULL, 0x55555555aaaaaaaaULL, 17},
        {0xdeadbeefcafebabeULL, 0x13579bdf2468ace0ULL, 63},
    };
    for (int i = 0; i < 4; ++i) {
        uint64_t r = call_u64_3("kern_shifts_bitops", sh_v[i][0], sh_v[i][1], sh_v[i][2]);
        printf("shifts[%d] = %016llx\n", i, (unsigned long long)r);
    }

    /* 4. BMI1 + ABM + MOVBE + POPCNT + BSWAP */
    const uint64_t bmi_v[][2] = {
        {0x123456789abcdef0ULL, 0xfedcba9876543210ULL},
        {0x0000000000000000ULL, 0xffffffffffffffffULL},
        {0x8000000000000000ULL, 0x0000000000000001ULL},
    };
    for (int i = 0; i < 3; ++i) {
        uint64_t r = call_u64_2("kern_bmi1", bmi_v[i][0], bmi_v[i][1]);
        printf("bmi1[%d] = %016llx\n", i, (unsigned long long)r);
    }

    /* 5. AVX1 128-bit FP math */
    const float mat16[16] = {
        1.5f, -2.25f, 0.75f, 4.0f,
        -0.5f, 3.0f, -1.25f, 2.5f,
        2.0f, 0.125f, -4.5f, 1.0f,
        -3.25f, 1.75f, 2.25f, -0.5f
    };
    const float vec4[4] = {0.5f, -1.5f, 2.25f, -3.75f};
    float out_fp128[8] = {0};
    call_ptr_3("kern_avx1_fp128", mat16, vec4, out_fp128);
    printf("avx1_fp128 =");
    for (int i = 0; i < 8; ++i) printf(" %08x", f2u(out_fp128[i]));
    printf("\n");

    /* 6. AVX1 256-bit YMM FP math */
    const float a8[8] = {1.25f, -2.5f, 3.75f, -4.0f, 0.5f, 6.25f, -7.5f, 8.125f};
    const float b8[8] = {-0.75f, 2.0f, -1.5f, 3.25f, 4.5f, -0.25f, 1.75f, -2.0f};
    float out_fp256[8] = {0};
    call_ptr_3("kern_avx1_fp256", a8, b8, out_fp256);
    printf("avx1_fp256 =");
    for (int i = 0; i < 8; ++i) printf(" %08x", f2u(out_fp256[i]));
    printf("\n");

    /* 7. AVX1 Integer SIMD */
    const uint32_t ia[4] = {0x12345678u, 0x9abcdef0u, 0x80000001u, 0x7ffffffeu};
    const uint32_t ib[4] = {0xfedcba98u, 0x0000002au, 0xffffffffu, 0x01020304u};
    uint32_t out_i[8] = {0};
    call_ptr_3("kern_avx1_int", ia, ib, out_i);
    printf("avx1_int =");
    for (int i = 0; i < 8; ++i) printf(" %08x", out_i[i]);
    printf("\n");

    /* 8. FP Edge Cases (NaN, -0.0, +0.0, Inf, normal) */
    const float nanf_v = NAN;
    const double nand_v = (double)NAN;
    const float inf_v = INFINITY;
    const struct { float a, b; double da, db; } fp_cases[] = {
        {1.5f, 2.5f, 1.5, 2.5},
        {2.5f, 1.5f, 2.5, 1.5},
        {-0.0f, +0.0f, -0.0, +0.0},
        {nanf_v, 1.0f, nand_v, 1.0},
        {1.0f, nanf_v, 1.0, nand_v},
        {-inf_v, inf_v, -(double)inf_v, (double)inf_v},
        {-3.75f, 3.75f, -3.75, 3.75},
    };
    for (int i = 0; i < 7; ++i) {
        uint64_t r = call_fp4("kern_fp_edges", fp_cases[i].a, fp_cases[i].b, fp_cases[i].da, fp_cases[i].db);
        printf("fp_edges[%d] = %016llx\n", i, (unsigned long long)r);
    }

    /* 9. LOCK Atomics (including cmpxchg16b!) */
    _Alignas(16) uint64_t amem[8] = {
        0x1111222233334444ULL, 0x5555666677778888ULL, 0x9999aaaabbbbccccULL, 0,
        0xdeadbeef00001111ULL, 0xcafebabe22223333ULL, 0, 0
    };
    uint64_t r_atom1 = call_u64_3("kern_atomics", (uint64_t)(uintptr_t)amem, 0x1111222233334444ULL, 0xabcdef0123456789ULL);
    uint64_t r_atom2 = call_u64_3("kern_atomics", (uint64_t)(uintptr_t)amem, 0x0000000000000000ULL, 0x0102030405060708ULL);
    printf("atomics[0] = %016llx\n", (unsigned long long)r_atom1);
    printf("atomics[1] = %016llx\n", (unsigned long long)r_atom2);

    /* 10. Dense PIC Switch Table + String Ops (rep stosd + rep movsb) + Loop */
    uint8_t sbuf[64];
    memset(sbuf, 0, sizeof(sbuf));
    uint64_t r_sw = call_u64_3("kern_switch_loop", 0x123456789abcdef0ULL, 500, (uint64_t)(uintptr_t)sbuf);
    uint64_t sbuf_hash = 0;
    for (int i = 0; i < 64; ++i) sbuf_hash = sbuf_hash * 131 + sbuf[i];
    printf("switch_loop = %016llx buf_hash=%016llx\n", (unsigned long long)r_sw, (unsigned long long)sbuf_hash);

    /* 11. Software x87 FPU math */
    uint64_t r_x87_0 = call_fp4("kern_x87_math", 0.0f, 0.0f, 3.0, 4.0);
    uint64_t r_x87_1 = call_fp4("kern_x87_math", 0.0f, 0.0f, -5.0, 12.0);
    printf("x87[0] = %016llx\n", (unsigned long long)r_x87_0);
    printf("x87[1] = %016llx\n", (unsigned long long)r_x87_1);

    /* 12. Direct call + recursion + O(1) indirect function-pointer dispatch */
    uint64_t r_ci = call_u64_3("kern_calls_indirect", 0x123456789abcdef0ULL, 0xfedcba9876543210ULL, 14);
    printf("calls_indirect = %016llx\n", (unsigned long long)r_ci);
}

#endif
