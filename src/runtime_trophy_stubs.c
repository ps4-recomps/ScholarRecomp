/* Minimal offline trophy + controller-settings stubs for Android bring-up. */
#include "dcp_launcher.h"
#include "trophies/trophy_runtime.h"
#include <stdio.h>
#include <string.h>

#ifndef DCP_ANDROID_APK
void dcp_controller_bindings(const char *settings_file, char (*players)[DCP_CONTROLLER_VALUE_SIZE]) {
    (void)settings_file;
    if (!players) return;
    for (int i = 0; i < 4; ++i) players[i][0] = 0;
}
int dcp_save_controller_binding(const char *settings_file, int player, const char *value) {
    (void)settings_file; (void)player; (void)value;
    return 1;
}
void dcp_controller_key(struct SDL_Gamepad *gamepad, char *out, size_t size) {
    if (!out || !size) return;
    snprintf(out, size, "pad:%p", (void *)gamepad);
}
#endif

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
