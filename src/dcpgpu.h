/* Interface between the loader/runtime and the video core (shadPS4-derived, gpu/shim/dcpgpu.cpp). */
#ifndef DCPGPU_H
#define DCPGPU_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *title;          /* window title */
    const char *serial;         /* CUSA id, names the pipeline cache */
    const char *user_dir;       /* user folder: the pipeline cache lives in its cache folder */
    const char *settings_file;  /* d3.ini */
    uint32_t sdk_version;       /* from the eboot's procparam */
    uint32_t psf_attributes;    /* param.sfo ATTRIBUTE */
    int32_t width, height;      /* initial window size */
} DcpGpuConfig;
/* 1 when a video core is linked in, 0 for the stub. */
int dcpgpu_available(void);
/* Registers kernel event queues (needed with or without graphics). */
void dcpgpu_register_kernel(void);
/* Creates window, Vulkan device, presenter and GPU command processor; 0 on success. */
int dcpgpu_init(const DcpGpuConfig *config);
/* macOS: runs the Cocoa/SDL event loop on the main thread until the game window closes. */
void dcpgpu_run_window_loop(void);
/* Function for an imported NID ("NID#lib"), or 0 when the video core does not provide it. */
uintptr_t dcpgpu_resolve(const char *scoped_nid);
/* Called first by the loader's fault handler: 1 when a GPU page-tracking fault was handled. */
int dcpgpu_handle_fault(void *context, void *address);
void dcpgpu_dump_guest_writes(void *context);
/* Set by the loader: a hardware write breakpoint on 8 bytes at `address` that reports each writer (diagnostics;
 * NULL where the loader has none). */
extern void (*dcpgpu_watch_writes)(const void *address, const char *what);
/* Number of symbols registered by the video core (diagnostics). */
unsigned dcpgpu_symbol_count(void);
/* Keyboard text entry and list selection drawn by the video core; begin returns 0 without a window.
 * text poll: 0 typing, 1 confirmed, 2 cancelled. choice poll: -1 open, -2 cancelled, else the index. */
int dcpgpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8);
int dcpgpu_text_input_poll(char *out_utf8, uint64_t size);
int dcpgpu_choice_begin(const char *title, const char *const *items, const char *const *images, int count, int focus);
int dcpgpu_choice_poll(void);
/* The choice list reads PS4 pad button bits from this callback every frame while it is open. */
void dcpgpu_choice_set_input(uint32_t (*buttons)(void));
/* 1 while the settings menu is open: the game's pad input should be held neutral. */
int dcpgpu_overlay_captures_input(void);
/* The frame rate cap from the settings (live: the in-game menu changes it); 0 is the game's own (60). */
uint32_t dcpgpu_frame_rate_cap(void);
/* 1 while the left mouse button walks toward the cursor (mouse_move; live). */
int dcpgpu_mouse_move(void);

/* Virtual Online feature toggles (live atomics backed by ds2.ini / in-game overlay). */
int dcpgpu_vonline_messages(void);
int dcpgpu_vonline_ghosts(void);
int dcpgpu_vonline_bloodstains(void);
int dcpgpu_vonline_covenants(void);
/* Reports whether player 1 is using the built-in Steam Deck controller (Desktop Mode input/cursor handling). */
void dcpgpu_set_steam_deck_controller(int connected);
/* Controller button prompts layout: 0 = PlayStation, 1 = Xbox (A/B/X/Y), 2 = Nintendo (B/A/Y/X). */
int dcpgpu_button_prompts(void);
/* Notifies the video core that host code wrote into guest RAM (e.g. decoded video frames). */
void dcpgpu_invalidate_memory(uintptr_t address, uint64_t size);
#ifdef __cplusplus
}
#endif
#endif
