/* The launcher, called by the loader before the guest and the game window exist. */
#ifndef DCP_LAUNCHER_H
#define DCP_LAUNCHER_H

#include <stddef.h>
#include <stdint.h>

#include "dcp_resolution.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1 when the graphics system can run the game. Otherwise 0, with what is wrong and what to do about it in the buffers. */
typedef int (*DcpGraphicsCheck)(char *cause, size_t cause_size, char *advice, size_t advice_size);

typedef struct {
    const char *app0;          /* prepared game folder (/app0) */
    const char *image_dir;     /* folder with boot.bin, content.bin and image.json */
    const char *user_dir;      /* user data; ds2.ini lives here unless settings_file is set */
    const char *settings_file; /* NULL: <user_dir>/ds2.ini */
    const char *logs_dir;      /* NULL when unknown */
    int skip_once;             /* --dcp-skip-launcher: do not show it unless the game files are not ready */
    int force_show;            /* --launcher: show it even when "Show this launcher" is off, like holding Shift */
    DcpGraphicsCheck check_graphics; /* NULL: Play does not check; see dcp_check_vulkan */
} DcpLauncherConfig;

/* NULL asks for the default, which is relative to the executable (launcher/paths.h). */
typedef struct {
    const char *boot;
    const char *content_profile;
    const char *app0;
    const char *user_dir;
    const char *logs_dir;
} DcpPathRequest;

typedef struct {
    char boot[4096];
    char content_profile[4096];
    char app0[4096];
    char image_dir[4096];
    char user_dir[4096];
    char logs_dir[4096];
} DcpPaths;

/* 0 when the executable's folder is unknown or a path does not fit. */
int dcp_resolve_paths(const DcpPathRequest *request, DcpPaths *paths);

/* Index into dcp_resolutions (dcp_resolution.h) of the render_resolution in the settings file; 0 (native) when the
 * file or the value is missing. */
int dcp_render_resolution(const char *settings_file);

/* Index into dcp_aspect_ratios of the aspect_ratio in the settings file; 0 (16:9 Original) when the file or the value
 * is missing. */
int dcp_aspect_ratio(const char *settings_file);

/* The system language the game is told for the text_language in the settings file; 1 (English) when the file or the
 * value is missing. */
int dcp_text_language(const char *settings_file);

/* 1 when virtual_online is enabled in the settings file (default 1), 0 for strict offline mode. */
int dcp_virtual_online(const char *settings_file);
int dcp_invader_chance(const char *settings_file);
int dcp_sign_mode(const char *settings_file, int *gold);
int dcp_sentinel_mode(const char *settings_file, int *chance);
int dcp_duel_sign_mode(const char *settings_file);
int dcp_covenant_mode(const char *settings_file);

/* Controller bindings (launcher/controllers.h): the controller of each player, "<key> <name>", "" when none is set. */
#define DCP_CONTROLLER_VALUE_SIZE 192
void dcp_controller_bindings(const char *settings_file, char (*players)[DCP_CONTROLLER_VALUE_SIZE]);
/* Writes one player's (0-based) controller into the settings file now, the other lines as they are; 0 on failure. */
int dcp_save_controller_binding(const char *settings_file, int player, const char *value);
/* The key a controller is remembered by: "serial:<serial>" when SDL reports one, else "guid:<SDL GUID>". */
struct SDL_Gamepad;
void dcp_controller_key(struct SDL_Gamepad *gamepad, char *out, size_t size);


/* Fills `names` with the distinct names of the Vulkan devices the renderer can use and returns how many (none without a
 * usable Vulkan on Linux); enumerates only, no device is created. */
int dcp_gpu_names(char (*names)[256], int max);

/* A DcpGraphicsCheck: 1 when Vulkan can run the renderer. Otherwise logs why and returns 0. It asks again on every call
 * until it succeeds, so a driver installed meanwhile is found. */
int dcp_check_vulkan(char *cause, size_t cause_size, char *advice, size_t advice_size);

/* Builds boot.bin, content.bin and image.json in `out` from the prepared game folder `app0` (UTF-8 paths). 0 on
 * success; otherwise 1 and the reason in `error`. */
int dcp_build_boot_image(const char *app0, const char *out, char *error, size_t error_size);

/* --install: installs the game from `source` (the player's .pkg or a game folder) as the launcher's Install does, into
 * the build folders beside `app0` and `image_dir`, without a window; progress on stdout. 0 on success. */
int dcp_install_game(const char *source, const char *app0, const char *image_dir);

typedef struct {
    const char *label;
    const DcpResolutionSite *resolution_sites;
    size_t resolution_site_count;
} DcpGameBuild;

/* The supported game build a boot image folder was built from (its image.json); 0 when it is not one. */
int dcp_game_build(const char *image_dir, DcpGameBuild *build);

typedef enum { DCP_LAUNCHER_PLAY = 0, DCP_LAUNCHER_QUIT = 1, DCP_LAUNCHER_BLOCKED = 2 } DcpLauncherResult;

/* Shows the launcher when its rules say so (game files not ready, "Show this launcher" on, or Shift held) and returns
 * once the player pressed Play or quit. Returns DCP_LAUNCHER_PLAY at once when it is not shown.
 * While check_graphics fails, Play is refused: the launcher says why and stays open. A launcher that is not shown
 * explains in a window of its own and returns DCP_LAUNCHER_BLOCKED. */
DcpLauncherResult dcp_launcher_run(const DcpLauncherConfig *config);

#ifdef __cplusplus
}
#endif

#endif
