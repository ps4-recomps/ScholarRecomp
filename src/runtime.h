#ifndef DCP_RUNTIME_H
#define DCP_RUNTIME_H
#include <stdint.h>
#include <stddef.h>
#ifdef _WIN32
#include "compat_win.h"
/* No signals on Windows: the exception handler resumes the thread in dcp_longjmp
 * (gpu/shim/dcp_toggles.h uses the same buffer type). */
typedef dcp_jmp_buf sigjmp_buf;
#define sigsetjmp(buffer, save) dcp_setjmp(buffer)
#else
#include <setjmp.h>
#endif
/* Recovery point for speculative guest memory reads on this thread (probe.c fault handler). */
extern __thread sigjmp_buf *runtime_fault_recover;
/* The floating-point state a PS4 gives its threads (runtime_thread.c). */
void runtime_orbis_fpu(void);
#if defined(__x86_64__) || defined(_M_X64)
#define ABI __attribute__((sysv_abi))
#else
#define ABI
#endif
typedef void (ABI *GuestCallback)(void);
void runtime_start(uint64_t capabilities);
uintptr_t runtime_resolve(const char *name, int is_data);
void runtime_report(void);
void runtime_finalize(void *dso);
uintptr_t runtime_mutex_resolve(const char *name);
void runtime_mutex_report(void);
uintptr_t runtime_memory_resolve(const char *name);
void runtime_memory_report(void);
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
const char *runtime_import_name(const char *name);
uintptr_t runtime_rwlock_resolve(const char *name);
void runtime_rwlock_report(void);
void runtime_set_libc_tls(const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_module_tls(uint64_t module, const void *data, uint64_t filesz, uint64_t memsz);
void runtime_set_procparam(void *param);
void **runtime_application_heap_api(void);
uintptr_t runtime_thread_resolve(const char *name);
void runtime_thread_report(void);
void runtime_set_main_tls(const void *data, uint64_t filesz, uint64_t memsz, uint64_t align);
void runtime_thread_attach_main(void);
int32_t *runtime_errno(void);
/* Thread dump: blocking runtime calls mark the calling guest thread (runtime_thread.c). */
void runtime_block(const char *what, void *caller);
void runtime_unblock(void);
void runtime_block_detail(const char *what, void *caller, const char *detail);
const char *runtime_thread_label(void); /* the calling guest thread's name */
void runtime_thread_dump(void);
void runtime_describe_address(char *out, size_t size, uintptr_t address); /* loader.c, Windows */
extern void (*runtime_thread_start_hook)(void); /* runtime_thread.c; set by the loader for diagnostics */
uintptr_t runtime_sema_resolve(const char *name);
uintptr_t runtime_offline_resolve(const char *name);
uintptr_t runtime_avplayer_resolve(const char *name);
void runtime_avplayer_report(void);
uintptr_t runtime_ajm_resolve(const char *name);
void runtime_ajm_report(void);
/* AjmDecMp3ParseFrame (guest layout); MP3 decoding itself is not built in (runtime_mp3_none.c). */
typedef struct {
    uint64_t frame_size;
    uint32_t num_channels, samples_per_channel, bitrate, sample_rate, encoder_delay, num_frames, total_samples, ofl_type;
} Mp3Frame;
typedef struct Mp3Decoder Mp3Decoder;
int runtime_mp3_parse(const unsigned char *data, uint32_t size, int parse_ofl, int layer3_only, Mp3Frame *frame);
Mp3Decoder *runtime_mp3_open(void);
void runtime_mp3_close(Mp3Decoder *decoder);
void runtime_mp3_reset(Mp3Decoder *decoder);
int runtime_mp3_decode(Mp3Decoder *decoder, const unsigned char *data, int size, float *pcm, int max_samples, int *channels);
uintptr_t runtime_fiber_resolve(const char *name);
void runtime_fiber_report(void);
uintptr_t runtime_audio_resolve(const char *name);
void runtime_audio_report(void);
uintptr_t runtime_dcp_resolve(const char *name);
void runtime_dcp_set_neo_mode(int on);
void runtime_set_language(int ps4_language);
void runtime_user_login(int player);
void runtime_pad_set_settings_file(const char *settings_file);
/* The calling thread's value of a guest pthread key (scePthreadGetspecific). */
void *runtime_thread_key_get(uint32_t key);
/* The game's camera and players, for walking to the cursor (runtime_d3.c fills it in for the supported build). Each
 * returns 0 while there is nothing to read (menus, loading). Matrices are the game's: row vectors, right-handed. */
/* sno: the actor's type id (+0x18); category: record +0x26c (0x200 town NPCs, 0x400 gizmos); flags: +0x160. */
typedef struct { uint32_t id; int type; float position[3], radius; int npc; uint32_t sno, category, flags; } RuntimeActor;
enum { ACTOR_MONSTER=1, ACTOR_GIZMO=2, ACTOR_ITEM=8 }; /* the game's actor types (NPCs are monsters) */
#define RUNTIME_ACTOR_RECORD 0x360
/* A scene of the world (its id, type id and the rectangle it covers, world units) and a walkable cell of one. */
typedef struct { uint32_t id, sno; float rect[4]; int cells; } RuntimeScene;
typedef struct { float min[3], max[3]; uint32_t flags; } RuntimeNavCell;
typedef struct {
    int (*view)(float view[16], float projection[16]);
    int (*player)(int player, float position[3]);
    /* The actors a click can use (monsters and NPCs, gizmos, items on the ground) in player 1's world; count. */
    int (*actors)(RuntimeActor *out, int max);
    /* One actor by id (any type, hidden too), while it exists. */
    int (*actor)(uint32_t id, RuntimeActor *out);
    /* 1 while a game menu (a vendor, the inventory, the map...) is over the game. */
    int (*menu_open)(void);
    /* Research: a copy of an actor's whole record (RUNTIME_ACTOR_RECORD bytes), while it exists. */
    int (*actor_record)(uint32_t id, uint8_t *out);
    /* Player 1's world id (changes on entering a rift, a town or a new level); 0 while none. */
    uint32_t (*world_id)(void);
    /* Every actor in player 1's world, hidden ones (no collision: portals, markers) and all types included. */
    int (*actors_all)(RuntimeActor *out, int max);
    /* The walkable ground of the scenes the game has revealed around player 1 (its own navigation data, 01-research
     * "The rift pilot"): the scenes (count returned, at most max_scenes) and their walkable cells, boxes in world
     * units (at most max_cells in all; *cell_count gets the number written). */
    int (*nav_scenes)(RuntimeScene *scenes, int max_scenes, RuntimeNavCell *cells, int max_cells, int *cell_count);
} RuntimeWorld;
void runtime_pad_set_world(const RuntimeWorld *world);
int runtime_user_player(int32_t user);
uintptr_t runtime_font_resolve(const char *name);
uintptr_t runtime_eventflag_resolve(const char *name);
uintptr_t runtime_pad_resolve(const char *name);
void runtime_pad_report(void);
void runtime_sema_report(void);
void runtime_offline_report(void);
unsigned runtime_sema_waiters(uint32_t id);
uintptr_t runtime_time_resolve(const char *name);
void runtime_content_configure(const uint32_t values[5]);
void runtime_content_addons(const char *app0); /* <app0>/addcont/<label>/: the player's add-on licences */
uint32_t runtime_content_addon_count(void);
int runtime_content_initialized(void);
uintptr_t runtime_content_resolve(const char *name);
void runtime_content_report(void);
typedef struct { const char *name; void *function; } RuntimeExport;
#define RUNTIME_LOOKUP(table, nid) runtime_lookup(table, sizeof(table)/sizeof(*(table)), nid)
const char *runtime_symbol(const char *nid);
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid);
uintptr_t runtime_kernel_resolve(const char *name);
uintptr_t runtime_file_resolve(const char *name);
#if defined(DCP_AOT_BACKEND) && !defined(DCP_ANDROID_APK) && !defined(DCP_AOT_LAUNCHER)
/* Standalone CPU/GPU diagnostics have no launcher or embedded server. */
static inline uintptr_t runtime_vonline_resolve(const char *name) { (void)name; return 0; }
static inline int runtime_vonline_enabled(void) { return 0; }
#else
uintptr_t runtime_vonline_resolve(const char *name);
void runtime_vonline_configure(int enabled, const char *user_dir);
int runtime_vonline_enabled(void);
void runtime_vonline_patch_image(uint8_t *image, size_t size);
#endif
uintptr_t runtime_services_resolve(const char *name);
void runtime_file_report(void);
void runtime_file_configure(const char *app0, const char *user);
int runtime_file_mount(const char *guest, const char *host);
void runtime_file_unmount(const char *guest);
int runtime_file_translate(const char *guest, char *out, size_t size);
int64_t runtime_file_open(const char *path, int flags, int mode);
int64_t runtime_file_close(int fd);
int64_t runtime_file_read(int fd, void *buffer, uint64_t size);
int64_t runtime_file_pread(int fd, void *buffer, uint64_t size, int64_t offset);
int64_t runtime_file_write(int fd, const void *buffer, uint64_t size);
int64_t runtime_file_lseek(int fd, int64_t offset, int whence);
int64_t runtime_file_stat(const char *path, void *guest_stat);
int64_t runtime_file_fstat(int fd, void *guest_stat);
int64_t runtime_file_getdents(int fd, char *buffer, uint64_t size, int64_t *base);
void runtime_thread_keys_cleanup(void);
/* Guest-visible errno values are FreeBSD's. */
int32_t runtime_guest_errno(int host_errno);
void *runtime_low_map(size_t size, int prot);
#ifndef _WIN32
/* Stacks below 1 TiB with a guard page at the bottom; released stacks are reused. */
void *runtime_stack_acquire(size_t size);
void runtime_stack_release(void *stack, size_t size);
#endif
/* Windows: reserves the PS4 user address range as a placeholder (no-op elsewhere). */
void runtime_memory_reserve(void);
uintptr_t runtime_rtc_resolve(const char *name);
const char *runtime_file_user_dir(void);
void runtime_savedata_configure(const char *title);
uintptr_t runtime_savedata_resolve(const char *name);
void runtime_savedata_report(void);
/* OrbisSaveDataParam (1328 bytes) of a save directory of the current title. */
#define RUNTIME_SAVE_PARAM_SIZE 1328
int runtime_savedata_param(int32_t user, const char *dir, void *param);
int runtime_savedata_icon(int32_t user, const char *dir, char *out, size_t size);
void runtime_thread_attach_host(const char *name);
/* Name of a guest thread handle, or NULL when it is not a live thread. */
const char *runtime_thread_name(void *handle);
uint64_t runtime_memory_flexible_available(void);
#endif
