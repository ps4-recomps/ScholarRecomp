// Local co-op: the controller each player uses, kept in d3.ini (player<N>_controller = "<key> <name>"). The game
// (src/runtime_pad.c) gives a controller its player's pad and remembers new controllers there; the Controls page
// changes them. The key is "serial:<serial>" when SDL reports one (a DualSense has it), else "guid:<SDL GUID>".
#pragma once

#include <array>
#include <string>
#include <string_view>

namespace dcp {

inline constexpr int kMaxPlayers = 4;
inline constexpr std::string_view kPlayerControllerKeys[kMaxPlayers] = {
    "player1_controller", "player2_controller", "player3_controller", "player4_controller"};

using PlayerControllers = std::array<std::string, kMaxPlayers>;

// The key part of a player<N>_controller value (before the first space); empty for none.
std::string_view ControllerKey(std::string_view value);
// The name part, as SDL named the controller when it was remembered.
std::string_view ControllerName(std::string_view value);

// Gives `player` (0-based) the controller `value` ("" for none). A player that had the same controller gets this
// player's old one, so no controller has two players.
void AssignController(PlayerControllers& players, int player, const std::string& value);

} // namespace dcp
