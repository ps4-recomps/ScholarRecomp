#include "controllers.h"

#include <SDL3/SDL.h>
#include <cstdio>

#include "dcp_launcher.h"
#include "settings.h"
#include "utf8.h"

namespace dcp {

std::string_view ControllerKey(std::string_view value) {
    return value.substr(0, value.find(' '));
}

std::string_view ControllerName(std::string_view value) {
    const size_t space = value.find(' ');
    return space == std::string_view::npos ? std::string_view() : value.substr(space + 1);
}

void AssignController(PlayerControllers& players, int player, const std::string& value) {
    if (player < 0 || player >= kMaxPlayers) {
        return;
    }
    const std::string_view key = ControllerKey(value);
    for (int other = 0; other < kMaxPlayers; ++other) {
        if (other != player && !key.empty() && ControllerKey(players[other]) == key) {
            players[other] = players[player];
        }
    }
    players[player] = value;
}

} // namespace dcp

extern "C" void dcp_controller_bindings(const char* settings_file, char (*players)[DCP_CONTROLLER_VALUE_SIZE]) {
    using namespace dcp;
    const LauncherSettings settings(PathFromUtf8(settings_file ? settings_file : ""));
    for (int i = 0; i < kMaxPlayers; ++i) {
        std::snprintf(players[i], DCP_CONTROLLER_VALUE_SIZE, "%s", settings.Get(kPlayerControllerKeys[i]).c_str());
    }
}

extern "C" int dcp_save_controller_binding(const char* settings_file, int player, const char* value) {
    using namespace dcp;
    if (!settings_file || player < 0 || player >= kMaxPlayers) {
        return 0;
    }
    LauncherSettings settings(PathFromUtf8(settings_file));
    return settings.SaveNow({{std::string(kPlayerControllerKeys[player]), value ? value : ""}});
}

extern "C" void dcp_controller_key(SDL_Gamepad* gamepad, char* out, size_t size) {
    if (!size) {
        return;
    }
    const char* serial = SDL_GetGamepadSerial(gamepad);
    if (serial && *serial) {
        size_t n = static_cast<size_t>(std::snprintf(out, size, "serial:"));
        for (const char* c = serial; *c && n + 1 < size; ++c) {
            if (*c != ' ' && *c != '=') { // one word, and nothing the settings file would split on
                out[n++] = *c;
            }
        }
        out[n] = 0;
        return;
    }
    char guid[33];
    SDL_GUIDToString(SDL_GetJoystickGUID(SDL_GetGamepadJoystick(gamepad)), guid, sizeof(guid));
    std::snprintf(out, size, "guid:%s", guid);
}
