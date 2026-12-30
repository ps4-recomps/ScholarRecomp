#include "game_profile.h"

#include <string_view>

namespace dcp {
namespace {

// Dark Souls II: Scholar of the First Sin (PS4, Europe) CUSA01589: base 1.00 and update 1.02 (docs/hashes.md).
constexpr PackageLayer kEu100Layers[] = {{"01.00", "01.00", false}};
constexpr PackageLayer kEu102Layers[] = {{"01.00", "01.00", false}, {"01.02", "01.00", true}};

constexpr GameBuild kGameBuilds[] = {
    {
        "CUSA01589",
        "EP0700-CUSA01589_00-DARKSOULS2000003",
        "1.02",
        "CUSA01589-1.02",
        "e3253f2425ded964c9308911ae019157a4686a19a4ca984d7dca6a27380607ce",
        nullptr,
        {},
        "CUSA01589 1.02 Europe",
        "Europe",
        kEu102Layers,
        {},
    },
    {
        "CUSA01589",
        "EP0700-CUSA01589_00-DARKSOULS2000003",
        "1.00",
        "CUSA01589-1.00",
        "2c7a903583e724268829c65c456db3ea48d3fdc8089eeb59c68716caf3806f4a",
        nullptr,
        {},
        "CUSA01589 1.00 Europe",
        "Europe",
        kEu100Layers,
        {},
    },
};

bool SameLayer(const PackageLayer& a, const PackageLayer& b) {
    return std::string_view(a.app_ver) == b.app_ver && std::string_view(a.sfo_version) == b.sfo_version &&
           a.update == b.update;
}

} // namespace

std::span<const GameBuild> SupportedBuilds() {
    return kGameBuilds;
}

const PackageLayer& FinishedLayer(const GameBuild& build) {
    return build.layers.back();
}

const GameBuild* BaseBuildOf(const GameBuild& build, std::span<const GameBuild> builds) {
    if (build.layers.size() < 2) {
        return nullptr;
    }
    for (const GameBuild& candidate : builds) {
        if (std::string_view(candidate.title_id) == build.title_id && candidate.layers.size() == 1 &&
            SameLayer(candidate.layers.front(), build.layers.front())) {
            return &candidate;
        }
    }
    return nullptr;
}

std::string SupportedBuildsText() {
    const std::span<const GameBuild> builds = SupportedBuilds();
    std::string text;
    for (size_t i = 0; i < builds.size(); ++i) {
        if (i > 0) {
            text += i + 1 == builds.size() ? " and " : ", ";
        }
        text += builds[i].label;
    }
    return text;
}

} // namespace dcp
