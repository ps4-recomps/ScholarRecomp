/* Differential test kernels compiled with `-target x86_64-unknown-linux-gnu -march=btver2 -O2`
 * (AMD Jaguar = PS4 CPU ISA: SSE1-4.2 + AVX1 + BMI1 + LZCNT + POPCNT + MOVBE).
 *
 * Every function is self-contained (zero external library calls) and takes simple scalar/pointer
 * arguments via System V AMD64 ABI so the exact same compiled x86-64 bytes can be executed
 * natively on Windows x64 (oracle) and lifted to ARM64 by ds2-recomp and run on ARM64 hardware! */
#include <stdint.h>
#include <stddef.h>
#include <immintrin.h>

/* 1. 64-bit / 32-bit / 16-bit / 8-bit ALU + carry/borrow/overflow flags + adc/sbb + cmov/setcc */
uint64_t kern_alu_flags(uint64_t a, uint64_t b, uint64_t c) {
    uint64_t acc = 0;
    /* 128-bit add using adc */
    unsigned __int128 s1 = (unsigned __int128)a + (unsigned __int128)b + ((unsigned __int128)c << 64);
    unsigned __int128 s2 = (unsigned __int128)(a ^ 0xdeadbeefcafebabeULL) + (unsigned __int128)(b * 3);
    unsigned __int128 sum = s1 + s2;
    unsigned __int128 diff = s1 - s2;
    acc ^= (uint64_t)sum ^ (uint64_t)(sum >> 64);
    acc = (acc * 1315423911ULL) ^ (uint64_t)diff ^ (uint64_t)(diff >> 64);

    /* Explicit 8-bit and 16-bit arithmetic with overflow/carry/sign/zero branches */
    uint8_t u8a = (uint8_t)a, u8b = (uint8_t)b;
    uint8_t u8s = (uint8_t)(u8a + u8b);
    if (u8s < u8a) acc ^= 0x1111ULL;
    if ((int8_t)u8a < (int8_t)u8b) acc ^= 0x2222ULL;
    if ((int8_t)(u8a - u8b) <= 0) acc ^= 0x4444ULL;

    uint16_t u16a = (uint16_t)(a >> 8), u16b = (uint16_t)(b >> 8);
    uint16_t u16d = (uint16_t)(u16a - u16b);
    if (u16a < u16b) acc ^= 0x8888ULL;
    if ((int16_t)u16a >= (int16_t)u16b) acc ^= 0x10101ULL;
    acc ^= (uint64_t)u16d << 16;

    /* Explicit inline asm testing INC preserving CF, NEG flags, 8-bit ADC/SBB, and SETcc/CMOVcc */
    uint64_t r1 = a, r2 = b, flags_out = 0;
    __asm__ volatile(
        "stc\n\t"
        "inc %[r1]\n\t"          /* must preserve CF=1! */
        "setb %%al\n\t"
        "movzbl %%al, %%eax\n\t"
        "add %%rax, %[fo]\n\t"
        "clc\n\t"
        "dec %[r2]\n\t"          /* must preserve CF=0! */
        "setae %%al\n\t"
        "movzbl %%al, %%eax\n\t"
        "shl $4, %%rax\n\t"
        "add %%rax, %[fo]\n\t"
        "mov $0xff, %%al\n\t"
        "mov $0x02, %%dl\n\t"
        "stc\n\t"
        "adc %%dl, %%al\n\t"     /* 0xff + 0x02 + 1 = 0x02, CF=1 */
        "setb %%cl\n\t"
        "movzbl %%al, %%eax\n\t"
        "movzbl %%cl, %%ecx\n\t"
        "shl $8, %%rax\n\t"
        "shl $16, %%rcx\n\t"
        "xor %%rax, %[fo]\n\t"
        "xor %%rcx, %[fo]\n\t"
        "mov $0x01, %%al\n\t"
        "mov $0x02, %%dl\n\t"
        "stc\n\t"
        "sbb %%dl, %%al\n\t"     /* 0x01 - 0x02 - 1 = 0xfe, CF=1 */
        "setb %%cl\n\t"
        "movzbl %%al, %%eax\n\t"
        "movzbl %%cl, %%ecx\n\t"
        "shl $24, %%rax\n\t"
        "shl $32, %%rcx\n\t"
        "xor %%rax, %[fo]\n\t"
        "xor %%rcx, %[fo]\n\t"
        "neg %[r1]\n\t"
        "setb %%al\n\t"
        "movzbl %%al, %%eax\n\t"
        "shl $40, %%rax\n\t"
        "xor %%rax, %[fo]\n\t"
        : [r1] "+r"(r1), [r2] "+r"(r2), [fo] "+r"(flags_out)
        :
        : "rax", "rcx", "rdx", "cc");

    return acc ^ r1 ^ r2 ^ flags_out;
}

/* 2. MUL, IMUL (1/2/3-op), DIV, IDIV (32-bit, 64-bit fast-path, and true 128-by-64!) */
uint64_t kern_mul_div(uint64_t a, uint64_t b, uint64_t d) {
    if (d == 0) d = 7;
    uint64_t u_q = 0, u_r = 0, s_q = 0, s_r = 0;
    /* True 128-by-64 unsigned division: (hi=a % d, lo=b) / d */
    uint64_t hi_u = a % d;
    __asm__ volatile("div %[div]" : "=a"(u_q), "=d"(u_r) : "a"(b), "d"(hi_u), [div]"r"(d) : "cc");

    /* True 128-by-64 signed division (bounded so quotient fits in int64) */
    int64_t sd = (int64_t)(d | 1ULL);
    if (sd < 0) sd = -sd;
    if (sd < 3) sd = 3;
    int64_t hi_s = (int64_t)(a % (uint64_t)(sd / 2 + 1)) - (sd / 4);
    __asm__ volatile("idiv %[div]" : "=a"(s_q), "=d"(s_r) : "a"(b), "d"(hi_s), [div]"r"(sd) : "cc");

    /* 32-bit unsigned & signed div */
    uint32_t d32 = (uint32_t)(d | 1u);
    uint32_t q32u = (uint32_t)a / d32;
    uint32_t r32u = (uint32_t)a % d32;
    int32_t q32s = (int32_t)b / (int32_t)(d32 | 0x80000001u);
    int32_t r32s = (int32_t)b % (int32_t)(d32 | 0x80000001u);

    /* 64x64 -> 128 unsigned & signed multiply */
    unsigned __int128 um = (unsigned __int128)a * (unsigned __int128)b;
    __int128 sm = (__int128)(int64_t)a * (__int128)(int64_t)b;

    return u_q ^ (u_r << 7) ^ s_q ^ (s_r << 11) ^
           ((uint64_t)q32u << 32) ^ r32u ^ ((uint64_t)(uint32_t)q32s << 16) ^ (uint32_t)r32s ^
           (uint64_t)um ^ (uint64_t)(um >> 64) ^ (uint64_t)sm ^ (uint64_t)((unsigned __int128)sm >> 64);
}

/* 3. Shifts, Rotates (const & var, count==0 flag preservation), SHLD/SHRD, BT/BTS/BTR/BTC */
uint64_t kern_shifts_bitops(uint64_t a, uint64_t b, uint64_t cnt) {
    uint64_t r = a;
    uint32_t c32 = (uint32_t)cnt;
    __asm__ volatile(
        "mov %[c], %%rcx\n\t"
        "shl %%cl, %[r]\n\t"
        "ror $13, %[r]\n\t"
        "rol %%cl, %[r]\n\t"
        "shld $19, %[b], %[r]\n\t"
        "shrd $7, %[b], %[r]\n\t"
        "bts $41, %[r]\n\t"
        "btr $12, %[r]\n\t"
        "btc $3, %[r]\n\t"
        /* Test shift-by-0 MUST preserve CF=1! */
        "xor %%ecx, %%ecx\n\t"
        "stc\n\t"
        "shl %%cl, %[r]\n\t"
        "setb %%al\n\t"
        "movzbl %%al, %%eax\n\t"
        "add %%rax, %[r]\n\t"
        : [r] "+r"(r)
        : [b] "r"(b), [c] "r"((uint64_t)c32)
        : "rax", "rcx", "cc");
    return r;
}

/* 4. BMI1 + ABM + MOVBE + BSWAP + POPCNT (AMD Jaguar / PS4 native bitops) */
uint64_t kern_bmi1(uint64_t a, uint64_t b) {
    uint64_t r1 = _bextr_u64(a, 7, 19);
    uint64_t r2 = _andn_u64(a, b);
    uint64_t r3 = _tzcnt_u64(a | (1ULL << 50));
    uint64_t r4 = _lzcnt_u64(b | 1ULL);
    uint64_t r5 = _blsi_u64(a);
    uint64_t r6 = _blsr_u64(b);
    uint64_t r7 = (uint64_t)__builtin_popcountll(a ^ b);
    uint64_t r8 = __builtin_bswap64(a);
    uint64_t r9 = 0;
    uint64_t mem_val = b;
    __asm__ volatile("movbe (%[p]), %[o]" : [o]"=r"(r9) : [p]"r"(&mem_val));
    return r1 ^ (r2 << 3) ^ (r3 << 11) ^ (r4 << 19) ^ r5 ^ r6 ^ (r7 << 27) ^ r8 ^ r9;
}

/* 5. AVX1 128-bit FP math: 4x4 matrix * vec4 + dot + blend + shuffle + cmp + movmsk */
void kern_avx1_fp128(const float *mat16, const float *vec4, float *out8) {
    __m128 v = _mm_loadu_ps(vec4);
    __m128 r0 = _mm_loadu_ps(mat16 + 0);
    __m128 r1 = _mm_loadu_ps(mat16 + 4);
    __m128 r2 = _mm_loadu_ps(mat16 + 8);
    __m128 r3 = _mm_loadu_ps(mat16 + 12);

    /* Dot products with vdpps */
    __m128 d0 = _mm_dp_ps(r0, v, 0xf1);
    __m128 d1 = _mm_dp_ps(r1, v, 0xf2);
    __m128 d2 = _mm_dp_ps(r2, v, 0xf4);
    __m128 d3 = _mm_dp_ps(r3, v, 0xf8);
    __m128 res = _mm_or_ps(_mm_or_ps(d0, d1), _mm_or_ps(d2, d3));

    /* Shuffle, hadd, blendv, cmp, movmsk */
    __m128 shuf = _mm_shuffle_ps(res, v, _MM_SHUFFLE(2, 0, 3, 1));
    __m128 hadd = _mm_hadd_ps(res, shuf);
    __m128 cmp  = _mm_cmp_ps(hadd, res, _CMP_GT_OQ);
    __m128 blnd = _mm_blendv_ps(res, hadd, cmp);
    int mask = _mm_movemask_ps(cmp);

    /* Scalar FP + cvt + insertps */
    __m128 sc = _mm_cvtsi32_ss(blnd, mask * 17 + 3);
    __m128 fin = _mm_add_ps(blnd, _mm_mul_ps(shuf, _mm_set1_ps(0.25f)));
    fin = _mm_insert_ps(fin, sc, 0x30); /* insert s[0] into lane 3 */

    _mm_storeu_ps(out8 + 0, res);
    _mm_storeu_ps(out8 + 4, fin);
}

/* 6. AVX1 256-bit YMM FP math (exercises ymm_hi[16] + vinsertf128/vextractf128 + 256b vaddps/vmulps/vcmpps) */
void kern_avx1_fp256(const float *a8, const float *b8, float *out8) {
    __m256 va = _mm256_loadu_ps(a8);
    __m256 vb = _mm256_loadu_ps(b8);
    __m256 prod = _mm256_mul_ps(va, vb);
    __m256 sum  = _mm256_add_ps(prod, _mm256_sub_ps(va, vb));
    __m256 cmp  = _mm256_cmp_ps(sum, va, _CMP_LE_OQ);
    __m256 sel  = _mm256_blendv_ps(sum, prod, cmp);
    /* Swap low & high 128-bit halves using vextractf128 + vinsertf128 */
    __m128 lo = _mm256_extractf128_ps(sel, 0);
    __m128 hi = _mm256_extractf128_ps(sel, 1);
    __m256 swapped = _mm256_insertf128_ps(_mm256_castps128_ps256(hi), lo, 1);
    _mm256_storeu_ps(out8, swapped);
}

/* 7. AVX1 Integer SIMD (vpadd, vpmulld, vpshufb, vpalignr, vpackssdw, vpmovzx, shifts, vptest) */
void kern_avx1_int(const uint32_t *in_a, const uint32_t *in_b, uint32_t *out8) {
    __m128i a = _mm_loadu_si128((const __m128i *)in_a);
    __m128i b = _mm_loadu_si128((const __m128i *)in_b);

    __m128i sum = _mm_add_epi32(a, b);
    __m128i mul = _mm_mullo_epi32(a, b);
    __m128i shf = _mm_shuffle_epi8(sum, _mm_setr_epi8(3,2,1,0, 7,6,5,4, -1,11,10,9, 15,14,13,12));
    __m128i alg = _mm_alignr_epi8(mul, shf, 5);
    __m128i cmp = _mm_cmpgt_epi32(alg, sum);
    __m128i mx  = _mm_max_epi32(alg, mul);
    __m128i shl = _mm_slli_epi32(mx, 3);
    __m128i sar = _mm_srai_epi32(sum, 2);
    __m128i pk  = _mm_packs_epi32(shl, sar);
    __m128i zx  = _mm_cvtepu8_epi32(pk);
    int zf = _mm_testz_si128(cmp, a);
    __m128i res = _mm_xor_si128(_mm_xor_si128(alg, pk), _mm_add_epi32(zx, _mm_set1_epi32(zf)));

    _mm_storeu_si128((__m128i *)(out8 + 0), res);
    _mm_storeu_si128((__m128i *)(out8 + 4), cmp);
}

/* 8. FP Edge Cases: VUCOMISS/VUCOMISD with NaN, -0.0, +0.0, Inf, VMINSS/VMAXSS, VROUNDSS */
uint64_t kern_fp_edges(float a, float b, double da, double db) {
    uint64_t bits = 0;
    if (a == b) bits |= 1ULL << 0;
    if (a != b) bits |= 1ULL << 1;
    if (a <  b) bits |= 1ULL << 2;
    if (a <= b) bits |= 1ULL << 3;
    if (a >  b) bits |= 1ULL << 4;
    if (a >= b) bits |= 1ULL << 5;
    if (da == db) bits |= 1ULL << 6;
    if (da <  db) bits |= 1ULL << 7;
    if (da >  db) bits |= 1ULL << 8;

    /* Exact x86 vminss / vmaxss / vroundss / vcvttss2si (NaN/overflow -> INT_MIN) */
    __m128 va = _mm_set_ss(a), vb = _mm_set_ss(b);
    float mn = _mm_cvtss_f32(_mm_min_ss(va, vb));
    float mx = _mm_cvtss_f32(_mm_max_ss(va, vb));
    float rf = _mm_cvtss_f32(_mm_round_ss(va, va, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC));
    uint32_t ci_a = (uint32_t)_mm_cvtt_ss2si(va);
    uint32_t ci_b = (uint32_t)_mm_cvt_ss2si(vb);
    uint32_t umn = 0, umx = 0, urf = 0;
    __builtin_memcpy(&umn, &mn, 4);
    __builtin_memcpy(&umx, &mx, 4);
    __builtin_memcpy(&urf, &rf, 4);
    bits ^= ((uint64_t)umn << 16) ^ ((uint64_t)umx << 32) ^ ((uint64_t)urf << 24) ^ ci_a ^ ((uint64_t)ci_b << 32);
    return bits;
}

/* 9. LOCK Atomics (cmpxchg, xadd, xchg, lock add, cmpxchg16b) */
uint64_t kern_atomics(uint64_t *mem, uint64_t expected, uint64_t desired) {
    uint64_t old1 = __sync_val_compare_and_swap(&mem[0], expected, desired);
    uint64_t old2 = __sync_fetch_and_add(&mem[1], 0x12345678ULL);
    uint64_t old3 = __atomic_exchange_n(&mem[2], desired ^ 0x55AAULL, __ATOMIC_SEQ_CST);

    /* Explicit 128-bit lock cmpxchg16b on mem[4..5] (16-byte aligned) */
    uint64_t lo = mem[4], hi = mem[5];
    uint8_t ok = 0;
    __asm__ volatile(
        "lock cmpxchg16b (%[p])\n\t"
        "setz %[ok]\n\t"
        : "+a"(lo), "+d"(hi), [ok]"=q"(ok)
        : "b"(desired), "c"(expected ^ 0x9999ULL), [p]"r"(&mem[4])
        : "memory", "cc");
    return old1 ^ (old2 << 3) ^ (old3 << 7) ^ ((uint64_t)ok << 63) ^ mem[0] ^ mem[1] ^ mem[2] ^ mem[4] ^ mem[5];
}

/* 10. Dense PIC Switch Table + Recursion + Loops + String Ops (rep movsb / rep stosd) */
uint64_t kern_switch_loop(uint64_t seed, uint64_t iters, uint8_t *buf64) {
    /* Fill buffer using rep stosd */
    uint32_t pat = (uint32_t)(seed ^ 0xA5A55A5Au);
    uint8_t *dst = buf64;
    uint64_t cnt = 16;
    __asm__ volatile("cld; rep stosl" : "+D"(dst), "+c"(cnt) : "a"(pat) : "memory");

    /* Copy first 32 bytes to second 32 bytes using rep movsb */
    const uint8_t *src = buf64;
    dst = buf64 + 32;
    cnt = 32;
    __asm__ volatile("cld; rep movsb" : "+S"(src), "+D"(dst), "+c"(cnt) : : "memory");

    /* Regression test for repe cmpsb / repne scasb (8-bit cmp must not clobber DF step!):
     * Mutate byte 3 of second half so bytes 0..2 match and byte 3 differs (libc memcmp/bcmp tail). */
    buf64[35] ^= 0x3cu;
    const uint8_t *c1 = buf64, *c2 = buf64 + 32;
    uint64_t ccnt = 7;
    uint8_t cmps_ne = 0;
    __asm__ volatile("cld; repe cmpsb; setne %[ne]" : "+S"(c1), "+D"(c2), "+c"(ccnt), [ne] "=q"(cmps_ne) : : "cc");
    const uint8_t *sp = buf64 + 32;
    uint64_t scnt = 16;
    uint8_t needle = buf64[35];
    __asm__ volatile("cld; repne scasb" : "+D"(sp), "+c"(scnt) : "a"(needle) : "cc");
    uint64_t str_check = ((uint64_t)cmps_ne << 48) ^ (ccnt << 40) ^ (scnt << 32) ^ (uint64_t)(sp - (buf64 + 32));
    buf64[35] ^= 0x3cu;

    uint64_t acc = seed ^ str_check;
    for (uint64_t i = 0; i < iters; ++i) {
        uint32_t op = (uint32_t)((acc ^ i) % 12u);
        switch (op) {
        case 0:  acc = acc * 3 + 1; break;
        case 1:  acc = (acc >> 1) ^ 0x123456789abcdefULL; break;
        case 2:  acc += buf64[i & 63]; break;
        case 3:  acc ^= (acc << 7); break;
        case 4:  acc -= 0x9e3779b97f4a7c15ULL; break;
        case 5:  acc = (acc << 13) | (acc >> 51); break;
        case 6:  acc = ~acc + i; break;
        case 7:  acc ^= buf64[(i * 7) & 63] * 257ULL; break;
        case 8:  acc += (acc >> 17); break;
        case 9:  acc *= 0xbf58476d1ce4e5b9ULL; break;
        case 10: acc ^= (acc >> 31); break;
        case 11: acc += (i * i) ^ 0x55aa55aaULL; break;
        default: acc ^= 0xffffffffULL; break;
        }
    }
    return acc;
}

/* 11. Software x87 FPU (fld, fmul, faddp, fsqrt, fucomip, fstp) */
uint64_t kern_x87_math(double a, double b) {
    double out = 0.0;
    uint32_t cmp_gt = 0;
    __asm__ volatile(
        "fldl %[a]\n\t"          /* st0 = a */
        "fmul %%st(0), %%st(0)\n\t" /* st0 = a*a */
        "fldl %[b]\n\t"          /* st0 = b, st1 = a*a */
        "fmul %%st(0), %%st(0)\n\t" /* st0 = b*b, st1 = a*a */
        "faddp\n\t"              /* st0 = a*a + b*b */
        "fsqrt\n\t"              /* st0 = hypot(a, b) */
        "fldl %[a]\n\t"          /* st0 = a, st1 = hypot */
        "fucomip %%st(1), %%st(0)\n\t" /* compare a vs hypot, pop a */
        "seta %%al\n\t"
        "movzbl %%al, %[gt]\n\t"
        "fstpl %[out]\n\t"
        : [out] "=m"(out), [gt] "=r"(cmp_gt)
        : [a] "m"(a), [b] "m"(b)
        : "rax", "st", "st(1)", "cc");
    uint64_t bits = 0;
    __builtin_memcpy(&bits, &out, 8);
    return bits ^ ((uint64_t)cmp_gt << 63);
}

/* 12. Direct call + recursion + O(1) indirect function-pointer dispatch */
__attribute__((noinline)) uint64_t kern_helper_mix(uint64_t x, uint64_t y) {
    return ((x * 0x9e3779b97f4a7c15ULL) ^ (y + 0x517cc1b727220a95ULL)) + (x >> 13);
}

__attribute__((noinline)) uint64_t kern_fib_rec(uint64_t n) {
    if (n <= 1) return n;
    return kern_fib_rec(n - 1) + kern_fib_rec(n - 2);
}

uint64_t kern_calls_indirect(uint64_t a, uint64_t b, uint64_t n) {
    typedef uint64_t (*mix_fn_t)(uint64_t, uint64_t);
    volatile mix_fn_t fp = kern_helper_mix; /* forces RIP-rel lea + indirect call! */
    uint64_t r1 = fp(a, b);
    uint64_t r2 = kern_fib_rec(n);
    return r1 ^ (r2 * 1000003ULL);
}

