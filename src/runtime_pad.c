/* libScePad on up to four SDL3 gamepads (pad handle N is player N), with a keyboard fallback for
 * player 1. SDL events are pumped by the window thread (gpu/shim/window.cpp); here state is only sampled.
 *
 * Default keyboard layout (DCP_KEY_MAP changes the buttons, see apply_button_map):
 *   WASD left stick, arrow keys right stick, Space Cross, 2 Circle,
 *   E Square, Q Triangle, 1 L1, 3 R1, R L2, F R2, Z L3, C R3, Shift stands still (mouse_walk),
 *   Enter Options, Tab left touchpad, Backspace right touchpad,
 *   IJKL d-pad (I up, K down, J left, L right), right mouse button Cross.
 * The left mouse button walks to the ground or the actor under the cursor and uses the actor (mouse_move in d3.ini, on by
 * default; see mouse_walk). */
#define _GNU_SOURCE
#include "runtime.h"
#include "dcpgpu.h"
#include "dcp_launcher.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <SDL3/SDL.h>
#include <sys/stat.h>
#ifdef __ANDROID__
#include <jni.h>
#endif

#define ERR_INVALID_ARG ((int32_t)0x80920001)
#define ERR_INVALID_HANDLE ((int32_t)0x80920003)
#define ERR_ALREADY_OPENED ((int32_t)0x80920004)
#define ERR_NOT_INITIALIZED ((int32_t)0x80920005)
#define ERR_NO_HANDLE ((int32_t)0x80920008)
#define ERR_USER_NOT_LOGIN ((int32_t)0x809b0081)
#define MAX_PADS 4

enum {
    BTN_L3=0x2, BTN_R3=0x4, BTN_OPTIONS=0x8, BTN_UP=0x10, BTN_RIGHT=0x20, BTN_DOWN=0x40, BTN_LEFT=0x80,
    BTN_L2=0x100, BTN_R2=0x200, BTN_L1=0x400, BTN_R1=0x800, BTN_TRIANGLE=0x1000, BTN_CIRCLE=0x2000,
    BTN_CROSS=0x4000, BTN_SQUARE=0x8000, BTN_TOUCHPAD=0x100000,
};
typedef struct { uint16_t x, y; uint8_t id, reserve[3]; } PadTouch;
typedef struct {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y;
    uint8_t l2, r2, analog_padding[2];
    float orientation[4], acceleration[3], angular_velocity[3];
    uint8_t touch_count, touch_reserve[3];
    uint32_t touch_held_time;
    PadTouch touches[2];
    uint8_t connected, pad0[3];
    uint64_t timestamp;
    uint8_t extension[16];
    uint8_t connected_count, reserve[2], unique_length, unique[12];
} PadData;
typedef struct {
    float pixel_density; uint16_t resolution_x, resolution_y;
    uint8_t dead_zone_left, dead_zone_right, connection_type, connected_count;
    uint8_t connected, pad[3];
    int32_t device_class;
    uint8_t reserve[8];
} ControllerInfo;
_Static_assert(sizeof(PadData)==120,"OrbisPadData layout");
_Static_assert(sizeof(PadTouch)==8,"OrbisPadTouch layout");
_Static_assert(__builtin_offsetof(PadData,touches)==60,"OrbisPadData touch offset");
_Static_assert(__builtin_offsetof(PadData,timestamp)==80,"OrbisPadData timestamp offset");
_Static_assert(sizeof(ControllerInfo)==28,"OrbisPadControllerInformation layout");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized, sdl_ready;
static size_t reads, vibrations, vibrations_on;
typedef struct {
    bool opened;
    int32_t user;
    SDL_Gamepad *gamepad;
    uint8_t connected_count;
    int hold_after_capture;
} PadSlot;
static PadSlot slots[MAX_PADS]; /* slots[N-1]: player N, pad handle N */

static struct {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry, l2, r2;
    bool left_active, right_active;
    bool drawer_open;
    bool vibration_enabled;
    bool pad_remap_active;
    uint32_t pad_remap[16]; /* index matches ps_names[0..15] -> target bitmask (0 = none) */
} android_touch = {0, 128, 128, 128, 128, 0, 0, false, false, false, true, false, {0}};

void runtime_pad_set_vibration_enabled(int enabled) {
    pthread_mutex_lock(&lock);
    android_touch.vibration_enabled = enabled != 0;
    if (!android_touch.vibration_enabled) {
        for (int i = 0; i < MAX_PADS; ++i) {
            if (slots[i].gamepad) SDL_RumbleGamepad(slots[i].gamepad, 0, 0, 0);
        }
    }
    pthread_mutex_unlock(&lock);
}

static void set_pad_remap_locked(const char *spec);

void runtime_pad_set_pad_remap(const char *spec) {
    pthread_mutex_lock(&lock);
    set_pad_remap_locked(spec ? spec : "");
    pthread_mutex_unlock(&lock);
}

void runtime_pad_set_touch_state(uint32_t buttons, int lx, int ly, int rx, int ry,
                                 int left_active, int right_active, int l2, int r2) {
    pthread_mutex_lock(&lock);
    android_touch.buttons = buttons;
    android_touch.lx = (uint8_t)(lx < 0 ? 0 : lx > 255 ? 255 : lx);
    android_touch.ly = (uint8_t)(ly < 0 ? 0 : ly > 255 ? 255 : ly);
    android_touch.rx = (uint8_t)(rx < 0 ? 0 : rx > 255 ? 255 : rx);
    android_touch.ry = (uint8_t)(ry < 0 ? 0 : ry > 255 ? 255 : ry);
    android_touch.left_active = left_active != 0;
    android_touch.right_active = right_active != 0;
    android_touch.l2 = (uint8_t)(l2 < 0 ? 0 : l2 > 255 ? 255 : l2);
    android_touch.r2 = (uint8_t)(r2 < 0 ? 0 : r2 > 255 ? 255 : r2);
    pthread_mutex_unlock(&lock);
}

void runtime_pad_set_drawer_open(int open) {
    pthread_mutex_lock(&lock);
    android_touch.drawer_open = open != 0;
    if (open) {
        android_touch.buttons = 0;
        android_touch.lx = android_touch.ly = android_touch.rx = android_touch.ry = 128;
        android_touch.l2 = android_touch.r2 = 0;
        android_touch.left_active = android_touch.right_active = false;
    }
    pthread_mutex_unlock(&lock);
}

#ifdef __ANDROID__
JNIEXPORT void JNICALL
Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetTouchPadState(
    JNIEnv *env, jobject thiz, jint buttons, jint lx, jint ly, jint rx, jint ry,
    jboolean left_active, jboolean right_active, jint l2, jint r2) {
    (void)env; (void)thiz;
    runtime_pad_set_touch_state((uint32_t)buttons, (int)lx, (int)ly, (int)rx, (int)ry,
                                left_active ? 1 : 0, right_active ? 1 : 0, (int)l2, (int)r2);
}

JNIEXPORT void JNICALL
Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetDrawerOpen(
    JNIEnv *env, jobject thiz, jboolean open) {
    (void)env; (void)thiz;
    runtime_pad_set_drawer_open(open ? 1 : 0);
}

JNIEXPORT void JNICALL
Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetVibrationEnabled(
    JNIEnv *env, jobject thiz, jboolean enabled) {
    (void)env; (void)thiz;
    runtime_pad_set_vibration_enabled(enabled ? 1 : 0);
}

JNIEXPORT void JNICALL
Java_org_ps4recomps_scholarrecomp_Ds2Activity_nativeSetPadRemap(
    JNIEnv *env, jobject thiz, jstring jspec) {
    (void)thiz;
    const char *spec = jspec ? (*env)->GetStringUTFChars(env, jspec, NULL) : NULL;
    runtime_pad_set_pad_remap(spec ? spec : "");
    if (spec) (*env)->ReleaseStringUTFChars(env, jspec, spec);
}
#endif

static uint64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u; }
#define STICK_DEADZONE 0.10f
static uint8_t axis(int16_t v) {
    float f=(float)v/32767.f;
    if (f>1) f=1;
    if (f<-1) f=-1;
    f=fabsf(f)<=STICK_DEADZONE ? 0.f : (f>0 ? f-STICK_DEADZONE : f+STICK_DEADZONE)/(1.f-STICK_DEADZONE);
    int x=(int)lroundf(f*127.5f+127.5f);
    return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x);
}
static uint8_t trigger(int16_t v) { int x=v>>7; return (uint8_t)(x<0 ? 0 : x>255 ? 255 : x); }
static uint16_t touch_axis(float v, int max) {
    return (uint16_t)(v<=0.0f ? 0 : v>=1.0f ? max : (int)(v*max+0.5f));
}
static void touch_click(PadData *d, int right) {
    d->buttons|=BTN_TOUCHPAD;
    d->touch_count=1;
    d->touches[0]=(PadTouch){.x=right ? 1440 : 480,.y=471,.id=0};
}

static bool gamepad_assigned(SDL_JoystickID id) {
    for (int i=0;i<MAX_PADS;++i) if (slots[i].gamepad && SDL_GetGamepadID(slots[i].gamepad)==id) return true;
    return false;
}
static int free_slot(void) {
    for (int i=0;i<MAX_PADS;++i) if (!slots[i].gamepad) return i;
    return -1;
}

/* Controller -> player binding that survives restarts: d3.ini's player<N>_controller = "<key> <name>"
 * (launcher/controllers.h; the launcher's Controls page changes them). The key is the controller's serial when SDL
 * reports one (a DualSense has it over Bluetooth and USB alike), else SDL's GUID (model and bus). A controller takes
 * its player's slot when that slot is free; a new one takes the lowest free slot no remembered controller owns (else
 * any free one) and is remembered there. Two controllers of one model without serials share a GUID: the first one
 * takes the slot. */
static struct { char key[64]; char name[96]; } bindings[MAX_PADS];
static int bindings_loaded;
static const char *pad_settings_file;
void runtime_pad_set_settings_file(const char *settings_file) { pad_settings_file=settings_file; }
static void load_bindings(void) {
    if (bindings_loaded) return;
    bindings_loaded=1;
    if (!pad_settings_file) return;
    char players[MAX_PADS][DCP_CONTROLLER_VALUE_SIZE];
    dcp_controller_bindings(pad_settings_file,players);
    for (int i=0;i<MAX_PADS;++i) {
        const char *space=strchr(players[i],' ');
        const int key_length=space ? (int)(space-players[i]) : (int)strlen(players[i]);
        snprintf(bindings[i].key,sizeof(bindings[i].key),"%.*s",key_length,players[i]);
        snprintf(bindings[i].name,sizeof(bindings[i].name),"%s",space ? space+1 : "");
    }
}
static void save_binding(int slot) {
    char value[DCP_CONTROLLER_VALUE_SIZE];
    snprintf(value,sizeof(value),"%s %s",bindings[slot].key,bindings[slot].name);
    if (pad_settings_file && !dcp_save_controller_binding(pad_settings_file,slot,value))
        printf("Runtime: cannot write player %d's controller to %s\n",slot+1,pad_settings_file);
}
/* The slot for a controller just opened, under lock: its player's when free, else the lowest free slot no
 * remembered controller owns, else any free one; -1 when all are taken. */
static int bound_slot(const char *key) {
    for (int i=0;i<MAX_PADS;++i) if (!strcmp(bindings[i].key,key) && !slots[i].gamepad) return i;
    for (int i=0;i<MAX_PADS;++i) if (!slots[i].gamepad && !bindings[i].key[0]) return i;
    return free_slot();
}
static bool known_controller(const char *key) {
    for (int i=0;i<MAX_PADS;++i) if (!strcmp(bindings[i].key,key)) return true;
    return false;
}
static bool is_steam_deck_gamepad(SDL_Gamepad *g) {
    if (!g) return false;
    if (SDL_GetGamepadVendor(g)==0x28de && SDL_GetGamepadProduct(g)==0x1205) return true;
    const char *name=SDL_GetGamepadName(g);
    return name && strstr(name,"Steam Deck")!=NULL;
}
/* In Steam Deck Desktop Mode, Steam Input's default desktop layout simultaneously maps the built-in
 * controller to keyboard arrow keys (which this runtime maps to the right camera stick), Return/Space,
 * and mouse movement/clicks while SDL3 already reads the raw HIDAPI Steam Deck gamepad. Suppress the
 * keyboard/mouse gameplay fallback when a Steam Deck controller is active on player 1 unless opted in. */
static bool suppress_desktop_kb_mouse(SDL_Gamepad *g) {
    if (!is_steam_deck_gamepad(g)) return false;
    static int checked, allow;
    if (!checked) {
        const char *env=getenv("DCP_DECK_ALLOW_KB_PAD");
        allow=env && *env && strcmp(env,"0")!=0;
        checked=1;
    }
    return !allow;
}
/* Gives new gamepads their players' slots (bound_slot); called under lock. A disconnected
 * gamepad frees its slot, but the player stays logged in, as on the PS4. */
static void refresh_gamepads(void) {
    if (!sdl_ready) sdl_ready = SDL_WasInit(SDL_INIT_GAMEPAD) ? 1 : SDL_InitSubSystem(SDL_INIT_GAMEPAD) ? 1 : -1;
    if (sdl_ready<0) return;
    for (int i=0;i<MAX_PADS;++i) {
        if (!slots[i].gamepad || SDL_GamepadConnected(slots[i].gamepad)) continue;
        printf("Runtime: gamepad %d disconnected\n",i+1);
        SDL_CloseGamepad(slots[i].gamepad);
        slots[i].gamepad=NULL;
        if (i==0) dcpgpu_set_steam_deck_controller(0);
    }
    static uint64_t last_scan;
    const uint64_t now=now_us();
    if (free_slot()<0 || (last_scan && now-last_scan<250000)) return;
    last_scan=now;
    int count=0;
    SDL_JoystickID *ids=SDL_GetGamepads(&count);
    load_bindings();
    for (int j=0;ids && j<count && free_slot()>=0;++j) {
        if (gamepad_assigned(ids[j])) continue;
        SDL_Gamepad *g=SDL_OpenGamepad(ids[j]);
        if (!g) continue;
        char key[64];
        dcp_controller_key(g,key,sizeof(key));
        const int slot=bound_slot(key);
        if (slot<0) { SDL_CloseGamepad(g); continue; }
        slots[slot].gamepad=g;
        ++slots[slot].connected_count;
        if (slot==0) {
            const bool deck=is_steam_deck_gamepad(g);
            dcpgpu_set_steam_deck_controller(deck ? 1 : 0);
            if (deck && suppress_desktop_kb_mouse(g))
                puts("Runtime: Steam Deck controller active — suppressing desktop keyboard/mouse fallback (DCP_DECK_ALLOW_KB_PAD=1 to override)");
        }
        const char *name=SDL_GetGamepadName(g) ? SDL_GetGamepadName(g) : "gamepad";
        /* A controller remembered for another, occupied slot (a twin without a serial) plays here this time, and
         * so does a new one in the slot of a remembered controller that is away (all players remembered). */
        const bool remembered=!strcmp(bindings[slot].key,key), known=known_controller(key), unowned=!bindings[slot].key[0];
        printf("Runtime: gamepad %d connected: %s (%s)\n",slot+1,name,
               remembered ? "remembered" : known ? "its player is taken: this time only" :
               unowned ? "new: remembered from now on" : "new, another controller's player: this time only");
        if (!known && unowned) {
            snprintf(bindings[slot].key,sizeof(bindings[slot].key),"%s",key);
            snprintf(bindings[slot].name,sizeof(bindings[slot].name),"%s",name);
            for (char *c=bindings[slot].name; *c; ++c) if (*c=='#' || (unsigned char)*c<0x20) *c=' '; /* d3.ini comments */
            save_binding(slot);
        }
        runtime_user_login(slot+1);
    }
    SDL_free(ids);
}
/* Button sources: a host button or key and the PS4 button it presses. The defaults below can be
 * changed per PS4 button with DCP_PAD_MAP (gamepad) and DCP_KEY_MAP (keyboard), e.g.
 * DCP_KEY_MAP="cross=Q,square=Tab" or DCP_PAD_MAP="cross=b,circle=a": comma-separated
 * <ps4 button>=<SDL key or gamepad button name>. A mapped PS4 button loses its default sources.
 * Sticks, triggers and the overlay shortcuts are not remapped. */
static const struct { const char *name; uint32_t ps; } ps_names[]={
    {"cross",BTN_CROSS}, {"circle",BTN_CIRCLE}, {"square",BTN_SQUARE}, {"triangle",BTN_TRIANGLE},
    {"l1",BTN_L1}, {"r1",BTN_R1}, {"l2",BTN_L2}, {"r2",BTN_R2}, {"l3",BTN_L3}, {"r3",BTN_R3},
    {"options",BTN_OPTIONS}, {"touchpad",BTN_TOUCHPAD},
    {"up",BTN_UP}, {"down",BTN_DOWN}, {"left",BTN_LEFT}, {"right",BTN_RIGHT},
};

static int ps_name_index(const char *name) {
    for (int i = 0; i < 16; ++i) {
        if (!SDL_strcasecmp(name, ps_names[i].name)) return i;
    }
    return -1;
}

static void set_pad_remap_locked(const char *spec) {
    for (int i = 0; i < 16; ++i) android_touch.pad_remap[i] = ps_names[i].ps;
    android_touch.pad_remap_active = false;
    if (!spec || !*spec) return;
    char copy[512];
    snprintf(copy, sizeof(copy), "%s", spec);
    char *entry = copy;
    while (entry) {
        char *next = strchr(entry, ',');
        if (next) *next++ = 0;
        char *eq = strchr(entry, '=');
        if (eq) {
            *eq = 0;
            const int from = ps_name_index(entry);
            const char *to_str = eq + 1;
            if (from >= 0) {
                if (!SDL_strcasecmp(to_str, "none")) {
                    android_touch.pad_remap[from] = 0;
                    android_touch.pad_remap_active = true;
                } else {
                    const int to = ps_name_index(to_str);
                    if (to >= 0 && to != from) {
                        android_touch.pad_remap[from] = ps_names[to].ps;
                        android_touch.pad_remap_active = true;
                    }
                }
            }
        }
        entry = next;
    }
}

static uint32_t remap_physical_buttons(uint32_t raw) {
    if (!android_touch.pad_remap_active || !raw) return raw;
    uint32_t out = 0;
    for (int i = 0; i < 16; ++i) {
        if (raw & ps_names[i].ps) out |= android_touch.pad_remap[i];
    }
    return out;
}
/* Keyboard map sources are SDL scancodes, or MOUSE_SOURCE + an SDL mouse button. */
#define MOUSE_SOURCE ((int)SDL_SCANCODE_COUNT)
static const struct { const char *name; int button; } mouse_names[]={
    {"Mouse Left",SDL_BUTTON_LEFT}, {"Mouse Right",SDL_BUTTON_RIGHT}, {"Mouse Middle",SDL_BUTTON_MIDDLE},
    {"Mouse X1",SDL_BUTTON_X1}, {"Mouse X2",SDL_BUTTON_X2},
};
typedef struct { int source; uint32_t ps; } ButtonSource;
typedef struct { ButtonSource entries[48]; size_t count; } ButtonMap;
static ButtonMap pad_map={{
    {SDL_GAMEPAD_BUTTON_SOUTH,BTN_CROSS}, {SDL_GAMEPAD_BUTTON_EAST,BTN_CIRCLE},
    {SDL_GAMEPAD_BUTTON_WEST,BTN_SQUARE}, {SDL_GAMEPAD_BUTTON_NORTH,BTN_TRIANGLE},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,BTN_L1}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,BTN_R1},
    {SDL_GAMEPAD_BUTTON_LEFT_STICK,BTN_L3}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK,BTN_R3},
    {SDL_GAMEPAD_BUTTON_START,BTN_OPTIONS}, {SDL_GAMEPAD_BUTTON_BACK,BTN_TOUCHPAD},
    {SDL_GAMEPAD_BUTTON_TOUCHPAD,BTN_TOUCHPAD},
    {SDL_GAMEPAD_BUTTON_DPAD_UP,BTN_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN,BTN_DOWN},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT,BTN_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT,BTN_RIGHT},
},15};
static ButtonMap key_map={{
    {SDL_SCANCODE_SPACE,BTN_CROSS}, {SDL_SCANCODE_2,BTN_CIRCLE}, {SDL_SCANCODE_E,BTN_SQUARE},
    {SDL_SCANCODE_Q,BTN_TRIANGLE}, {SDL_SCANCODE_1,BTN_L1}, {SDL_SCANCODE_3,BTN_R1},
    {SDL_SCANCODE_R,BTN_L2}, {SDL_SCANCODE_F,BTN_R2}, {SDL_SCANCODE_Z,BTN_L3}, {SDL_SCANCODE_C,BTN_R3},
    {SDL_SCANCODE_RETURN,BTN_OPTIONS},
    {SDL_SCANCODE_I,BTN_UP}, {SDL_SCANCODE_K,BTN_DOWN}, {SDL_SCANCODE_J,BTN_LEFT}, {SDL_SCANCODE_L,BTN_RIGHT},
    {MOUSE_SOURCE+SDL_BUTTON_RIGHT,BTN_CROSS},
},16};

static char *trim(char *text) {
    while (*text==' ' || *text=='\t') ++text;
    char *end=text+strlen(text);
    while (end>text && (end[-1]==' ' || end[-1]=='\t' || end[-1]=='\r' || end[-1]=='\n')) *--end=0;
    return text;
}

/* Applies a DCP_PAD_MAP/DCP_KEY_MAP value; returns how many entries were used. Bad entries are
 * logged and skipped, so their PS4 button keeps its default. */
static int apply_button_map(ButtonMap *map, const char *spec, bool keyboard) {
    if (!spec || !*spec) return 0;
    char copy[1024];
    snprintf(copy,sizeof(copy),"%s",spec);
    int used=0;
    char *entry=copy;
    while (entry) {
        char *next=strchr(entry,',');
        if (next) *next++=0;
        char *eq=strchr(entry,'=');
        if (!eq) {
            if (*trim(entry)) printf("Runtime: pad map: ignored '%s' (expected button=name)\n",trim(entry));
            entry=next;
            continue;
        }
        *eq=0;
        const char *button=trim(entry), *name=trim(eq+1);
        entry=next;
        uint32_t ps=0;
        for (size_t i=0;i<sizeof(ps_names)/sizeof(*ps_names);++i) if (!SDL_strcasecmp(button,ps_names[i].name)) ps=ps_names[i].ps;
        int source=!*name ? -1 : keyboard ? (int)SDL_GetScancodeFromName(name) : (int)SDL_GetGamepadButtonFromString(name);
        for (size_t i=0;keyboard && i<sizeof(mouse_names)/sizeof(*mouse_names);++i)
            if (!SDL_strcasecmp(name,mouse_names[i].name)) source=MOUSE_SOURCE+mouse_names[i].button;
        if (!ps || source<=(keyboard ? (int)SDL_SCANCODE_UNKNOWN : (int)SDL_GAMEPAD_BUTTON_INVALID)) {
            printf("Runtime: pad map: ignored '%s=%s'\n",button,name);
            continue;
        }
        size_t kept=0;
        for (size_t i=0;i<map->count;++i) if (map->entries[i].ps!=ps) map->entries[kept++]=map->entries[i];
        map->count=kept;
        if (map->count<sizeof(map->entries)/sizeof(*map->entries)) map->entries[map->count++]=(ButtonSource){source,ps};
        ++used;
    }
    return used;
}

static void load_button_maps(void) {
    static bool loaded;
    if (loaded) return;
    loaded=true;
    const int pad=apply_button_map(&pad_map,getenv("DCP_PAD_MAP"),false);
    const int keys=apply_button_map(&key_map,getenv("DCP_KEY_MAP"),true);
    if (pad || keys) printf("Runtime: pad map: %d gamepad and %d keyboard buttons remapped\n",pad,keys);
}

static void key_axis(uint8_t *axis, bool negative, bool positive) {
    if (negative || positive) *axis=(uint8_t)(128-(negative ? 128 : 0)+(positive ? 127 : 0));
}
/* The mouse (player 1): the cursor as a fraction of the game picture, which the presenter centres in the window at
 * 16:9 (FitImage, vk_presenter.cpp), and the buttons; `over` while the cursor is over the game window. */
typedef struct { bool over; float u, v; SDL_MouseButtonFlags buttons; } MouseInput;
static MouseInput mouse_input(void) {
    MouseInput m={0};
    SDL_Window *window=SDL_GetMouseFocus();
    int ww=0, wh=0;
    if (!window || !SDL_GetWindowSize(window,&ww,&wh) || ww<=0 || wh<=0) return m;
    float x=0, y=0, pw=(float)ww, ph=(float)wh;
    m.buttons=SDL_GetMouseState(&x,&y);
    if (pw*9.f>ph*16.f) pw=ph*16.f/9.f;
    else ph=pw*9.f/16.f;
    m.u=(x-((float)ww-pw)*0.5f)/pw;
    m.v=(y-((float)wh-ph)*0.5f)/ph;
    m.over=true;
    return m;
}
static bool source_down(const bool *k, SDL_MouseButtonFlags mouse, int source) {
    return source>=MOUSE_SOURCE ? (mouse & SDL_BUTTON_MASK(source-MOUSE_SOURCE))!=0 : k[source];
}
/* The left stick toward a point of the picture (u, v: fractions of its width and height), from the hero, whom the
 * camera keeps at the picture's centre (with a short lag after each move). The stick's directions are the screen's
 * (a diagonal push scrolls the view diagonally: 01-research, "Mouse controls"), so the push points straight at the
 * cursor, at full speed; within MOUSE_DEAD (of the picture's height) of the hero the stick rests. */
#define MOUSE_DEAD 0.03f
static uint8_t stick_value(float f) {
    const int v=(int)lroundf(f*127.5f+127.5f);
    return (uint8_t)(v<0 ? 0 : v>255 ? 255 : v);
}
static void mouse_steer(float u, float v, uint8_t *x, uint8_t *y) {
    const float dx=(u-0.5f)*16.f/9.f, dy=v-0.5f, d=sqrtf(dx*dx+dy*dy);
    if (d<MOUSE_DEAD) return;
    *x=stick_value(dx/d);
    *y=stick_value(dy/d);
}

/* Walking to the cursor, as on the PC. While the left button is held, the destination is the ground under the cursor
 * (the camera's ray from the cursor, met with the plane at the hero's height); after it is released the hero goes on
 * to the last one. The stick is pushed fully from the hero toward the destination, both projected to the screen (the
 * stick's directions are the screen's), so the camera's lag does not bend the path. The walk ends on arrival, when the
 * hero stops getting closer (a wall: the game's own movement slides along it, it does not find paths), or when the
 * keyboard or a gamepad moves the stick. Without the game's camera (menus, loading) the button steers from the
 * picture's centre (mouse_steer). Units: the game's world, the hero walks about 20 a second. */
#define WALK_ARRIVED 1.2f
#define WALK_STUCK_US 800000
static const RuntimeWorld *world_source;
void runtime_pad_set_world(const RuntimeWorld *world) { world_source=world; }
static MouseInput player1_mouse; /* this sample's mouse: the real one, or the pad file's */
static uint32_t player1_skills;  /* skill buttons from the keyboard, the mouse or the pad file (not a gamepad) */
static bool player1_stand;       /* Shift held: stand still */
/* Clicking an NPC, a gizmo (a chest, door, waypoint) or an item on the ground: the hero walks to it, following it as it
 * moves, and taps Cross within WALK_USE_RANGE of its radius. Hostile monsters are not picked (the console's own target
 * lock made attacking them unreliable): a click on one walks toward that spot. The cursor picks the actor whose body is
 * nearest on the screen: the line from its feet up to its height (NPCs about 7 units, gizmos 4, items 1), within
 * WALK_PICK of the picture's height.
 * Skills aim at the cursor while the hero is not walking to a click: a skill button from the keyboard or mouse turns the
 * stick AIM_PUSH toward the cursor (with a skill held, a push that small turns the hero without walking: 0.17 turned
 * and stayed, 0.53 walked; 01-research). Shift stands still, as on the PC: it ends the walk, aims the skills, and the
 * left button then attacks with Cross toward the cursor. */
#define AIM_PUSH 0.25f
#define AIM_BUTTONS (BTN_CROSS | BTN_SQUARE | BTN_TRIANGLE | BTN_CIRCLE | BTN_R1 | BTN_R2)
#define WALK_USE_RANGE 4.0f
#define WALK_PICK 0.035f
#define WALK_TAP_US 150000
static struct {
    bool active, was_down;
    uint32_t actor; /* 0: the ground */
    int actor_type;
    float target[3], best;
    uint64_t best_at, cross_until;
} walk;
static void walk_end(const char *why, const float hero[3]) {
    if (!walk.active) return;
    walk.active=false;
    walk.actor=0;
    if (hero) printf("Mouse: walk %s at (%.1f, %.1f), destination (%.1f, %.1f)\n",why,hero[0],hero[1],walk.target[0],
                     walk.target[1]);
    else printf("Mouse: walk %s\n",why);
}
/* World point -> picture fractions (u right, v down); false behind the camera. */
static bool project(const float view[16], const float proj[16], const float p[3], float *u, float *v) {
    float c[3];
    for (int k=0;k<3;++k) c[k]=p[0]*view[k]+p[1]*view[4+k]+p[2]*view[8+k]+view[12+k];
    if (c[2]>-0.01f) return false;
    *u=(c[0]*proj[0]/-c[2]+1.f)*0.5f;
    *v=(1.f-c[1]*proj[5]/-c[2])*0.5f;
    return true;
}
/* The ground under picture point (u, v): the camera ray met with the plane z = height. */
static bool ground_point(const float view[16], const float proj[16], float u, float v, float height, float out[3]) {
    const float d[3]={(2.f*u-1.f)/proj[0],(1.f-2.f*v)/proj[5],-1.f};
    float dir[3], eye[3];
    for (int i=0;i<3;++i) {
        dir[i]=d[0]*view[4*i]+d[1]*view[4*i+1]+d[2]*view[4*i+2];
        eye[i]=-(view[12]*view[4*i]+view[13]*view[4*i+1]+view[14]*view[4*i+2]);
    }
    if (dir[2]>-1e-4f) return false;
    const float s=(height-eye[2])/dir[2];
    if (s<=0) return false;
    for (int i=0;i<3;++i) out[i]=eye[i]+s*dir[i];
    return true;
}
static float segment_distance(float px, float py, float ax, float ay, float bx, float by) {
    const float vx=bx-ax, vy=by-ay, len2=vx*vx+vy*vy;
    float s=len2>0 ? ((px-ax)*vx+(py-ay)*vy)/len2 : 0.f;
    s=s<0 ? 0 : s>1 ? 1 : s;
    const float dx=px-(ax+s*vx), dy=py-(ay+s*vy);
    return sqrtf(dx*dx+dy*dy);
}
static bool pick_actor(const float view[16], const float proj[16], float u, float v, RuntimeActor *picked) {
    static RuntimeActor list[512];
    const int n=world_source->actors(list,512);
    float best=WALK_PICK;
    bool found=false;
    for (int i=0;i<n;++i) {
        const RuntimeActor *a=&list[i];
        const float height=a->type==ACTOR_MONSTER ? 7.f : a->type==ACTOR_GIZMO ? 4.f : 1.f;
        const float head[3]={a->position[0],a->position[1],a->position[2]+height};
        float fu, fv, hu, hv;
        if (a->type==ACTOR_MONSTER && !a->npc) continue;
        if (!project(view,proj,a->position,&fu,&fv) || !project(view,proj,head,&hu,&hv)) continue;
        const float k=16.f/9.f, distance=segment_distance(u*k,v,fu*k,fv,hu*k,hv);
        if (distance<best) { best=distance; *picked=*a; found=true; }
    }
    return found;
}
/* The stick AIM_PUSH from the hero toward the cursor, both on the screen. */
static void aim_at_cursor(PadData *d, const float view[16], const float proj[16], const float hero[3], float u, float v) {
    float hu, hv;
    if (!project(view,proj,hero,&hu,&hv)) return;
    const float sx=(u-hu)*16.f/9.f, sy=v-hv, length=sqrtf(sx*sx+sy*sy);
    if (length<1e-3f) return;
    d->left_x=stick_value(AIM_PUSH*sx/length);
    d->left_y=stick_value(AIM_PUSH*sy/length);
}
static void mouse_walk(PadData *d) {
    const MouseInput m=player1_mouse;
    const bool down=m.over && (m.buttons & SDL_BUTTON_LMASK) && dcpgpu_mouse_move();
    const bool pressed=down && !walk.was_down;
    walk.was_down=down;
    if (abs((int)d->left_x-128)>48 || abs((int)d->left_y-128)>48) { walk_end("taken over by the stick",NULL); return; }
    if (world_source && world_source->menu_open()) { walk_end("ended: a game menu is open",NULL); return; }
    float view[16], proj[16], hero[3];
    const bool camera=world_source && world_source->view(view,proj);
    if (!camera || !world_source->player(0,hero)) {
        walk_end(camera ? "ended: no hero" : "ended: no camera",NULL);
        if (down) mouse_steer(m.u,m.v,&d->left_x,&d->left_y);
        return;
    }
    const uint64_t now=now_us();
    if (now<walk.cross_until) d->buttons|=BTN_CROSS;
    if (player1_stand) {
        walk_end("ended: standing still",hero);
        if (down) d->buttons|=BTN_CROSS;
        if (m.over && (down || (player1_skills & AIM_BUTTONS))) aim_at_cursor(d,view,proj,hero,m.u,m.v);
        return;
    }
    RuntimeActor actor;
    if (pressed && pick_actor(view,proj,m.u,m.v,&actor)) {
        walk_end("replaced",NULL);
        walk.active=true;
        walk.actor=actor.id;
        walk.actor_type=actor.type;
        walk.best=1e30f;
        walk.best_at=now;
        printf("Mouse: walk from (%.1f, %.1f) to actor %#x (type %d) at (%.1f, %.1f)\n",hero[0],hero[1],actor.id,
               actor.type,actor.position[0],actor.position[1]);
    }
    float ground[3];
    if (down && !walk.actor && ground_point(view,proj,m.u,m.v,hero[2],ground)) {
        memcpy(walk.target,ground,sizeof(ground));
        if (!walk.active) {
            walk.best=1e30f;
            printf("Mouse: walk from (%.1f, %.1f) to (%.1f, %.1f)\n",hero[0],hero[1],ground[0],ground[1]);
        }
        walk.active=true;
        walk.best_at=now; /* held: never stuck while the cursor leads */
    }
    if (!walk.active) {
        if (m.over && (player1_skills & AIM_BUTTONS)) aim_at_cursor(d,view,proj,hero,m.u,m.v);
        return;
    }
    float arrive=WALK_ARRIVED;
    if (walk.actor) {
        if (!world_source->actor(walk.actor,&actor)) { walk_end("ended: the actor is gone",hero); return; }
        memcpy(walk.target,actor.position,sizeof(walk.target));
        arrive=actor.radius+WALK_USE_RANGE;
    }
    const float dx=walk.target[0]-hero[0], dy=walk.target[1]-hero[1], distance=sqrtf(dx*dx+dy*dy);
    if (distance<arrive) {
        if (walk.actor) {
            if (!walk.cross_until || now>=walk.cross_until+WALK_TAP_US) {
                walk.cross_until=now+WALK_TAP_US;
                d->buttons|=BTN_CROSS;
                printf("Mouse: used actor %#x\n",walk.actor);
                walk_end("arrived",hero);
            }
            return;
        }
        if (!down) walk_end("arrived",hero);
        return;
    }
    if (distance<walk.best-0.25f) { walk.best=distance; walk.best_at=now; }
    else if (now-walk.best_at>WALK_STUCK_US && !down) { walk_end("stopped: no closer",hero); return; }
    float hu, hv, tu, tv;
    if (!project(view,proj,hero,&hu,&hv) || !project(view,proj,walk.target,&tu,&tv)) return;
    const float sx=(tu-hu)*16.f/9.f, sy=tv-hv, length=sqrtf(sx*sx+sy*sy);
    if (length<1e-4f) return;
    d->left_x=stick_value(sx/length);
    d->left_y=stick_value(sy/length);
}

/* Player 1 is always connected: the keyboard stands in for a missing gamepad. */
static bool slot_connected(int slot) { return slot==0 || slots[slot].gamepad; }
static void sample_host(int slot, PadData *d) {
    memset(d,0,sizeof(*d));
    d->left_x=d->left_y=d->right_x=d->right_y=128;
    d->orientation[3]=1.0f;
    d->timestamp=now_us();
    refresh_gamepads();
    SDL_Gamepad *g=slots[slot].gamepad;
    d->connected=slot_connected(slot);
    d->connected_count=slots[slot].connected_count ? slots[slot].connected_count : d->connected;
    if (slot==0) {
        player1_mouse=(MouseInput){0};
        player1_skills=0;
        player1_stand=false;
    }
    if (dcpgpu_overlay_captures_input() || android_touch.drawer_open) return; /* settings menu / drawer open: neutral input */
    const bool *k=slot==0 && SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetKeyboardState(NULL) : NULL;
    load_button_maps();
    if (g) {
        for (size_t i=0;i<pad_map.count;++i)
            if (SDL_GetGamepadButton(g,(SDL_GamepadButton)pad_map.entries[i].source)) d->buttons|=pad_map.entries[i].ps;
        const uint32_t mapped=d->buttons;
        d->left_x=axis(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFTX)); d->left_y=axis(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFTY));
        d->right_x=axis(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHTX)); d->right_y=axis(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHTY));
        d->l2=trigger(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFT_TRIGGER)); d->r2=trigger(SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        if (d->l2>30) d->buttons|=BTN_L2;
        if (d->r2>30) d->buttons|=BTN_R2;
        if (android_touch.pad_remap_active) {
            d->buttons = remap_physical_buttons(d->buttons);
            if (!(d->buttons & BTN_L2)) d->l2 = 0;
            else if (d->l2 < 31) d->l2 = 255;
            if (!(d->buttons & BTN_R2)) d->r2 = 0;
            else if (d->r2 < 31) d->r2 = 255;
        } else {
            if (mapped & BTN_L2) d->l2=255;
            if (mapped & BTN_R2) d->r2=255;
        }
        if (SDL_GetNumGamepadTouchpads(g)>0) {
            const int fingers=SDL_GetNumGamepadTouchpadFingers(g,0);
            for (int finger=0;finger<fingers && d->touch_count<2;++finger) {
                bool down=false;
                float x=0, y=0;
                if (SDL_GetGamepadTouchpadFinger(g,0,finger,&down,&x,&y,NULL) && down) {
                    d->touches[d->touch_count++]=(PadTouch){.x=touch_axis(x,1919),
                        .y=touch_axis(y,942),.id=(uint8_t)finger};
                }
            }
        }
        // Back/Select on pads without a touch surface is a left-side click.
        if ((d->buttons & BTN_TOUCHPAD) && !d->touch_count) touch_click(d,0);
    }
    /* The keyboard works with or without a gamepad: its buttons add to the pad's, and a stick
     * follows the keys only while one of them is held. Skip on Steam Deck controller so Steam's
     * Desktop Mode bindings (Left Stick -> arrow keys -> camera, L2/R2 -> mouse clicks, A/Y ->
     * Return/Space) never double-drive camera or buttons alongside native HIDAPI gamepad input. */
    if (!k || suppress_desktop_kb_mouse(g)) return;
    const MouseInput mouse=mouse_input();
    for (size_t i=0;i<key_map.count;++i)
        if (source_down(k,mouse.buttons,key_map.entries[i].source)) player1_skills|=key_map.entries[i].ps;
    d->buttons|=player1_skills;
    player1_skills&=AIM_BUTTONS;
    player1_stand=k[SDL_SCANCODE_LSHIFT] || k[SDL_SCANCODE_RSHIFT];
    if (k[SDL_SCANCODE_TAB]) touch_click(d,0);
    if ((d->buttons & BTN_TOUCHPAD) && !d->touch_count) touch_click(d,0); /* a remapped touchpad key */
    if (k[SDL_SCANCODE_BACKSPACE]) touch_click(d,1);
    if (d->buttons & BTN_L2) d->l2=255;
    if (d->buttons & BTN_R2) d->r2=255;
    key_axis(&d->left_x,k[SDL_SCANCODE_A],k[SDL_SCANCODE_D]);
    key_axis(&d->left_y,k[SDL_SCANCODE_W],k[SDL_SCANCODE_S]);
    key_axis(&d->right_x,k[SDL_SCANCODE_LEFT],k[SDL_SCANCODE_RIGHT]);
    key_axis(&d->right_y,k[SDL_SCANCODE_UP],k[SDL_SCANCODE_DOWN]);
    player1_mouse=mouse;
}

/* DCP_PAD_FILE=<file>: scripted input for automated runs. The file holds whitespace-separated
 * tokens, re-read when it changes: button names (cross circle square triangle l1 r1 l2 r2 l3 r3
 * options touchpad touchpad_left touchpad_right up down left right) are held while listed;
 * touchpad defaults to a left-side click; lx= ly= rx= ry= (0..255) override
 * the sticks; mouse_left, mouse_right, mouse_middle hold mouse buttons, with the cursor at mx= my=
 * (thousandths of the picture's width and height; default the centre; with a position given, skill
 * buttons aim at it as the keyboard's do); shift holds Shift. An empty file releases everything. */
static struct {
    uint32_t buttons;
    int stick[4], touch_side;
    SDL_MouseButtonFlags mouse;
    int mx, my;
    bool cursor, shift; /* a cursor position was given; Shift held */
} injected={0,{-1,-1,-1,-1},-1,0,500,500,false,false};
static int replay_armed;      /* 1 while a DCP_PAD_REPLAY recording plays, 2 once it ended */
static uint64_t replay_start; /* 0: (re)start at the next sample */
static void read_inject(void) {
    static const char *path; static int checked; static uint64_t last_check; static struct timespec mtime;
    if (!checked) { path=getenv("DCP_PAD_FILE"); checked=1; }
    if (!path || !*path) return;
    uint64_t now=now_us();
    if (now-last_check<20000) return;
    last_check=now;
    struct stat st;
    if (stat(path,&st)!=0) return;
#ifdef _WIN32
    /* Whole-second mtimes: the size tells two edits within a second apart. */
    if (st.st_mtime==mtime.tv_sec && st.st_size==mtime.tv_nsec) return;
    mtime=(struct timespec){st.st_mtime,(long)st.st_size};
#else
#ifdef __APPLE__
    if (st.st_mtimespec.tv_sec==mtime.tv_sec && st.st_mtimespec.tv_nsec==mtime.tv_nsec) return;
    mtime=st.st_mtimespec;
#else
    if (st.st_mtim.tv_sec==mtime.tv_sec && st.st_mtim.tv_nsec==mtime.tv_nsec) return;
    mtime=st.st_mtim;
#endif
#endif
    FILE *f=fopen(path,"r");
    if (!f) return;
    static const char *sticks[]={"lx=","ly=","rx=","ry="};
    injected.buttons=0;
    injected.touch_side=-1;
    injected.mouse=0;
    injected.mx=injected.my=500;
    injected.shift=injected.cursor=false;
    for (int i=0;i<4;++i) injected.stick[i]=-1;
    char token[64];
    while (fscanf(f,"%63s",token)==1) {
        if (!strcmp(token,"replay") && replay_armed!=1) { replay_armed=1; replay_start=0; } /* DCP_PAD_REPLAY */
        if (!strcmp(token,"touchpad_left") || !strcmp(token,"touchpad_right")) {
            injected.buttons|=BTN_TOUCHPAD;
            injected.touch_side=!strcmp(token,"touchpad_right");
        }
        for (size_t i=0;i<sizeof(ps_names)/sizeof(*ps_names);++i) if (!strcmp(token,ps_names[i].name)) injected.buttons|=ps_names[i].ps;
        for (int i=0;i<4;++i) if (!strncmp(token,sticks[i],3)) { int v=atoi(token+3); injected.stick[i]=v<0 ? 0 : v>255 ? 255 : v; }
        if (!strcmp(token,"mouse_left")) injected.mouse|=SDL_BUTTON_LMASK;
        if (!strcmp(token,"mouse_right")) injected.mouse|=SDL_BUTTON_RMASK;
        if (!strcmp(token,"mouse_middle")) injected.mouse|=SDL_BUTTON_MMASK;
        if (!strcmp(token,"shift")) injected.shift=true;
        if (!strncmp(token,"mx=",3)) { injected.mx=atoi(token+3); injected.cursor=true; }
        if (!strncmp(token,"my=",3)) { injected.my=atoi(token+3); injected.cursor=true; }
    }
    fclose(f);
    printf("Runtime: pad file: buttons 0x%x sticks %d %d %d %d mouse 0x%x at %d,%d\n",injected.buttons,
           injected.stick[0],injected.stick[1],injected.stick[2],injected.stick[3],(unsigned)injected.mouse,
           injected.mx,injected.my);
}
/* DCP_PAD_RECORD=<file>: F9 starts and stops recording the pad state (gamepad or keyboard) with
 * the time since F9; DCP_PAD_REPLAY=<file> plays such a recording back, started by the token
 * "replay" in DCP_PAD_FILE (scripted tests repeat a route the player ran once). Lines: ms buttons
 * lx ly rx ry l2 r2, written when the state changes. */
typedef struct { uint32_t ms, buttons; uint8_t axes[4], l2, r2; } PadSample;
static FILE *record_file;
static uint64_t record_start;
static PadSample record_last;
static void record_sample(const PadData *d) {
    static const char *path; static int checked, f9_was_down;
    if (!checked) { path=getenv("DCP_PAD_RECORD"); checked=1; }
    if (!path || !*path || !sdl_ready) return;
    const bool *k=SDL_GetKeyboardState(NULL);
    const int f9=k && k[SDL_SCANCODE_F9];
    if (f9 && !f9_was_down) {
        if (record_file) {
            fclose(record_file); record_file=NULL;
            printf("Runtime: pad recording stopped (%s)\n",path);
        } else if ((record_file=fopen(path,"w"))) {
            record_start=now_us();
            memset(&record_last,0xff,sizeof(record_last));
            printf("Runtime: pad recording started (%s, F9 stops)\n",path);
        }
    }
    f9_was_down=f9;
    if (!record_file) return;
    PadSample s={(uint32_t)((now_us()-record_start)/1000),d->buttons,
                 {d->left_x,d->left_y,d->right_x,d->right_y},d->l2,d->r2};
    if (s.buttons==record_last.buttons && !memcmp(s.axes,record_last.axes,4) &&
        s.l2==record_last.l2 && s.r2==record_last.r2) return;
    record_last=s;
    fprintf(record_file,"%u %u %u %u %u %u %u %u\n",s.ms,s.buttons,s.axes[0],s.axes[1],s.axes[2],
            s.axes[3],s.l2,s.r2);
    fflush(record_file);
}
static PadSample *replay; static size_t replay_count, replay_next;
static void replay_sample(PadData *d) {
    if (!replay_armed) return;
    if (!replay_start) {
        static int loaded;
        if (!loaded) {
            loaded=1;
            const char *path=getenv("DCP_PAD_REPLAY");
            FILE *f=path ? fopen(path,"r") : NULL;
            PadSample s; unsigned v[8]; size_t cap=0;
            while (f && fscanf(f,"%u %u %u %u %u %u %u %u",&v[0],&v[1],&v[2],&v[3],&v[4],&v[5],&v[6],&v[7])==8) {
                s=(PadSample){v[0],v[1],{(uint8_t)v[2],(uint8_t)v[3],(uint8_t)v[4],(uint8_t)v[5]},(uint8_t)v[6],(uint8_t)v[7]};
                if (replay_count==cap && !(replay=realloc(replay,(cap=cap ? cap*2 : 1024)*sizeof(*replay)))) break;
                replay[replay_count++]=s;
            }
            if (f) fclose(f);
            printf("Runtime: pad replay of %zu samples from %s\n",replay_count,path ? path : "(unset)");
        }
        replay_start=now_us();
        replay_next=0;
    }
    const uint32_t ms=(uint32_t)((now_us()-replay_start)/1000);
    while (replay_next<replay_count && replay[replay_next].ms<=ms) ++replay_next;
    if (!replay_next) return;
    if (replay_next==replay_count && ms>replay[replay_count-1].ms+500) {
        if (replay_armed==1) { puts("Runtime: pad replay finished"); replay_armed=2; }
        return;
    }
    const PadSample *s=&replay[replay_next-1];
    d->buttons=s->buttons;
    d->left_x=s->axes[0]; d->left_y=s->axes[1]; d->right_x=s->axes[2]; d->right_y=s->axes[3];
    d->l2=s->l2; d->r2=s->r2;
}
/* Buttons of player 1's gamepad and keyboard as mapped, even while the overlay holds the game neutral. */
static uint32_t host_buttons(void) {
    uint32_t buttons=0;
    load_button_maps();
    refresh_gamepads();
    SDL_Gamepad *g=slots[0].gamepad;
    if (g) for (size_t i=0;i<pad_map.count;++i)
        if (SDL_GetGamepadButton(g,(SDL_GamepadButton)pad_map.entries[i].source)) buttons|=pad_map.entries[i].ps;
    const bool *k=SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetKeyboardState(NULL) : NULL;
    if (k && !suppress_desktop_kb_mouse(g)) {
        const SDL_MouseButtonFlags mouse=mouse_input().buttons;
        for (size_t i=0;i<key_map.count;++i) if (source_down(k,mouse,key_map.entries[i].source)) buttons|=key_map.entries[i].ps;
    }
    return buttons;
}
/* Buttons for the port's save list (sceSaveDataDialog), polled by the overlay every frame while
 * it is open: the game stops reading the pad during the dialog. Gamepad and keyboard as mapped,
 * scripted input, and the left stick as up/down. */
static uint32_t list_buttons(void) {
    pthread_mutex_lock(&lock);
    read_inject();
    uint32_t buttons=host_buttons()|injected.buttons|(android_touch.drawer_open ? 0u : android_touch.buttons);
    SDL_Gamepad *g=slots[0].gamepad;
    if (g) {
        const int y=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFTY);
        if (y<-16000) buttons|=BTN_UP;
        else if (y>16000) buttons|=BTN_DOWN;
    }
    if (injected.stick[1]>=0 && injected.stick[1]<64) buttons|=BTN_UP;
    else if (injected.stick[1]>192) buttons|=BTN_DOWN;
    pthread_mutex_unlock(&lock);
    return buttons;
}
static void sample_player1_scripts(PadData *d) {
    record_sample(d);
    read_inject();
    replay_sample(d);
    d->buttons|=injected.buttons;
    if (injected.touch_side>=0) touch_click(d,injected.touch_side);
    else if ((d->buttons & BTN_TOUCHPAD) && !d->touch_count) touch_click(d,0);
    if (injected.buttons & BTN_L2) d->l2=255;
    if (injected.buttons & BTN_R2) d->r2=255;
    uint8_t *axes[4]={&d->left_x,&d->left_y,&d->right_x,&d->right_y};
    for (int i=0;i<4;++i) if (injected.stick[i]>=0) *axes[i]=(uint8_t)injected.stick[i];
    for (size_t i=0;injected.mouse && i<key_map.count;++i)
        if (key_map.entries[i].source>=MOUSE_SOURCE && (injected.mouse & SDL_BUTTON_MASK(key_map.entries[i].source-MOUSE_SOURCE))) {
            d->buttons|=key_map.entries[i].ps;
            player1_skills|=key_map.entries[i].ps & AIM_BUTTONS;
        }
    if (injected.mouse || injected.cursor)
        player1_mouse=(MouseInput){true,(float)injected.mx/1000.f,(float)injected.my/1000.f,injected.mouse};
    if (injected.cursor) player1_skills|=injected.buttons & AIM_BUTTONS;
    player1_stand|=injected.shift;
}

static void sample(int slot, PadData *d) {
    PadSlot *s=&slots[slot];
    sample_host(slot,d);
    /* After the menu or the text dialog closes, buttons still held (the Cross that accepted a
     * name) stay hidden until released: the game would take them as a new press. */
    if (dcpgpu_overlay_captures_input() || android_touch.drawer_open) { s->hold_after_capture=1; walk_end("ended: menu open",NULL); return; }
    if (slot==0) {
        if (android_touch.buttons || android_touch.left_active || android_touch.right_active ||
            android_touch.l2 || android_touch.r2) {
            d->buttons |= android_touch.buttons;
            if (android_touch.l2 > d->l2) d->l2 = android_touch.l2;
            if (android_touch.r2 > d->r2) d->r2 = android_touch.r2;
            if (android_touch.buttons & BTN_L2) d->l2 = 255;
            if (android_touch.buttons & BTN_R2) d->r2 = 255;
            if ((android_touch.buttons & BTN_TOUCHPAD) && !d->touch_count) touch_click(d, 0);
            if (android_touch.left_active) { d->left_x = android_touch.lx; d->left_y = android_touch.ly; }
            if (android_touch.right_active) { d->right_x = android_touch.rx; d->right_y = android_touch.ry; }
        }
        sample_player1_scripts(d);
        mouse_walk(d);
    }
    if (s->hold_after_capture) {
        if (d->buttons) d->buttons=0;
        else s->hold_after_capture=0;
    }
}

static ABI int32_t pad_init(void) {
    pthread_mutex_lock(&lock); initialized=1; pthread_mutex_unlock(&lock);
    dcpgpu_choice_set_input(list_buttons);
    return 0;
}
/* The slot of an open pad handle, or -1. */
static int open_slot(int32_t handle) { return handle>=1 && handle<=MAX_PADS && slots[handle-1].opened ? handle-1 : -1; }
static ABI int32_t pad_open(int32_t user, int32_t type, int32_t index, const void *param) {
    (void)param;
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (type!=0 && type!=2) return ERR_INVALID_ARG; /* standard / special port */
    if (index) return ERR_INVALID_ARG;
    const int player=runtime_user_player(user);
    if (!player) return ERR_USER_NOT_LOGIN;
    pthread_mutex_lock(&lock);
    PadSlot *s=&slots[player-1];
    const bool already=s->opened;
    if (!already) { s->opened=true; s->user=user; }
    pthread_mutex_unlock(&lock);
    if (already) return ERR_ALREADY_OPENED;
    printf("Runtime: pad %d opened for user %d (%s)\n",player,user,player==1 ? "SDL gamepad or keyboard" : "SDL gamepad");
    return player;
}
static ABI int32_t pad_close(int32_t handle) {
    const int slot=open_slot(handle);
    if (slot<0) return ERR_INVALID_HANDLE;
    slots[slot].opened=false; return 0;
}
static ABI int32_t pad_read_state(int32_t handle, PadData *data) {
    const int slot=open_slot(handle);
    if (slot<0) return ERR_INVALID_HANDLE;
    if (!data) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    sample(slot,data); ++reads;
    pthread_mutex_unlock(&lock);
    return 0;
}
/* Buffered read: the port samples once per call, so one entry is returned. */
static ABI int32_t pad_read(int32_t handle, PadData *data, int32_t count) {
    if (open_slot(handle)<0) return ERR_INVALID_HANDLE;
    if (!data || count<1 || count>64) return ERR_INVALID_ARG;
    pad_read_state(handle,data);
    return 1;
}
static ABI int32_t pad_info(int32_t handle, ControllerInfo *info) {
    const int slot=open_slot(handle);
    if (slot<0) return ERR_INVALID_HANDLE;
    if (!info) return ERR_INVALID_ARG;
    memset(info,0,sizeof(*info));
    info->pixel_density=44.86f; info->resolution_x=1920; info->resolution_y=943;
    info->dead_zone_left=info->dead_zone_right=2;
    info->connection_type=0; info->device_class=0;
    pthread_mutex_lock(&lock);
    refresh_gamepads();
    info->connected=slot_connected(slot);
    info->connected_count=slots[slot].connected_count ? slots[slot].connected_count : info->connected;
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_vibration(int32_t handle, const uint8_t *param) {
    const int slot=open_slot(handle);
    if (slot<0) return ERR_INVALID_HANDLE;
    if (!param) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    refresh_gamepads();
    SDL_Gamepad *g=slots[slot].gamepad;
    const bool sent=android_touch.vibration_enabled && g && SDL_RumbleGamepad(g,(uint16_t)(param[0]*257),(uint16_t)(param[1]*257),1000);
    ++vibrations;
    if (param[0] || param[1]) ++vibrations_on;
    static int logged;
    if ((param[0] || param[1]) && logged<8) {
        ++logged;
        printf("Runtime: vibration on pad %d: large %u small %u -> %s%s\n",slot+1,param[0],param[1],
               !g ? "no gamepad" : sent ? "sent" : "refused: ",g && !sent ? SDL_GetError() : "");
    }
    pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t pad_ok_handle(int32_t handle) { return open_slot(handle)>=0 ? 0 : ERR_INVALID_HANDLE; }
static ABI int32_t pad_ok_handle_flag(int32_t handle, uint8_t flag) { (void)flag; return pad_ok_handle(handle); }

/* The game colours each player's light bar (a DualSense or DualShock 4; other pads have none, which SDL reports). */
static ABI int32_t pad_light_bar(int32_t handle, const uint8_t *rgb) {
    const int slot=open_slot(handle);
    if (slot<0) return ERR_INVALID_HANDLE;
    if (!rgb) return ERR_INVALID_ARG;
    pthread_mutex_lock(&lock);
    refresh_gamepads();
    SDL_Gamepad *g=slots[slot].gamepad;
    const bool set=g && SDL_SetGamepadLED(g,rgb[0],rgb[1],rgb[2]);
    static int logged;
    if (logged<8) {
        ++logged;
        printf("Runtime: light bar of pad %d: %02x%02x%02x -> %s\n",slot+1,rgb[0],rgb[1],rgb[2],
               !g ? "no gamepad" : set ? "set" : "not supported");
    }
    pthread_mutex_unlock(&lock);
    return 0;
}
/* The PS4's own player colours: blue, red, green, pink. */
static ABI int32_t pad_reset_light_bar(int32_t handle) {
    static const uint8_t colours[MAX_PADS][3]={{0x00,0x00,0xff},{0xff,0x00,0x00},{0x00,0xff,0x00},{0xff,0x00,0xff}};
    const int slot=open_slot(handle);
    return slot<0 ? ERR_INVALID_HANDLE : pad_light_bar(handle,colours[slot]);
}
/* scePadGetHandle: the handle scePadOpen returned for this user's standard port. */
static ABI int32_t pad_get_handle(int32_t user, int32_t type, int32_t index) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if ((type!=0 && type!=2) || index) return ERR_INVALID_ARG;
    int32_t handle=ERR_NO_HANDLE;
    pthread_mutex_lock(&lock);
    for (int i=0;i<MAX_PADS;++i) if (slots[i].opened && slots[i].user==user) handle=i+1;
    pthread_mutex_unlock(&lock);
    return handle;
}
static const RuntimeExport exports[]={
    {"scePadGetHandle",pad_get_handle},
    {"scePadSetLightBar",pad_light_bar}, {"scePadResetLightBar",pad_reset_light_bar},
    {"scePadInit",pad_init}, {"scePadOpen",pad_open}, {"scePadClose",pad_close},
    {"scePadReadState",pad_read_state}, {"scePadRead",pad_read},
    {"scePadGetControllerInformation",pad_info}, {"scePadSetVibration",pad_vibration},
    {"scePadResetOrientation",pad_ok_handle},
    {"scePadSetAngularVelocityDeadbandState",pad_ok_handle_flag}, {"scePadSetTiltCorrectionState",pad_ok_handle_flag},
    {"scePadSetMotionSensorState",pad_ok_handle_flag},
};
uintptr_t runtime_pad_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_pad_report(void) {
    printf("Runtime: pad reads=%zu, vibration calls=%zu (%zu with a motor on)",reads,vibrations,vibrations_on);
    for (int i=0;i<MAX_PADS;++i) printf(", gamepad %d=%s",i+1,slots[i].gamepad ? SDL_GetGamepadName(slots[i].gamepad) : "none");
    putchar('\n');
}
