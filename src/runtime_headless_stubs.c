/* Minimal stubs for GPU / SDL3 / FreeType / Trophy subsystems in headless --cpu-only AOT bring-up builds. */
#include "dcpgpu.h"
#include "runtime.h"
#include "trophies/trophy_runtime.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

void (*dcpgpu_watch_writes)(const void *address, const char *what) = NULL;

int dcpgpu_available(void) { return 0; }
void dcpgpu_register_kernel(void) {}
int dcpgpu_init(const DcpGpuConfig *config) { (void)config; return -1; }
uintptr_t dcpgpu_resolve(const char *scoped_nid) { (void)scoped_nid; return 0; }
int dcpgpu_handle_fault(void *context, void *address) { (void)context; (void)address; return 0; }
void dcpgpu_dump_guest_writes(void *context) { (void)context; }
unsigned dcpgpu_symbol_count(void) { return 0; }
int dcpgpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8) {
    (void)initial_utf8; (void)prompt_utf8; return 0;
}
int dcpgpu_text_input_poll(char *out_utf8, uint64_t size) {
    (void)out_utf8; (void)size; return 2;
}
int dcpgpu_choice_begin(const char *title, const char *const *items, const char *const *images, int count, int focus) {
    (void)title; (void)items; (void)images; (void)count; (void)focus; return 0;
}
int dcpgpu_choice_poll(void) { return -2; }
void dcpgpu_choice_set_input(uint32_t (*buttons)(void)) { (void)buttons; }
int dcpgpu_button_prompts(void) { return 0; }
void dcpgpu_set_steam_deck_controller(int connected) { (void)connected; }
void dcpgpu_invalidate_memory(uintptr_t address, uint64_t size) { (void)address; (void)size; }

uintptr_t runtime_audio_resolve(const char *name) { (void)name; return 0; }
void runtime_audio_report(void) {}

uintptr_t runtime_pad_resolve(const char *name) { (void)name; return 0; }
void runtime_pad_report(void) {}
void runtime_pad_set_settings_file(const char *settings_file) { (void)settings_file; }
void runtime_pad_set_world(const RuntimeWorld *world) { (void)world; }

uintptr_t runtime_font_resolve(const char *name) { (void)name; return 0; }

void trophy_runtime_configure(const char *app0, const char *user_dir) { (void)app0; (void)user_dir; }
int32_t trophy_runtime_create_context(int32_t *context, int32_t user, uint32_t label, uint64_t options) {
    (void)user; (void)label; (void)options;
    if (context) *context = 1;
    return 0;
}
int32_t trophy_runtime_create_handle(int32_t *handle) {
    if (handle) *handle = 1;
    return 0;
}
int32_t trophy_runtime_register_context(int32_t context, int32_t handle, uint64_t options) {
    (void)context; (void)handle; (void)options; return 0;
}
int32_t trophy_runtime_destroy_handle(int32_t handle) { (void)handle; return 0; }
int32_t trophy_runtime_destroy_context(int32_t context) { (void)context; return 0; }
int32_t trophy_runtime_unlock(int32_t context, int32_t handle, int32_t trophy_id, int32_t *platinum_id) {
    (void)context; (void)handle; (void)trophy_id;
    if (platinum_id) *platinum_id = -1;
    return 0;
}
int32_t trophy_runtime_game_info(int32_t context, int32_t handle, void *details, void *data) {
    (void)context; (void)handle; (void)details; (void)data; return 0;
}
int32_t trophy_runtime_trophy_info(int32_t context, int32_t handle, int32_t trophy_id, void *details, void *data) {
    (void)context; (void)handle; (void)trophy_id; (void)details; (void)data; return 0;
}
int32_t trophy_runtime_unlock_state(int32_t context, int32_t handle, uint32_t *flags, uint32_t *count) {
    (void)context; (void)handle;
    if (flags) memset(flags, 0, 16);
    if (count) *count = 0;
    return 0;
}
