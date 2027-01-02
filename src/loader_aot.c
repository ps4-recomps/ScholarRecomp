/* ARM64 AOT Static Recompilation Loader (Android ARM64 / macOS Apple Silicon / iOS / Linux ARM64).
 *
 * Loads the DCPBOOT1 memory image (data segments + relocations), builds the O(1) indirect-branch
 * dispatch table over all statically lifted ARM64 functions plus synthetic VAs for host HLE imports,
 * runs bundled PRX initializers (libc.prx, libSceFios2.prx), and enters eboot.bin via ds2_aot_call. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <unistd.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#include "orbis_pal/compat_macos.h"
#endif
#ifdef DCP_ANDROID_APK
#include <SDL3/SDL_main.h>
#include <android/log.h>
#endif
#if defined(DCP_ANDROID_APK) || defined(DCP_AOT_LAUNCHER)
#include "dcp_launcher.h"
#include "trophies/trophy_runtime.h"
#include "vonline_invaders.h"
#endif

#include "aot_bundle.h"
#include "aot_runtime.h"
#include "dcpgpu.h"
#include "guest_exec.h"
#include "runtime.h"
#include "runtime_log.h"

#ifdef DCP_AOT_DYNAMIC
#include "sentinel_runtime.h"
#include <zlib.h>
static int sentinel_enabled;
static int gold_sign_enabled;
static int duel_sign_enabled;
static int covenants_enabled;

static uint64_t ds2_helper_sentinel(GuestContext *ctx, uint64_t site, uint64_t unused) {
    (void)unused;
    if (site == 0x296420 && sentinel_enabled) sentinel_update((uint8_t *)ctx->gpr[15]);
    if (site == 0x4ac0b0 && sentinel_enabled) return sentinel_skip_spawn(ctx->gpr[7]);
    if (site == 0x4ac040) {
        uint64_t role = 0;
        if (vonline_resolve_role(ctx->gpr[7], gold_sign_enabled, sentinel_enabled,
                                 duel_sign_enabled, covenants_enabled, &role)) {
            ctx->gpr[0] = role;
            return 1;
        }
    }
    return 0;
}

/* Runtime bridge entry points patched into the DS2AOT01 code header before mprotect(RX). */
extern void ds2_call_dispatch(void);
extern void ds2_tail_dispatch(void);
extern void ds2_ret_mismatch(void);
extern void ds2_call_host_import(void);
extern void ds2_helper_call(void);
extern void ds2_helper_x87(GuestContext *ctx, uint64_t encoded, uint64_t mem_addr);
extern void ds2_helper_udiv128(GuestContext *ctx, uint64_t divisor, uint64_t unused);
extern void ds2_helper_sdiv128(GuestContext *ctx, uint64_t divisor, uint64_t unused);
extern void ds2_helper_cpuid(GuestContext *ctx, uint64_t unused0, uint64_t unused1);

static unsigned char *g_aot_code_base;
static size_t         g_aot_code_size;
#else
/* Emitted by ds2-recomp into ds2_dispatch_data.S and ds2_import_thunks.S. */
extern const uint64_t ds2_lifted_func_count;
extern const uint64_t ds2_lifted_func_offsets[];
extern void *const    ds2_lifted_func_ptrs[];

extern const uint64_t ds2_import_thunk_count;
extern const uint64_t ds2_import_thunk_indices[];
extern void *const    ds2_import_thunk_ptrs[];
#endif

/* Synthetic guest offset range for host HLE function imports (outside boot.bin image). */
#define DS2_IMPORT_SYNTH_BASE UINT64_C(0x40000000)

typedef struct { uint64_t address, size, flags; } Segment;
typedef struct { uint64_t target, kind, value, addend; } Reloc;
typedef struct { uint64_t base, size, init, tls_address, tls_memsz, tls_filesz, tls_module; } LinkedModule;

static char (*g_names)[128];
static uint64_t g_import_count;
static unsigned char *g_image;
static uint64_t g_image_size;
static size_t g_page_size;
static LinkedModule g_modules[16];
static uint64_t g_module_count;
static int g_entered_game;
static int g_gpu_enabled;

static void fail(const char *message) {
    fprintf(stderr, "ERROR: %s\n", message);
#ifdef DCP_ANDROID_APK
    __android_log_print(ANDROID_LOG_ERROR, "DS2SotFS", "ERROR: %s", message);
#endif
    runtime_log_flush();
    _exit(1);
}

static uint64_t read64(FILE *f) {
    unsigned char b[8];
    if (fread(b, 1, 8, f) != 8) fail("truncated boot file");
    uint64_t n = 0;
    for (int i = 7; i >= 0; --i) n = (n << 8) | b[i];
    return n;
}

static size_t round_page(size_t size) {
    return (size + g_page_size - 1) & ~(g_page_size - 1);
}

static void *allocate(size_t size) {
    void *low = runtime_low_map(size, PROT_READ | PROT_WRITE);
    if (low) return low;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) fail("mmap failed");
    return p;
}

static void protect_data(void *p, size_t size, unsigned flags) {
    /* AOT backend never executes guest x86-64 bytes; strip PROT_EXEC for W^X / SELinux hygiene. */
    int mode = ((flags & 4) ? PROT_READ : 0) | ((flags & 2) ? PROT_WRITE : 0);
    if (mprotect(p, size, mode)) fail("mprotect failed");
}

static int mapped(const Segment *segments, uint64_t count, uint64_t address, uint64_t bytes) {
    for (uint64_t i = 0; i < count; ++i)
        if (address >= segments[i].address && bytes <= segments[i].size &&
            address - segments[i].address <= segments[i].size - bytes)
            return 1;
    return 0;
}

static void aot_unresolved_import(GuestContext *ctx, uint64_t id) {
    if (id >= g_import_count) fail("bad import trap index");
    printf("STOP: first unsupported PS4 import: %s (index %" PRIu64 ")\n", g_names[id], id);
    printf("API: %s\n", runtime_import_name(g_names[id]));
    if (ctx && ctx->gpr[4] >= ctx->guest_stack_base &&
        ctx->gpr[4] + 8 <= ctx->guest_stack_base + ctx->guest_stack_size) {
        uint64_t ret_va = 0;
        memcpy(&ret_va, (const void *)(uintptr_t)ctx->gpr[4], 8);
        uint64_t caller = ret_va - (uintptr_t)g_image;
        printf("Caller return offset: 0x%" PRIx64 "; first argument (RDI): 0x%" PRIx64 "\n",
               caller, ctx->gpr[7]);
        for (uint64_t m = 0; m < g_module_count; ++m)
            if (caller >= g_modules[m].base && caller - g_modules[m].base < g_modules[m].size)
                printf("Caller in linked module %" PRIu64 ": +0x%" PRIx64 "\n",
                       m, caller - g_modules[m].base);
    }
    runtime_report();
    puts(g_entered_game ? "AOT guest entry executed; game initialization is incomplete."
                        : "AOT linked module initialization is incomplete; game entry has not run.");
    runtime_log_flush();
    _exit(20);
}

static void fault_handler(int sig, siginfo_t *info, void *context) {
#ifdef __APPLE__
    /* macOS Mach VM raises SIGBUS (as well as SIGSEGV) on PROT_NONE / PROT_READ page faults. */
    if (g_gpu_enabled && (sig == SIGSEGV || sig == SIGBUS) && dcpgpu_handle_fault(context, info->si_addr)) return;
#else
    if (g_gpu_enabled && sig == SIGSEGV && dcpgpu_handle_fault(context, info->si_addr)) return;
#endif
    if ((sig == SIGSEGV || sig == SIGBUS) && runtime_fault_recover) {
        sigjmp_buf *recover = runtime_fault_recover;
        runtime_fault_recover = NULL;
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        siglongjmp(*recover, 1);
    }

    ucontext_t *uc = (ucontext_t *)context;
    char buf[1024];
#if defined(__aarch64__) && (defined(__linux__) || defined(__APPLE__))
#ifdef __APPLE__
    uintptr_t pc = orbis_uc_get_pc(context);
    uintptr_t lr = orbis_uc_get_lr(context);
    uintptr_t sp = orbis_uc_get_sp(context);
    const uint64_t *xregs = orbis_uc_get_xregs(context);
    uint64_t r0 = xregs ? xregs[0] : 0, r1 = xregs ? xregs[1] : 0, r2 = xregs ? xregs[2] : 0, r3 = xregs ? xregs[3] : 0;
    uint64_t r4 = xregs ? xregs[4] : 0, r5 = xregs ? xregs[5] : 0, r6 = xregs ? xregs[6] : 0, r7 = xregs ? xregs[7] : 0;
    uint64_t r26 = xregs ? xregs[26] : 0, r27 = xregs ? xregs[27] : 0, r28 = xregs ? xregs[28] : 0;
#else
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
    uintptr_t lr = (uintptr_t)uc->uc_mcontext.regs[30];
    uintptr_t sp = (uintptr_t)uc->uc_mcontext.sp;
    uint64_t r0 = (uint64_t)uc->uc_mcontext.regs[0], r1 = (uint64_t)uc->uc_mcontext.regs[1];
    uint64_t r2 = (uint64_t)uc->uc_mcontext.regs[2], r3 = (uint64_t)uc->uc_mcontext.regs[3];
    uint64_t r4 = (uint64_t)uc->uc_mcontext.regs[4], r5 = (uint64_t)uc->uc_mcontext.regs[5];
    uint64_t r6 = (uint64_t)uc->uc_mcontext.regs[6], r7 = (uint64_t)uc->uc_mcontext.regs[7];
    uint64_t r26 = (uint64_t)uc->uc_mcontext.regs[26], r27 = (uint64_t)uc->uc_mcontext.regs[27];
    uint64_t r28 = (uint64_t)uc->uc_mcontext.regs[28];
#endif
    (void)uc;
    Dl_info where;
    const char *sym = (dladdr((void *)pc, &where) && where.dli_sname) ? where.dli_sname : "?";
    uintptr_t sym_off = (dladdr((void *)pc, &where) && where.dli_saddr)
                            ? (pc - (uintptr_t)where.dli_saddr) : 0;
#ifdef DCP_AOT_DYNAMIC
    if (g_aot_code_base && pc >= (uintptr_t)g_aot_code_base &&
        pc < (uintptr_t)g_aot_code_base + g_aot_code_size) {
        sym = "game_aot.bin";
        sym_off = pc - (uintptr_t)g_aot_code_base;
    }
#endif
    int n = snprintf(buf, sizeof(buf),
                     "AOT Fault (signal %d, si_code=%d) addr=%p pc=%p (%s+0x%" PRIxPTR ") lr=%p sp=%p\n"
                     "  x0(rax)=%016" PRIx64 " x1(rcx)=%016" PRIx64 " x2(rdx)=%016" PRIx64 " x3(rbx)=%016" PRIx64 "\n"
                     "  x4(rsp)=%016" PRIx64 " x5(rbp)=%016" PRIx64 " x6(rsi)=%016" PRIx64 " x7(rdi)=%016" PRIx64 "\n"
                     "  x26(img)=%016" PRIx64 " x27(tls)=%016" PRIx64 " x28(ctx)=%016" PRIx64 "\n",
                     sig, info->si_code, info->si_addr, (void *)pc, sym, sym_off, (void *)lr, (void *)sp,
                     r0, r1, r2, r3, r4, r5, r6, r7, r26, r27, r28);
#else
    (void)uc;
    int n = snprintf(buf, sizeof(buf), "AOT Fault (signal %d) addr=%p\n", sig, info->si_addr);
#endif
    if (n > 0) {
        ssize_t w = write(2, buf, (size_t)n);
        (void)w;
    }
    runtime_log_flush();
    _exit(128 + sig);
}

static void watchdog_handler(int sig, siginfo_t *info, void *context) {
    (void)sig;
    (void)info;
    (void)context;
    const char msg[] = "Runtime: --timeout reached, ending cleanly\n";
    ssize_t w = write(2, msg, sizeof(msg) - 1);
    (void)w;
    runtime_thread_dump();
    runtime_report();
    runtime_log_flush();
    _exit(0);
}

/* param.sfo lookup: string or integer value of key, 0 when absent. */
static int sfo_value(const char *path, const char *key, char *text, size_t text_size, uint32_t *number) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char data[65536];
    size_t n = fread(data, 1, sizeof(data), f);
    fclose(f);
    if (n < 20 || memcmp(data, "\0PSF", 4)) return 0;
    uint32_t keys, values, count;
    memcpy(&keys, data + 8, 4);
    memcpy(&values, data + 12, 4);
    memcpy(&count, data + 16, 4);
    for (uint32_t i = 0; i < count && 20 + i * 16 + 16 <= n; ++i) {
        const unsigned char *e = data + 20 + i * 16;
        uint16_t key_offset, format;
        uint32_t length, offset;
        memcpy(&key_offset, e, 2);
        memcpy(&format, e + 2, 2);
        memcpy(&length, e + 4, 4);
        memcpy(&offset, e + 12, 4);
        if (keys + key_offset >= n || values + offset + length > n || strcmp((const char *)data + keys + key_offset, key))
            continue;
        if (format == 0x0404 && number && length >= 4) {
            memcpy(number, data + values + offset, 4);
            return 1;
        }
        if (text && text_size) {
            size_t copy = length < text_size - 1 ? length : text_size - 1;
            memcpy(text, data + values + offset, copy);
            text[copy] = 0;
        }
        return 1;
    }
    return 0;
}

#ifdef __APPLE__
typedef struct {
    int native_libc;
    uint64_t main_tls[4];
    uint64_t procparam;
    uint64_t entry;
} GuestMainArgs;

static void *guest_main_thread(void *arg) {
    GuestMainArgs *a = (GuestMainArgs *)arg;
    pthread_setname_np("dcp:guest_main");
    enum { MAIN_STACK = 8 * 1024 * 1024 };
    void *main_stack = runtime_stack_acquire(MAIN_STACK);
    if (!main_stack) fail("cannot allocate guest main stack");
    ds2_aot_set_thread_stack(main_stack, MAIN_STACK);

    if (a->native_libc) {
        for (uint64_t m = 0; m < g_module_count; ++m) {
            if (g_modules[m].tls_module)
                runtime_set_module_tls(g_modules[m].tls_module, g_image + g_modules[m].tls_address,
                                       g_modules[m].tls_filesz, g_modules[m].tls_memsz);
        }
        runtime_set_main_tls(g_image + a->main_tls[0], a->main_tls[1], a->main_tls[2], a->main_tls[3]);
        runtime_thread_attach_main();
        runtime_orbis_fpu();
        runtime_set_procparam(g_image + a->procparam);

        for (uint64_t m = 0; m < g_module_count; ++m) {
            printf("AOT: starting linked module %" PRIu64 " at guest offset 0x%" PRIx64 "\n",
                   m, g_modules[m].init);
            int result = (int)ds2_aot_call((uintptr_t)(g_image + g_modules[m].init), 0, 0, 0, 0);
            printf("AOT: module %" PRIu64 " initializer returned %d\n", m, result);
            if (result) fail("module initializer failed");
        }
    }

    printf("AOT: entering lifted eboot.bin at guest offset 0x%" PRIx64 "\n", a->entry);
    g_entered_game = 1;
    struct { uint64_t argc; const char *argv[2]; } params = {1, {"/app0/eboot.bin", NULL}};
    ds2_aot_call((uintptr_t)(g_image + a->entry), (uint64_t)(uintptr_t)&params, 0, 0, 0);
    fail("entry unexpectedly returned");
    return NULL;
}
#endif

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    runtime_memory_reserve();

    int cpu_only = 0, strict_imports = 0, check_imports = 0, force_launcher = 0, skip_launcher = 0;
    unsigned timeout_seconds = 0;
    const char *boot = NULL, *aot_bundle = NULL, *image_dir = NULL, *content_profile = NULL, *app0 = NULL, *user_dir = NULL, *logs_dir = NULL, *log_file = NULL;

#ifdef DCP_ANDROID_APK
    static char apk_boot[4096], apk_aot[4096], apk_content[4096], apk_app0[4096], apk_user[4096], apk_logs[4096];
    static char apk_driver[4096], apk_driver_dir[4096], apk_env[4096];
    if (argc >= 2 && argv[1] && argv[1][0] == '/') {
        struct stat st;
        if (stat(argv[1], &st) == 0 && S_ISDIR(st.st_mode)) {
            const char *base = argv[1];
            /* Optional <files>/env.txt with KEY=VALUE lines for runtime diagnostics/overrides. */
            snprintf(apk_env, sizeof(apk_env), "%s/env.txt", base);
            FILE *ef = fopen(apk_env, "r");
            if (ef) {
                char line[1024];
                while (fgets(line, sizeof(line), ef)) {
                    size_t len = strlen(line);
                    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
                    if (len == 0 || line[0] == '#') continue;
                    char *eq = strchr(line, '=');
                    if (eq && eq != line) {
                        *eq = '\0';
                        setenv(line, eq + 1, 1);
                    }
                }
                fclose(ef);
            }
            snprintf(apk_boot, sizeof(apk_boot), "%s/boot.bin", base);
            snprintf(apk_aot, sizeof(apk_aot), "%s/game_aot.bin", base);
            snprintf(apk_content, sizeof(apk_content), "%s/content.bin", base);
            snprintf(apk_app0, sizeof(apk_app0), "%s/app0", base);
            snprintf(apk_user, sizeof(apk_user), "%s/user", base);
            snprintf(apk_logs, sizeof(apk_logs), "%s/logs", base);
            mkdir(apk_user, 0775);
            mkdir(apk_logs, 0775);
            image_dir = base;
            boot = apk_boot;
            const char *env_aot = getenv("DCP_AOT_BUNDLE");
            aot_bundle = (env_aot && *env_aot) ? env_aot : apk_aot;
            if (access(apk_content, R_OK) == 0) content_profile = apk_content;
            app0 = apk_app0;
            user_dir = apk_user;
            logs_dir = apk_logs;
            const char *fl = getenv("DCP_FORCE_LAUNCHER");
            if (fl && fl[0] == '1') force_launcher = 1;
            /* Optional custom Mesa Turnip driver dropped into <files>/driver/vulkan.adreno.so */
            snprintf(apk_driver, sizeof(apk_driver), "%s/driver/vulkan.adreno.so", base);
            if (!getenv("DCP_VULKAN_DRIVER") && access(apk_driver, R_OK) == 0) {
                snprintf(apk_driver_dir, sizeof(apk_driver_dir), "%s/driver", base);
                setenv("DCP_VULKAN_DRIVER_DIR", apk_driver_dir, 0);
                setenv("DCP_VULKAN_DRIVER", "vulkan.adreno.so", 0);
            }
            __android_log_print(ANDROID_LOG_INFO, "DS2SotFS",
                                "APK base=%s boot=%s app0=%s user=%s", base, boot, app0, user_dir);
        }
    }
#endif

    {
        extern uint64_t runtime_disabled_optimizations;
        const char *off = getenv("DCP_DISABLE_OPTIMIZATIONS");
        runtime_disabled_optimizations = (off && *off) ? strtoull(off, NULL, 0) : 0ULL;
        printf("Video core optimizations disabled: %#llx%s\n",
               (unsigned long long)runtime_disabled_optimizations,
               (off && *off) ? " (DCP_DISABLE_OPTIMIZATIONS)" : " (default)");
    }

    int first_option = 1;
    if (!boot && argc > 1 && strncmp(argv[1], "--", 2)) {
        boot = argv[1];
        first_option = 2;
    } else if (boot) {
        first_option = 2;
    }
    const char *install_source = NULL, *prepare_app0 = NULL, *prepare_out = NULL;
    for (int i = first_option; i < argc; ++i) {
        if (!strcmp(argv[i], "--cpu-only")) cpu_only = 1;
        else if (!strcmp(argv[i], "--strict-imports")) strict_imports = 1;
        else if (!strcmp(argv[i], "--check-imports")) check_imports = 1;
        else if (!strcmp(argv[i], "--launcher")) force_launcher = 1;
        else if (!strcmp(argv[i], "--no-launcher") || !strcmp(argv[i], "--dcp-skip-launcher")) skip_launcher = 1;
        else if (!strcmp(argv[i], "--aot") && i + 1 < argc) aot_bundle = argv[++i];
        else if (!strcmp(argv[i], "--content-profile") && i + 1 < argc) content_profile = argv[++i];
        else if (!strcmp(argv[i], "--app0") && i + 1 < argc) app0 = argv[++i];
        else if (!strcmp(argv[i], "--user") && i + 1 < argc) user_dir = argv[++i];
        else if (!strcmp(argv[i], "--logs") && i + 1 < argc) logs_dir = argv[++i];
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) log_file = argv[++i];
        else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) timeout_seconds = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--install") && i + 1 < argc) install_source = argv[++i];
        else if (!strcmp(argv[i], "--prepare-image") && i + 2 < argc) { prepare_app0 = argv[++i]; prepare_out = argv[++i]; }
        else if (!strncmp(argv[i], "-psn_", 5)) { /* macOS LaunchServices process serial number */ }
        else {
            fprintf(stderr, "Unknown option: %s\nUsage: %s [boot.bin] [--cpu-only] [--strict-imports] [--check-imports] [--launcher] [--no-launcher] [--aot file] [--content-profile file] [--app0 dir] [--user dir] [--logs dir] [--log file] [--timeout sec] [--install path] [--prepare-image app0 out]\n",
                    argv[i], argv[0]);
            return 1;
        }
    }
#if defined(DCP_AOT_LAUNCHER) && !defined(DCP_ANDROID_APK)
    if (prepare_app0 && prepare_out) {
        char err[512] = "";
        if (dcp_build_boot_image(prepare_app0, prepare_out, err, sizeof(err)) != 0) {
            fprintf(stderr, "ERROR: %s\n", err[0] ? err : "failed to build boot image");
            return 1;
        }
        return 0;
    }
    static DcpPaths resolved;
    static char desktop_aot[4096];
    {
        DcpPathRequest req = {boot, content_profile, app0, user_dir, logs_dir};
        if (dcp_resolve_paths(&req, &resolved)) {
            if (!boot) boot = resolved.boot;
            if (!image_dir) image_dir = resolved.image_dir;
            if (!content_profile && access(resolved.content_profile, R_OK) == 0)
                content_profile = resolved.content_profile;
            if (!app0) app0 = resolved.app0;
            if (!user_dir) user_dir = resolved.user_dir;
            if (!logs_dir) logs_dir = resolved.logs_dir;
            if (!aot_bundle) {
                const char *env_aot = getenv("DCP_AOT_BUNDLE");
                if (env_aot && *env_aot) {
                    aot_bundle = env_aot;
                } else {
                    snprintf(desktop_aot, sizeof(desktop_aot), "%s/game_aot.bin", image_dir);
                    aot_bundle = desktop_aot;
                }
            }
        }
    }
    if (install_source) {
        return dcp_install_game(install_source, app0 ? app0 : "", image_dir ? image_dir : "");
    }
#else
    (void)install_source;
    (void)prepare_app0;
    (void)prepare_out;
#endif
    if (!boot) fail("boot.bin path required");

    if (logs_dir || log_file) {
        char log_path[4200];
        if (runtime_log_start(logs_dir ? logs_dir : ".", log_file, log_path, sizeof(log_path))) {
            printf("[aot] log %s\n", log_path);
            atexit(runtime_log_flush);
        }
    }

#if defined(DCP_AOT_DYNAMIC) && (defined(DCP_ANDROID_APK) || defined(DCP_AOT_LAUNCHER))
    if (!cpu_only && !check_imports && image_dir) {
        char settings_path[4096];
        snprintf(settings_path, sizeof(settings_path), "%s/ds2.ini", user_dir ? user_dir : ".");
        DcpLauncherConfig lcfg;
        memset(&lcfg, 0, sizeof(lcfg));
        lcfg.app0 = app0;
        lcfg.image_dir = image_dir;
        lcfg.user_dir = user_dir;
        lcfg.settings_file = settings_path;
        lcfg.logs_dir = logs_dir;
        lcfg.skip_once = skip_launcher;
        lcfg.force_show = force_launcher;
#ifndef DCP_ANDROID_APK
        lcfg.check_graphics = dcp_check_vulkan;
#endif
        if (dcp_launcher_run(&lcfg) != DCP_LAUNCHER_PLAY) {
            runtime_log_flush();
            _exit(0);
        }
        /* Re-check content.bin in case the launcher just built the boot image on-device. */
#ifdef DCP_ANDROID_APK
        if (!content_profile && access(apk_content, R_OK) == 0) {
            content_profile = apk_content;
        }
#else
        if (!content_profile && access(resolved.content_profile, R_OK) == 0) {
            content_profile = resolved.content_profile;
        }
#endif
    }
#else
    (void)image_dir;
    (void)force_launcher;
    (void)skip_launcher;
#endif

    if (content_profile) {
        FILE *profile = fopen(content_profile, "rb");
        unsigned char data[28];
        if (!profile) fail("cannot open content profile");
        if (fread(data, 1, sizeof(data), profile) != sizeof(data) || fgetc(profile) != EOF || memcmp(data, "DCPCONT1", 8))
            fail("invalid content profile");
        fclose(profile);
        uint32_t values[5];
        for (unsigned i = 0; i < 5; ++i) {
            unsigned char *p = data + 8 + i * 4;
            values[i] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        }
        runtime_content_configure(values);
    }

    if (app0) {
        runtime_file_configure(app0, user_dir ? user_dir : ".");
        runtime_content_addons(app0);
        char sfo[4096], id[16] = "";
        snprintf(sfo, sizeof(sfo), "%s/sce_sys/param.sfo", app0);
        if (sfo_value(sfo, "INSTALL_DIR_SAVEDATA", id, sizeof(id), NULL) ||
            sfo_value(sfo, "TITLE_ID", id, sizeof(id), NULL))
            runtime_savedata_configure(id);
    }

    dcpgpu_register_kernel();

    g_page_size = (size_t)sysconf(_SC_PAGESIZE);
    struct sigaction sa = {0};
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    if (timeout_seconds) {
        struct sigaction alrm = {0};
        alrm.sa_sigaction = watchdog_handler;
        alrm.sa_flags = SA_SIGINFO;
        sigemptyset(&alrm.sa_mask);
        sigaction(SIGALRM, &alrm, NULL);
        alarm(timeout_seconds);
    }

    FILE *f = fopen(boot, "rb");
    if (!f) fail("cannot open boot.bin");
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "DCPBOOT1", 8)) fail("bad boot file signature");
    uint64_t size = read64(f), entry = read64(f), ns = read64(f), nr = read64(f);
    g_import_count = read64(f);
    uint64_t capabilities = read64(f);
    if (capabilities & ~UINT64_C(1)) fail("unknown runtime capabilities");
    runtime_start(strict_imports ? 0 : capabilities);
    if (!size || size > 512 * 1024 * 1024 || entry >= size || !ns || ns > 64 || nr > 1000000 || g_import_count > 100000)
        fail("boot file limits exceeded");

    int native_libc = !strict_imports && (capabilities & 1);
    uint64_t main_tls[4] = {0};
    uint64_t procparam = read64(f);
    for (int i = 0; i < 4; ++i) main_tls[i] = read64(f);
    g_module_count = read64(f);
    if (!g_module_count || g_module_count > sizeof(g_modules) / sizeof(*g_modules)) fail("invalid module count");
    for (uint64_t m = 0; m < g_module_count; ++m) {
        LinkedModule *x = &g_modules[m];
        x->base = read64(f); x->size = read64(f); x->init = read64(f);
        x->tls_address = read64(f); x->tls_memsz = read64(f);
        x->tls_filesz = read64(f); x->tls_module = read64(f);
    }
    uint64_t nb = read64(f);
    uint64_t *bindings = calloc(g_import_count ? g_import_count : 1, sizeof(*bindings));
    uint64_t *binding_kinds = calloc(g_import_count ? g_import_count : 1, sizeof(*binding_kinds));
    if (!bindings || !binding_kinds) fail("allocation failed");
    for (uint64_t i = 0; i < nb; ++i) {
        uint64_t index = read64(f), address = read64(f), kind = read64(f);
        if (index >= g_import_count || (kind != 1 && kind != 2) || bindings[index]) fail("invalid native binding");
        bindings[index] = address;
        binding_kinds[index] = kind;
    }

    Segment *segments = calloc(ns, sizeof(*segments));
    Reloc *relocs = calloc(nr ? nr : 1, sizeof(*relocs));
    g_names = calloc(g_import_count ? g_import_count : 1, sizeof(*g_names));
    if (!segments || !relocs || !g_names) fail("allocation failed");
    for (uint64_t i = 0; i < ns; ++i) {
        segments[i].address = read64(f);
        segments[i].size = read64(f);
        segments[i].flags = read64(f);
        if (segments[i].address > size || segments[i].size > size - segments[i].address ||
            segments[i].address % g_page_size || segments[i].flags > 7)
            fail("bad segment");
    }
    if (fread(g_names, 128, g_import_count, f) != g_import_count) fail("truncated import names");
    for (uint64_t i = 0; i < g_import_count; ++i)
        if (!memchr(g_names[i], 0, 128)) fail("unterminated import name");
    for (uint64_t i = 0; i < nr; ++i) {
        relocs[i].target = read64(f);
        relocs[i].kind = read64(f);
        relocs[i].value = read64(f);
        relocs[i].addend = read64(f);
        if (!mapped(segments, ns, relocs[i].target, 8) || relocs[i].kind > 2 ||
            (relocs[i].kind && relocs[i].value >= g_import_count) ||
            (relocs[i].kind != 2 && relocs[i].addend) || relocs[i].addend >= g_page_size)
            fail("bad relocation");
    }

    g_image_size = size;
    g_image = allocate(round_page(size));
    if (fread(g_image, 1, size, f) != size || fgetc(f) != EOF) fail("incorrect memory image size");
    fclose(f);

    if (!cpu_only && !dcpgpu_available()) {
        puts("GPU: headless build; running CPU-side only");
    } else if (!cpu_only) {
        char title[128] = "Dark Souls II: Scholar of the First Sin", serial[16] = "CUSA01589", sfo[4096];
        char settings_file[4096];
        uint32_t attributes = 0;
        snprintf(sfo, sizeof(sfo), "%s/sce_sys/param.sfo", app0 ? app0 : ".");
        sfo_value(sfo, "TITLE", title, sizeof(title), NULL);
        sfo_value(sfo, "TITLE_ID", serial, sizeof(serial), NULL);
        sfo_value(sfo, "ATTRIBUTE", NULL, 0, &attributes);
        snprintf(settings_file, sizeof(settings_file), "%s/ds2.ini", user_dir ? user_dir : ".");
#if defined(DCP_ANDROID_APK) || defined(DCP_AOT_LAUNCHER)
        trophy_runtime_configure(app0, user_dir ? user_dir : "user");
        runtime_vonline_configure(dcp_virtual_online(settings_file), user_dir ? user_dir : ".");
        runtime_vonline_patch_image(g_image, size);
        if (runtime_vonline_enabled()) {
            invader_configure(app0, dcp_invader_chance(settings_file));
#ifdef DCP_AOT_DYNAMIC
            int chance = 0, gold = 50;
            int mode = dcp_sentinel_mode(settings_file, &chance);
            int signs = dcp_sign_mode(settings_file, &gold);
            int duels = dcp_duel_sign_mode(settings_file);
            int covenants = dcp_covenant_mode(settings_file);
            if ((mode || signs || duels || covenants) && size == 40650812 && entry == 0x5dc2a0 &&
                crc32(0, g_image + 0x4ac040, 11) == 0xccdf2c72 &&
                crc32(0, g_image + 0x4ac0b0, 8) == 0xf7ba9982 &&
                crc32(0, g_image + 0x296420, 14) == 0xe4c45216) {
                if (mode && invader_prepare_sentinel(mode, chance)) {
                    sentinel_enabled = 1;
                    printf("Sentinels: %s, %d%%\n", mode == 2 ? "Way of Blue" : "Always", chance);
                }
                if (covenants && invader_prepare_covenants(app0)) {
                    covenants_enabled = 1;
                }
                if ((signs || duels) && invader_prepare_signs(app0, signs, gold, duels)) {
                    if (signs) gold_sign_enabled = 1;
                    if (duels) duel_sign_enabled = 1;
                }
            }
#endif
        }
#endif
        uint64_t sdk = 0;
        if (procparam) memcpy(&sdk, g_image + procparam + 16, 8);
        DcpGpuConfig gpu = {title, serial, user_dir ? user_dir : ".", settings_file,
                            (uint32_t)sdk, attributes, 1280, 720};
        g_gpu_enabled = 1;
        if (dcpgpu_init(&gpu)) fail("GPU initialization failed");
        printf("GPU: Vulkan presenter ready; SDK 0x%08x, %u HLE symbols\n",
               (unsigned)sdk, dcpgpu_symbol_count());
    }

    /* Populate host HLE import table for all function imports. */
    void **import_table = calloc(g_import_count + 1, sizeof(void *));
    unsigned char *data_traps = allocate((g_import_count + 1) * g_page_size);
    protect_data(data_traps, (g_import_count + 1) * g_page_size, 0);
    if (!import_table) fail("allocation failed");

    for (uint64_t i = 0; i < g_import_count; ++i) {
        if (native_libc && bindings[i]) continue;
        uintptr_t resolved = runtime_resolve(g_names[i], 0);
        if (resolved) import_table[i] = (void *)resolved;
    }

    /* Apply relocations (host function imports receive synthetic guest VAs in the O(1) dispatch table). */
    for (uint64_t i = 0; i < nr; ++i) {
        uintptr_t value = 0;
        if (relocs[i].kind == 0) {
            value = (uintptr_t)g_image + relocs[i].value;
        } else if (relocs[i].kind == 1) {
            uint64_t idx = relocs[i].value;
            uintptr_t resolved = runtime_resolve(g_names[idx], 0);
            if (resolved) {
                import_table[idx] = (void *)resolved;
                value = (uintptr_t)g_image + DS2_IMPORT_SYNTH_BASE + idx * 16ULL;
            } else if (native_libc && bindings[idx]) {
                value = (uintptr_t)g_image + bindings[idx] + relocs[i].addend;
            } else {
                value = (uintptr_t)g_image + DS2_IMPORT_SYNTH_BASE + idx * 16ULL;
            }
        } else {
            uint64_t idx = relocs[i].value;
            uintptr_t resolved = runtime_resolve(g_names[idx], 1);
            if (resolved) {
                value = resolved + relocs[i].addend;
            } else if (native_libc && bindings[idx]) {
                value = (uintptr_t)g_image + bindings[idx] + relocs[i].addend;
            } else {
                value = (uintptr_t)(data_traps + g_page_size * idx + relocs[i].addend);
            }
        }
        memcpy(g_image + relocs[i].target, &value, 8);
    }

    if (check_imports) {
        unsigned char *checked = calloc(g_import_count ? g_import_count : 1, 1);
        uint64_t missing = 0;
        for (uint64_t i = 0; i < nr; ++i) {
            uint64_t index = relocs[i].value;
            if (!relocs[i].kind || checked[index]) continue;
            checked[index] = 1;
            if (runtime_resolve(g_names[index], relocs[i].kind == 2) || (native_libc && bindings[index])) continue;
            printf("MISSING: %s (%s)\n", g_names[index], runtime_import_name(g_names[index]));
            ++missing;
        }
        printf("Imports: %" PRIu64 " missing\n", missing);
        runtime_log_flush();
        _exit(missing ? 1 : 0);
    }

    /* Build O(1) indirect-branch dispatch table: all lifted functions + all host import thunks. */
    size_t total_dispatch = 0;
    uint64_t lifted_func_count = 0, import_thunk_count = 0;
    uint64_t *disp_offs = NULL;
    void **disp_fns = NULL;
#ifdef DCP_AOT_DYNAMIC
    {
        if (!aot_bundle) fail("AOT bundle path required (--aot <game_aot.bin>)");
        int afd = open(aot_bundle, O_RDONLY);
        if (afd < 0) fail("cannot open game_aot.bin");
        struct stat ast;
        if (fstat(afd, &ast) != 0 || (size_t)ast.st_size < sizeof(Ds2AotBundleHeader))
            fail("truncated game_aot.bin");
        Ds2AotBundleHeader hdr;
        if (pread(afd, &hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr))
            fail("failed to read game_aot.bin header");
        if (memcmp(hdr.magic, DS2_AOT_BUNDLE_MAGIC, 8) != 0 ||
            hdr.version != DS2_AOT_BUNDLE_VERSION ||
            hdr.lifter_version != DS2_AOT_LIFTER_VERSION)
            fail("incompatible game_aot.bin version; rebuild required");
        if (hdr.boot_image_size != size || hdr.boot_entry != entry)
            fail("game_aot.bin does not match boot.bin; rebuild required");
        if (hdr.code_size < DS2_AOT_BRIDGE_SIZE || (hdr.code_size & 3u) != 0 ||
            hdr.code_file_off + hdr.code_size > (uint64_t)ast.st_size)
            fail("corrupt game_aot.bin code section");

        size_t code_map_sz = round_page((size_t)hdr.code_size);
        unsigned char *code_mem = (unsigned char *)mmap(
            NULL, code_map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (code_mem == MAP_FAILED) fail("mmap failed for AOT code image");

        size_t remain = (size_t)hdr.code_size;
        size_t done = 0;
        while (done < remain) {
            ssize_t r = pread(afd, code_mem + done, remain - done, (off_t)(hdr.code_file_off + done));
            if (r <= 0) fail("pread failed for AOT code image");
            done += (size_t)r;
        }

        /* Patch the host runtime bridge pointers at offset 0 before flipping page to RX (W^X). */
        uint64_t rt_ptrs[DS2_AOT_RT_COUNT] = {
            (uint64_t)(uintptr_t)&ds2_call_dispatch,
            (uint64_t)(uintptr_t)&ds2_tail_dispatch,
            (uint64_t)(uintptr_t)&ds2_ret_mismatch,
            (uint64_t)(uintptr_t)&ds2_call_host_import,
            (uint64_t)(uintptr_t)&ds2_helper_call,
            (uint64_t)(uintptr_t)&ds2_helper_x87,
            (uint64_t)(uintptr_t)&ds2_helper_udiv128,
            (uint64_t)(uintptr_t)&ds2_helper_sdiv128,
            (uint64_t)(uintptr_t)&ds2_helper_cpuid,
            (uint64_t)(uintptr_t)&ds2_helper_sentinel,
        };
        memcpy(code_mem, rt_ptrs, sizeof(rt_ptrs));
#ifdef __APPLE__
        sys_icache_invalidate(code_mem, (size_t)hdr.code_size);
        if (mprotect(code_mem, code_map_sz, PROT_READ | PROT_EXEC) != 0) {
            /* Hardened Runtime fallback: allocate a MAP_JIT W^X region and copy into it. */
            unsigned char *jit_mem = (unsigned char *)mmap(
                NULL, code_map_sz, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
            if (jit_mem == MAP_FAILED) fail("mprotect/MAP_JIT failed for AOT code image");
            pthread_jit_write_protect_np(0);
            memcpy(jit_mem, code_mem, (size_t)hdr.code_size);
            pthread_jit_write_protect_np(1);
            sys_icache_invalidate(jit_mem, (size_t)hdr.code_size);
            munmap(code_mem, code_map_sz);
            code_mem = jit_mem;
        }
#else
        __builtin___clear_cache((char *)code_mem, (char *)code_mem + hdr.code_size);
        if (mprotect(code_mem, code_map_sz, PROT_READ | PROT_EXEC) != 0)
            fail("mprotect(PROT_READ|PROT_EXEC) failed for AOT code image");
#endif

        g_aot_code_base = code_mem;
        g_aot_code_size = (size_t)hdr.code_size;

        lifted_func_count = hdr.func_count;
        import_thunk_count = hdr.import_count;
        total_dispatch = (size_t)lifted_func_count + (size_t)import_thunk_count;
        disp_offs = malloc(total_dispatch * sizeof(uint64_t));
        disp_fns = malloc(total_dispatch * sizeof(void *));
        Ds2AotFuncEntry *fents = malloc((size_t)lifted_func_count * sizeof(Ds2AotFuncEntry));
        Ds2AotImportEntry *ients = malloc((size_t)(import_thunk_count ? import_thunk_count : 1) * sizeof(Ds2AotImportEntry));
        if (!disp_offs || !disp_fns || !fents || !ients) fail("out of memory loading AOT tables");

        size_t fbytes = (size_t)lifted_func_count * sizeof(Ds2AotFuncEntry);
        size_t ibytes = (size_t)import_thunk_count * sizeof(Ds2AotImportEntry);
        if (pread(afd, fents, fbytes, (off_t)hdr.funcs_file_off) != (ssize_t)fbytes ||
            (ibytes > 0 && pread(afd, ients, ibytes, (off_t)hdr.imports_file_off) != (ssize_t)ibytes))
            fail("failed to read AOT dispatch tables");
        close(afd);

        for (size_t i = 0; i < (size_t)lifted_func_count; ++i) {
            disp_offs[i] = fents[i].guest_offset;
            disp_fns[i] = (void *)(code_mem + fents[i].code_offset);
        }
        for (size_t i = 0; i < (size_t)import_thunk_count; ++i) {
            size_t dst = (size_t)lifted_func_count + i;
            disp_offs[dst] = DS2_IMPORT_SYNTH_BASE + (uint64_t)ients[i].import_index * 16ULL;
            disp_fns[dst] = (void *)(code_mem + ients[i].code_offset);
        }
        free(fents);
        free(ients);
        printf("AOT: loaded %s (%.2f MiB RX at %p)\n",
               aot_bundle, (double)hdr.code_size / (1024.0 * 1024.0), (void *)code_mem);
    }
#else
    (void)aot_bundle;
    lifted_func_count = ds2_lifted_func_count;
    import_thunk_count = ds2_import_thunk_count;
    total_dispatch = (size_t)lifted_func_count + (size_t)import_thunk_count;
    disp_offs = malloc(total_dispatch * sizeof(uint64_t));
    disp_fns = malloc(total_dispatch * sizeof(void *));
    if (!disp_offs || !disp_fns) fail("out of memory building dispatch table");
    for (size_t i = 0; i < (size_t)lifted_func_count; ++i) {
        disp_offs[i] = ds2_lifted_func_offsets[i];
        disp_fns[i] = ds2_lifted_func_ptrs[i];
    }
    for (size_t i = 0; i < (size_t)import_thunk_count; ++i) {
        size_t dst = (size_t)lifted_func_count + i;
        disp_offs[dst] = DS2_IMPORT_SYNTH_BASE + ds2_import_thunk_indices[i] * 16ULL;
        disp_fns[dst] = ds2_import_thunk_ptrs[i];
    }
#endif
    GuestContext tmp_ctx;
    memset(&tmp_ctx, 0, sizeof(tmp_ctx));
    ds2_aot_build_dispatch_table(&tmp_ctx, disp_offs, disp_fns, total_dispatch);
    free(disp_offs);
    free(disp_fns);

    ds2_aot_init_runtime((uint64_t)(uintptr_t)g_image,
                         tmp_ctx.dispatch_table, tmp_ctx.dispatch_mask,
                         import_table, runtime_stack_acquire, aot_unresolved_import);

    /* Protect image segments (read/write only; no PROT_EXEC on guest x86-64 pages). */
    protect_data(g_image, round_page(size), 0);
    for (uint64_t i = 0; i < ns; ++i) {
        protect_data(g_image + segments[i].address, round_page(segments[i].size), (unsigned)segments[i].flags);
    }

    printf("AOT: mapped %" PRIu64 " bytes at %p, %" PRIu64 " segments, %" PRIu64 " relocs, %zu dispatch entries (%" PRIu64 " lifted + %" PRIu64 " thunks)\n",
           size, (void *)g_image, ns, nr, total_dispatch, lifted_func_count, import_thunk_count);

#ifdef __APPLE__
    {
        const char *headless = getenv("DCP_HEADLESS_VULKAN");
        if (g_gpu_enabled && !(headless && headless[0] == '1')) {
            static GuestMainArgs gargs;
            gargs.native_libc = native_libc;
            memcpy(gargs.main_tls, main_tls, sizeof(main_tls));
            gargs.procparam = procparam;
            gargs.entry = entry;
            pthread_attr_t pattr;
            pthread_attr_init(&pattr);
            pthread_attr_setstacksize(&pattr, 16 * 1024 * 1024);
            pthread_t gt;
            if (pthread_create(&gt, &pattr, guest_main_thread, &gargs) != 0)
                fail("cannot spawn guest main thread");
            pthread_attr_destroy(&pattr);
            pthread_detach(gt);
            /* Thread 0 stays dedicated to the macOS Cocoa / SDL3 event loop. */
            dcpgpu_run_window_loop();
            return 0;
        }
    }
#endif

    /* Allocate 8 MiB guest main stack below 1 TiB (and below 39-bit top on Android). */
    enum { MAIN_STACK = 8 * 1024 * 1024 };
    void *main_stack = runtime_stack_acquire(MAIN_STACK);
    if (!main_stack) fail("cannot allocate guest main stack");
    ds2_aot_set_thread_stack(main_stack, MAIN_STACK);

    if (native_libc) {
        for (uint64_t m = 0; m < g_module_count; ++m) {
            if (g_modules[m].tls_module)
                runtime_set_module_tls(g_modules[m].tls_module, g_image + g_modules[m].tls_address,
                                       g_modules[m].tls_filesz, g_modules[m].tls_memsz);
        }
        runtime_set_main_tls(g_image + main_tls[0], main_tls[1], main_tls[2], main_tls[3]);
        runtime_thread_attach_main();
        runtime_orbis_fpu();
        runtime_set_procparam(g_image + procparam);

        for (uint64_t m = 0; m < g_module_count; ++m) {
            printf("AOT: starting linked module %" PRIu64 " at guest offset 0x%" PRIx64 "\n",
                   m, g_modules[m].init);
            int result = (int)ds2_aot_call((uintptr_t)(g_image + g_modules[m].init), 0, 0, 0, 0);
            printf("AOT: module %" PRIu64 " initializer returned %d\n", m, result);
            if (result) fail("module initializer failed");
        }
    }

    printf("AOT: entering lifted eboot.bin at guest offset 0x%" PRIx64 "\n", entry);
    g_entered_game = 1;
    struct { uint64_t argc; const char *argv[2]; } params = {1, {"/app0/eboot.bin", NULL}};
    ds2_aot_call((uintptr_t)(g_image + entry), (uint64_t)(uintptr_t)&params, 0, 0, 0);
    fail("entry unexpectedly returned");
    return 1;
}
