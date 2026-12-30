/* Windows x86-64 Native Oracle Runner: loads the exact flat x86-64 ELF-linked image
 * into RWX memory and invokes every kernel via System V AMD64 ABI. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kernels_symtab.h"
#include "driver_common.h"

static uint8_t *g_exec_img = NULL;

static void *lookup_sym(const char *name) {
    for (size_t i = 0; kKernelSyms[i].name; ++i) {
        if (strcmp(kKernelSyms[i].name, name) == 0) {
            return g_exec_img + kKernelSyms[i].offset;
        }
    }
    fprintf(stderr, "missing symbol %s\n", name);
    exit(1);
}

typedef uint64_t (__attribute__((sysv_abi)) *fn_u64_3_t)(uint64_t, uint64_t, uint64_t);
typedef uint64_t (__attribute__((sysv_abi)) *fn_u64_2_t)(uint64_t, uint64_t);
typedef void     (__attribute__((sysv_abi)) *fn_ptr_3_t)(const void *, const void *, void *);
typedef uint64_t (__attribute__((sysv_abi)) *fn_fp4_t)(float, float, double, double);
typedef uint64_t (__attribute__((sysv_abi)) *fn_d2_t)(double, double);

static uint64_t call_u64_3(const char *name, uint64_t a, uint64_t b, uint64_t c) {
    return ((fn_u64_3_t)lookup_sym(name))(a, b, c);
}
static uint64_t call_u64_2(const char *name, uint64_t a, uint64_t b) {
    return ((fn_u64_2_t)lookup_sym(name))(a, b);
}
static void call_ptr_3(const char *name, const void *p0, const void *p1, void *p2) {
    ((fn_ptr_3_t)lookup_sym(name))(p0, p1, p2);
}
static uint64_t call_fp4(const char *name, float a, float b, double da, double db) {
    if (!strcmp(name, "kern_x87_math")) return ((fn_d2_t)lookup_sym(name))(da, db);
    return ((fn_fp4_t)lookup_sym(name))(a, b, da, db);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: runner_x64 <flat_image.bin>\n"); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen"); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_exec_img = (uint8_t *)VirtualAlloc(NULL, (size_t)sz, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!g_exec_img) { fprintf(stderr, "VirtualAlloc failed\n"); return 1; }
    if (fread(g_exec_img, 1, (size_t)sz, f) != (size_t)sz) { fprintf(stderr, "fread failed\n"); return 1; }
    fclose(f);

    run_all_diff_tests();
    return 0;
}
