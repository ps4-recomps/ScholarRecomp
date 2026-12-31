// Run with the path to the owner's prepared CUSA01589 1.02 directory.
// This test only reads the local files, and does not execute guest code.
#include "vonline_invaders.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>
#include <zlib.h>

#define CHECK(test)                                                                                        \
    do {                                                                                                   \
        if (!(test)) {                                                                                     \
            std::fprintf(stderr, "Line %d: %s\n", __LINE__, #test);                                        \
            std::exit(1);                                                                                  \
        }                                                                                                  \
    } while (0)
using Bytes = std::vector<uint8_t>;

static Bytes read_file(const std::string& path) {
    auto f = invader_open(path.c_str());
    CHECK(f.bytes && f.size);
    Bytes b(f.bytes, f.bytes + f.size);
    std::free(f.bytes);
    return b;
}

static unsigned get(const Bytes& b, size_t p) {
    uint32_t v;
    CHECK(p + 4 <= b.size());
    std::memcpy(&v, b.data() + p, sizeof(v));
    return v;
}

static void check_roster() {
    const auto dcx = read_file("regulation.bnd.dcx");
    CHECK(dcx.size() == invader_size("/app0/regulation.bnd.dcx"));
    uLongf raw = __builtin_bswap32(get(dcx, 28));
    Bytes data(raw);
    CHECK(uncompress(data.data(), &raw, dcx.data() + 76, dcx.size() - 76) == Z_OK);
    CHECK(raw == data.size());
    std::set<std::array<unsigned, 6>> equipment;
    for (unsigned index : {85u, 164u}) {
        unsigned bnd = 64 + index * 24;
        unsigned param = get(data, bnd + 16);
        unsigned n = get(data, param + 8) >> 16;
        CHECK(n == (index == 85 ? 976 : 117) + 60);
        for (unsigned j = 0; j < 60; ++j) {
            unsigned p = param + 64 + (n - 60 + j) * 24;
            unsigned row = param + get(data, p + 8);
            if (index == 85) {
                CHECK(get(data, p) == 900000 + j);
                CHECK(get(data, row + 16) == 8981 + j && get(data, row + 348) == 8981 + j);
            } else {
                CHECK(get(data, p) == 8981 + j);
                equipment.insert({get(data, row + 108), get(data, row + 120), get(data, row + 132),
                                  get(data, row + 136), get(data, row + 140), get(data, row + 144)});
            }
        }
    }
    CHECK(equipment.size() == 60);

    std::set<std::string> english;
    for (auto locale : {"english", "chinese", "french", "germany", "italian", "japanese", "korean",
                        "neutralspanish", "polish", "portuguese", "russian", "spanish"}) {
        const auto path = std::string("menu/text/") + locale + "/npcmenu.fmg";
        if (!invader_size(path.c_str())) continue;
        auto f = read_file(path);
        CHECK(get(f, 4) == f.size() && get(f, 16) == 881);
        std::set<std::string> names;
        for (unsigned j = 0; j < 60; ++j) {
            unsigned off = get(f, get(f, 20) + 4 * (681 + j));
            std::string name;
            while (f.at(off)) {
                name += char(f.at(off));
                CHECK(f.at(off + 1) == 0);
                off += 2;
            }
            CHECK(!name.empty());
            names.insert(name);
        }
        CHECK(names.size() == 60);
        if (english.empty()) english = names;
        CHECK(names == english);
    }
    CHECK(english.size() == 60);
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    invader_configure(argv[1], 0);
    CHECK(!invader_size("regulation.bnd.dcx"));
    CHECK(!invader_open("/app0/ezstate/event_m10_16_00_00.esd").bytes);
    invader_configure(argv[1], 100);
    check_roster();
    CHECK(!invader_open("/savedata0/regulation.bnd.dcx").bytes);
    CHECK(!invader_open("/app0/ezstate/event_m10_15_00_00.esd").bytes);
    CHECK(!invader_open("/app0/param/generatorregistparam_m10_18_00_00.param").bytes);
    struct Map {
        const char* name;
        unsigned entry, finish, zones;
    };
    const Map maps[] = {
        {"10_10", 114100, 27960, 4}, {"10_14", 142724, 40616, 4}, {"10_16", 171012, 49264, 3},
        {"10_17", 98212, 27168, 6},  {"10_19", 134132, 31016, 2}, {"10_23", 103340, 30560, 1},
        {"10_25", 137100, 44256, 1}, {"10_27", 83852, 18512, 3},  {"10_32", 103012, 33992, 2},
        {"20_11", 78596, 18680, 3},  {"20_21", 153484, 37904, 3}, {"20_24", 133508, 38080, 2},
        {"50_35", 199308, 45400, 5}, {"50_36", 245340, 72664, 3}, {"50_37", 271196, 82280, 3},
    };
    constexpr unsigned generators[] = {923, 926, 932, 935, 941, 944, 947, 950,
                                       956, 965, 968, 971, 974, 977, 980};
    static_assert(std::size(generators) == std::size(maps));
    for (unsigned i = 0; i < std::size(maps); ++i) {
        const auto& m = maps[i];
        auto stem = std::string(m.name) + "_00_00";
        const auto gen = read_file("param/generatorparam_m" + stem + ".param");
        unsigned row = 0;
        for (unsigned j = 0; j < (get(gen, 8) >> 16); ++j) {
            if (get(gen, 64 + 24 * j) == generators[i]) row = get(gen, 72 + 24 * j);
        }
        CHECK(row && get(gen, row + 92) == 0);
        std::set<unsigned> targets;
        unsigned previous = 0;
        for (int repeat = 0; repeat < 128; ++repeat) {
            auto reg = read_file("/app0/param/generatorregistparam_m" + stem + ".param");
            unsigned found = 0;
            for (unsigned j = 0; j < (get(reg, 8) >> 16); ++j) {
                unsigned enemy = get(reg, get(reg, 64 + 24 * j + 8));
                if (enemy >= 900000 && enemy < 900060) found = enemy;
            }
            CHECK(found && (found - 900000) / 4 == i && found != previous);
            previous = found;
            auto event = read_file("/hostapp/ezstate/event_m" + stem + ".esd");
            unsigned target = get(event, m.entry);
            CHECK(target != m.finish);
            targets.insert(target);
        }
        CHECK(targets.size() == m.zones);
    }
#ifdef _WIN32
    const char* location = "param/generatorlocation_m10_16_00_00.param";
    CHECK(!invader_size(location));
    CHECK(invader_prepare_sentinel());
    CHECK(invader_size(location));
    auto spike = read_file("ezstate/event_m10_16_00_00.esd");
    CHECK(get(spike, 108 + 44656 + 16) == 0);
    CHECK(get(spike, 108 + 148696 + 24) == 271728);
    CHECK(get(spike, 108 + 271728 + 4) == 131741);
    for (int n = 0; n < 16; ++n)
        CHECK(read_file("ezstate/event_m10_16_00_00.esd") == spike);
#endif
    for (unsigned chance : {25, 50, 75}) {
        invader_configure(argv[1], chance);
#ifdef _WIN32
        CHECK(!invader_prepare_sentinel() && !invader_size(location));
#endif
        unsigned hits = 0;
        for (unsigned n = 0; n < 512; ++n) {
            auto event = read_file("ezstate/event_m10_16_00_00.esd");
            hits += get(event, 171012) != 49264;
        }
        CHECK(std::abs(int(hits * 100 / 512) - int(chance)) < 12);
    }
    invader_configure(nullptr, 100);
    CHECK(!invader_size("regulation.bnd.dcx"));
    puts("PASS: 15 map events, repeat rolls, 60 personas, localizations, frequency and off mode");
}
