/* Decoupled ARM64 AOT code bundle format ("DS2AOT01") shared between ds2-recomp and loader_aot.c.
 *
 * Allows shipping a zero-game-code runtime binary (e.g. Android APK) that compiles lifted ARM64
 * machine code directly into a flat W^X-loadable bundle on the user's device.
 *
 * File layout (little-endian):
 *   [0 .. sizeof(Ds2AotBundleHeader)-1]    Ds2AotBundleHeader
 *   [code_file_off .. +code_size]          Flat ARM64 machine code (starts with 256-byte runtime bridge)
 *   [funcs_file_off .. +func_count*16]     Ds2AotFuncEntry[func_count]
 *   [imports_file_off .. +import_count*8]  Ds2AotImportEntry[import_count]
 *
 * Runtime bridge layout at offset 0 of the mapped code image (page-aligned at code_base):
 *   [0x000 .. 0x04F]  uint64_t rt_ptrs[DS2_AOT_RT_COUNT]  (patched by loader before mprotect(RX))
 *   [0x080 .. 0x0CF]  5 x 16-byte direct veneers (ds2_call_dispatch, ds2_tail_dispatch,
 *                     ds2_ret_mismatch, ds2_call_host_import, ds2_helper_call)
 */
#ifndef DS2_AOT_BUNDLE_H
#define DS2_AOT_BUNDLE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DS2_AOT_BUNDLE_MAGIC    "DS2AOT01"
#define DS2_AOT_BUNDLE_VERSION  1u
#define DS2_AOT_LIFTER_VERSION  2u

enum {
    DS2_AOT_RT_CALL_DISPATCH    = 0,
    DS2_AOT_RT_TAIL_DISPATCH    = 1,
    DS2_AOT_RT_RET_MISMATCH     = 2,
    DS2_AOT_RT_CALL_HOST_IMPORT = 3,
    DS2_AOT_RT_HELPER_CALL      = 4,
    DS2_AOT_RT_HELPER_X87       = 5,
    DS2_AOT_RT_HELPER_UDIV128   = 6,
    DS2_AOT_RT_HELPER_SDIV128   = 7,
    DS2_AOT_RT_HELPER_CPUID     = 8,
    DS2_AOT_RT_SENTINEL         = 9,
    DS2_AOT_RT_COUNT            = 10,
};

#define DS2_AOT_BRIDGE_SIZE     0x100u
#define DS2_AOT_VENEER_BASE     0x080u
#define DS2_AOT_VENEER_STRIDE   0x010u

typedef struct {
    char     magic[8];          /* "DS2AOT01" */
    uint32_t version;           /* DS2_AOT_BUNDLE_VERSION */
    uint32_t lifter_version;    /* DS2_AOT_LIFTER_VERSION */
    uint64_t boot_image_size;   /* must match boot.bin image_size */
    uint64_t boot_entry;        /* must match boot.bin entry */
    uint64_t code_file_off;     /* file offset of flat code image (page-aligned) */
    uint64_t code_size;         /* byte size of flat code image (multiple of 4) */
    uint64_t funcs_file_off;    /* file offset of Ds2AotFuncEntry table */
    uint64_t func_count;        /* number of Ds2AotFuncEntry records */
    uint64_t imports_file_off;  /* file offset of Ds2AotImportEntry table */
    uint64_t import_count;      /* number of Ds2AotImportEntry records */
} Ds2AotBundleHeader;

typedef struct {
    uint64_t guest_offset;
    uint32_t code_offset;
    uint32_t reserved;
} Ds2AotFuncEntry;

typedef struct {
    uint32_t import_index;
    uint32_t code_offset;
} Ds2AotImportEntry;

#ifdef __cplusplus
}
#endif

#endif /* DS2_AOT_BUNDLE_H */
