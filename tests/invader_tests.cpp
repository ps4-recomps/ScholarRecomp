// Run with the path to the owner's prepared CUSA01589 1.02 directory.
// This test only reads the local files, and does not execute guest code.
#include "vonline_invaders.h"
#include "vonline_fashion.h"
#include "vonline_world.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
    CHECK(f.size == invader_size(path.c_str()));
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

static float get_f32(const Bytes& b, size_t p) {
    float v;
    CHECK(p + 4 <= b.size());
    std::memcpy(&v, b.data() + p, sizeof(v));
    return v;
}

static unsigned row_at(const Bytes& data, unsigned id, unsigned base = 0) {
    for (unsigned i = 0; i < (get(data, base + 8) >> 16); ++i)
        if (get(data, base + 64 + 24 * i) == id) return base + get(data, base + 72 + 24 * i);
    return 0;
}

static void check_roster(unsigned total = 60, bool blue_enabled = false) {
    const auto dcx = read_file("regulation.bnd.dcx");
    CHECK(dcx.size() == invader_size("/app0/regulation.bnd.dcx"));
    uLongf raw = __builtin_bswap32(get(dcx, 28));
    Bytes data(raw);
    CHECK(uncompress(data.data(), &raw, dcx.data() + 76, dcx.size() - 76) == Z_OK);
    CHECK(raw == data.size());

    // Verify native Gold Heir of the Sun (row 3) is ALWAYS untouched (color 7, 4000s),
    // and unused co-op role 4 gets Blue Sentinel tint (color 3, 4000s) when sentinels are enabled.
    const unsigned phantom_tbl = get(data, 64 + 35 * 24 + 16);
    const unsigned row3 = row_at(data, 3, phantom_tbl);
    const unsigned row4 = row_at(data, 4, phantom_tbl);
    CHECK(row3 && get(data, row3) == 7 && std::fabs(get_f32(data, row3 + 36) - 4000.0f) < 0.01f);
    CHECK(row4);
    if (blue_enabled) {
        CHECK(get(data, row4) == 3);
        CHECK(std::fabs(get_f32(data, row4 + 36) - 4000.0f) < 0.01f);
    } else {
        CHECK(get(data, row4) == 6);
        CHECK(std::fabs(get_f32(data, row4 + 36) - 500.0f) < 0.01f);
    }

    std::set<std::array<unsigned, 6>> equipment;
    unsigned caster_rows = 0, bow_rows = 0;
    for (unsigned index : {85u, 164u}) {
        unsigned bnd = 64 + index * 24;
        unsigned param = get(data, bnd + 16);
        unsigned n = get(data, param + 8) >> 16;
        CHECK(n == (index == 85 ? 976 : 117) + total);
        for (unsigned j = 0; j < total; ++j) {
            unsigned p = param + 64 + (n - total + j) * 24;
            unsigned row = param + get(data, p + 8);
            if (index == 85) {
                CHECK(get(data, p) == 900000 + j);
                CHECK(get(data, row + 16) == 8981 + j && get(data, row + 348) == 8981 + j);
            } else {
                CHECK(get(data, p) == 8981 + j);
                if (total % 60 == 0 && j % 60 == 0) equipment.clear();
                equipment.insert({get(data, row + 108), get(data, row + 120), get(data, row + 132),
                                  get(data, row + 136), get(data, row + 140), get(data, row + 144)});
                // Verify archetype spell/ammo/ring population
                if (get(data, row + 68) != 0) {
                    CHECK(get(data, row + 148) == 40330002u); // Clear Bluestone Ring+2
                    ++caster_rows;
                }
                if (get(data, row + 164) != 0) {
                    CHECK(get(data, row + 164) == 190100130u);
                    ++bow_rows;
                }
            }
        }
    }
    if (total % 60 == 0) {
        CHECK(equipment.size() == 60);
    } else {
        CHECK(equipment.size() >= std::min(total, 8u));
    }
    if (total >= 60) CHECK(caster_rows > 0 && bow_rows > 0);

    std::set<std::string> english;
    for (auto locale : {"english", "chinese", "french", "germany", "italian", "japanese", "korean",
                        "neutralspanish", "polish", "portuguese", "russian", "spanish"}) {
        const auto path = std::string("menu/text/") + locale + "/npcmenu.fmg";
        if (!invader_size(path.c_str())) continue;
        auto f = read_file(path);
        CHECK(get(f, 4) == f.size() && get(f, 16) == 821 + total);
        std::set<std::string> names;
        for (unsigned j = 0; j < total; ++j) {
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
        CHECK(names.size() == total);
        if (english.empty()) english = names;
        CHECK(names == english);
    }
    CHECK(english.size() == total);
}

static void check_signs(const char* game, int mode, int gold, bool combined) {
    invader_configure(game, combined ? 100 : 0);
    if (combined) CHECK(invader_prepare_sentinel(1, 100));
    CHECK(invader_prepare_signs(game, mode, gold, 0));
    // Signs-only mode allocates 60 rows (no wasted invader rows); combined allocates 180.
    check_roster(combined ? 180 : 60, combined);

    // Check tier HP scaling on sign personas: Tier 0 (early) < Tier 1 (mid) < Tier 2 (late) < Tier 3 (DLC).
    {
        const auto dcx = read_file("regulation.bnd.dcx");
        uLongf raw = __builtin_bswap32(get(dcx, 28));
        Bytes data(raw);
        CHECK(uncompress(data.data(), &raw, dcx.data() + 76, dcx.size() - 76) == Z_OK);
        const unsigned enemy_tbl = get(data, 64 + 85 * 24 + 16);
        const unsigned first_sign = combined ? 900120u : 900000u;
        const unsigned hp0 = get(data, row_at(data, first_sign + 0, enemy_tbl) + 40);
        const unsigned hp1 = get(data, row_at(data, first_sign + 15, enemy_tbl) + 40);
        const unsigned hp2 = get(data, row_at(data, first_sign + 30, enemy_tbl) + 40);
        const unsigned hp3 = get(data, row_at(data, first_sign + 45, enemy_tbl) + 40);
        CHECK(hp0 < hp1 && hp1 < hp2 && hp2 < hp3);
        if (combined) {
            // Check Sentinel per-map scaling: Forest (900060) < Dragon Aerie (900104) < DLC3 (900116)
            const unsigned shp0 = get(data, row_at(data, 900060u, enemy_tbl) + 40);
            const unsigned shp_late = get(data, row_at(data, 900104u, enemy_tbl) + 40);
            const unsigned shp_dlc = get(data, row_at(data, 900116u, enemy_tbl) + 40);
            CHECK(shp0 < shp_late && shp_late < shp_dlc);
        }
    }

    struct SiteCount {
        const char* name;
        unsigned fires, gates, tier;
    };
    const SiteCount sites[] = {
        {"10_10", 4, 3, 0}, {"10_14", 3, 2, 1}, {"10_15", 2, 1, 2}, {"10_16", 7, 3, 0},
        {"10_17", 5, 2, 1}, {"10_18", 1, 1, 0}, {"10_19", 4, 2, 1}, {"10_23", 4, 2, 0},
        {"10_25", 4, 1, 0}, {"10_27", 2, 1, 1}, {"10_31", 3, 3, 0}, {"10_32", 2, 1, 1},
        {"20_10", 0, 1, 2}, {"20_11", 4, 1, 2}, {"20_21", 4, 3, 2}, {"20_24", 2, 2, 2},
        {"50_35", 7, 3, 3}, {"50_36", 6, 3, 3}, {"50_37", 6, 3, 3},
    };
    unsigned yellows = 0, total = 0;
    for (auto [map, fires, gates, tier] : sites) {
        unsigned n = ((mode & 1) ? fires : 0) + ((mode & 2) ? gates : 0);
        const auto suffix = std::string("_m") + map + "_00_00";
        auto verify = [&](const char* type, unsigned stride) {
            const auto path = "param/" + std::string(type) + suffix + ".param";
            auto b = read_file(path);
            if (!combined) {
                std::ifstream file(std::filesystem::path(game) / path, std::ios::binary);
                Bytes stock(std::istreambuf_iterator<char>(file), {});
                CHECK(b.size() == stock.size() + (24 + stride) * n);
                for (unsigned i = 0; i < (get(stock, 8) >> 16); ++i) {
                    unsigned p = get(stock, 72 + i * 24), q = row_at(b, get(stock, 64 + i * 24));
                    CHECK(q && q + stride <= b.size() &&
                          std::memcmp(stock.data() + p, b.data() + q, stride) == 0);
                }
            }
            return b;
        };
        const auto eventPath = "ezstate/event" + suffix + ".esd";
        if (!n) {
            CHECK(!invader_size(eventPath.c_str()));
            continue;
        }
        auto gen = verify("generatorparam", 160), reg = verify("generatorregistparam", 16),
             loc = verify("generatorlocation", 32);
        auto next = read_file("param/generatorregistparam" + suffix + ".param");
        auto script = read_file(eventPath);
        CHECK(get(script, 20) + 108 == script.size());
        unsigned group = 180;
        while (group < 180 + 32 * get(script, 40) && get(script, group) != 2147482999) group += 32;
        CHECK(group < 180 + 32 * get(script, 40));
        CHECK(get(script, group) == 2147482999);
        unsigned state = 108 + get(script, group + 8);
        unsigned start = 108 + get(script, 188);
        unsigned transition = 108 + get(script, 108 + get(script, start + 8));
        CHECK(get(script, transition) + 108 == state);
        unsigned resume = 108 + get(script, 108 + get(script, state + 8));
        CHECK(get(script, resume) + 108 >= start && get(script, resume) + 108 < start + 72 * get(script, 196));
        CHECK(get(script, state + 32) == n);
        std::set<unsigned> unique;
        const unsigned tier_base = (combined ? 900120u : 900000u) + tier * 15u;
        for (unsigned i = 0; i < n; ++i) {
            auto p = row_at(gen, 9800 + i);
            CHECK(p && gen.at(p + 132) == 1 && row_at(loc, 9800 + i));
            auto id = get(gen, p + 8);
            CHECK((id & ~1u) == 99999000 + i * 2);
            yellows += id & 1;
            ++total;
            unsigned cmd = 108 + get(script, state + 24) + 24 * i;
            CHECK(get(script, cmd + 4) == 131741 &&
                  get(script, 109 + get(script, 108 + get(script, cmd + 8))) == 9800 + i);
            auto r = row_at(reg, id);
            auto persona = get(reg, r);
            CHECK(r && persona >= tier_base && persona < tier_base + 15u && get(next, r) != persona);
            CHECK(unique.insert(persona).second);
        }
        if (combined && row_at(gen, 9999)) {
            CHECK(get(gen, row_at(gen, 9998) + 8) == 99999998);
            CHECK(get(gen, row_at(gen, 9999) + 8) == 99999999);
            CHECK(get(reg, row_at(reg, 99999998)) >= 900000 && get(reg, row_at(reg, 99999998)) < 900060);
            CHECK(get(reg, row_at(reg, 99999999)) >= 900060 && get(reg, row_at(reg, 99999999)) < 900120);
        }
    }
    CHECK(gold == 0 ? yellows == 0 : gold == 100 ? yellows == total : yellows > 0 && yellows < total);
}

extern "C" int check_sentinel_slots(void);

int main(int argc, char** argv) {
    CHECK(check_sentinel_slots());
    CHECK(argc == 2);
    invader_configure(argv[1], 0);
    CHECK(!invader_size("regulation.bnd.dcx"));
    CHECK(!invader_open("/app0/ezstate/event_m10_16_00_00.esd").bytes);
    invader_configure(argv[1], 100);
    check_roster(60, false);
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
    constexpr unsigned stock_enemies[] = {694000, 694008, 694002, 694004, 694005, 694003, 694006, 695005,
                                          694007, 695002, 695001, 695003, 695006, 695007, 695008};
    static_assert(std::size(generators) == std::size(maps));
    for (unsigned i = 0; i < std::size(maps); ++i) {
        const auto& m = maps[i];
        auto stem = std::string(m.name) + "_00_00";
        const auto gen = read_file("param/generatorparam_m" + stem + ".param");
        const auto loc = read_file("param/generatorlocation_m" + stem + ".param");
        // Verify vanilla Forlorn generator retains its stock flag (+92 != 0),
        // while private generator 9998 points to 99999998 with +92 == 0.
        unsigned stock_row = row_at(gen, generators[i]);
        unsigned priv_row = row_at(gen, 9998);
        CHECK(stock_row && get(gen, stock_row + 92) != 0);
        CHECK(priv_row && get(gen, priv_row + 8) == 99999998 && get(gen, priv_row + 92) == 0);
        CHECK(row_at(loc, 9998) != 0);

        std::set<unsigned> targets;
        unsigned previous = 0;
        for (int repeat = 0; repeat < 128; ++repeat) {
            auto reg = read_file("/app0/param/generatorregistparam_m" + stem + ".param");
            // Vanilla Forlorn registration still holds stock_enemies[i] untouched!
            bool stock_intact = false;
            for (unsigned j = 0; j < (get(reg, 8) >> 16); ++j) {
                unsigned enemy = get(reg, get(reg, 64 + 24 * j + 8));
                if (enemy == stock_enemies[i]) stock_intact = true;
            }
            CHECK(stock_intact);
            unsigned priv_reg_off = row_at(reg, 99999998);
            CHECK(priv_reg_off != 0);
            unsigned found = get(reg, priv_reg_off);
            CHECK(found >= 900000 && found < 900060 && (found - 900000) / 4 == i && found != previous);
            previous = found;
            auto event = read_file("/hostapp/ezstate/event_m" + stem + ".esd");
            unsigned target = get(event, m.entry);
            CHECK(target != m.finish);
            targets.insert(target);
        }
        CHECK(targets.size() == m.zones);
    }

    CHECK(!invader_prepare_sentinel(0, 100));
    CHECK(!invader_prepare_sentinel(3, 100));
    CHECK(!invader_prepare_sentinel(1, 0));
    CHECK(invader_prepare_sentinel(1, 100));
    check_roster(120, true);
    for (unsigned i = 0; i < std::size(maps); ++i) {
        const auto stem = std::string(maps[i].name) + "_00_00";
        auto last = [](const Bytes& b, unsigned id) {
            unsigned p = 64 + 24 * ((get(b, 8) >> 16) - 1);
            CHECK(get(b, p) == id);
            return get(b, p + 8);
        };
        auto gen = read_file("param/generatorparam_m" + stem + ".param");
        auto loc = read_file("param/generatorlocation_m" + stem + ".param");
        CHECK(last(loc, 9999) + 32 == get(loc, 0));
        CHECK(get(gen, last(gen, 9999) + 8) == 99999999);
        CHECK(get(gen, last(gen, 9999) + 92) == 0);
        std::set<unsigned> targets;
        unsigned prev = 0;
        for (int j = 0; j < 80; ++j) {
            auto reg = read_file("param/generatorregistparam_m" + stem + ".param");
            auto id = get(reg, last(reg, 99999999));
            CHECK(id >= 900060 && (id - 900060) / 4 == i && id != prev);
            prev = id;
            auto event = read_file("ezstate/event_m" + stem + ".esd");
            CHECK(get(event, 20) + 108 == event.size());
            CHECK(get(event, 180 + (get(event, 40) - 1) * 32) == 2147483000);
            targets.insert(get(event, maps[i].entry + 32 + 3 * 72));
        }
        CHECK(targets.size() == maps[i].zones);
    }

    for (unsigned chance : {25, 50, 75}) {
        invader_configure(argv[1], chance);
        unsigned hits = 0;
        for (unsigned n = 0; n < 512; ++n) {
            auto event = read_file("ezstate/event_m10_16_00_00.esd");
            hits += get(event, 171012) != 49264;
        }
        CHECK(std::abs(int(hits * 100 / 512) - int(chance)) < 12);
    }

    for (auto chance : {25, 50, 75, 100}) {
        invader_configure(argv[1], 100);
        CHECK(invader_prepare_sentinel(2, chance));
        unsigned hits = 0;
        for (int i = 0; i < 512; ++i) {
            auto b = read_file("ezstate/event_m10_16_00_00.esd");
            auto group = 180 + (get(b, 40) - 1) * 32;
            auto guard = get(b, group + 8);
            CHECK(get(b, 108 + guard + 16) == 2); // covenant match or immediate return
            hits += get(b, 108 + 243200 + 32 + 4 * 72) == guard;
        }
        CHECK(std::abs(int(hits * 100 / 512) - chance) < 10);
    }

    check_signs(argv[1], 1, 0, false);
    check_signs(argv[1], 2, 100, false);
    check_signs(argv[1], 3, 50, true);
    puts("PASS: 70 bonfires, 38 gates, stock signs, tier scaling, role 4/3 separation, private gen 9998");

    // Wave 3a: Duel Signs only (Red + Dragon) with Invaders and Co-op Signs off.
    {
        invader_configure(argv[1], 0);
        CHECK(invader_prepare_signs(argv[1], 0, 50, 3));
        check_roster(64, false);
        const auto dcx = read_file("regulation.bnd.dcx");
        uLongf raw = __builtin_bswap32(get(dcx, 28));
        Bytes data(raw);
        CHECK(uncompress(data.data(), &raw, dcx.data() + 76, dcx.size() - 76) == Z_OK);
        const unsigned lot_tbl = get(data, 64 + 120 * 24 + 16);
        const unsigned enemy_tbl = get(data, 64 + 85 * 24 + 16);
        // Verify appended ItemLotParam2_Chr rows 99991000..99991003
        const unsigned l_dragon = row_at(data, 99991000u, lot_tbl);
        const unsigned l_rat = row_at(data, 99991001u, lot_tbl);
        const unsigned l_bell = row_at(data, 99991002u, lot_tbl);
        const unsigned l_effigy = row_at(data, 99991003u, lot_tbl);
        CHECK(l_dragon && get(data, l_dragon + 44) == 62130000u);
        CHECK(l_rat && get(data, l_rat + 44) == 62140000u && get(data, l_rat + 48) == 60536000u);
        CHECK(l_bell && get(data, l_bell + 44) == 60980000u && get(data, l_bell + 48) == 60990000u);
        CHECK(l_effigy && get(data, l_effigy + 44) == 60151000u && get(data, l_effigy + 48) == 62150000u);
        // Red duelist drops 84700000 (Token of Spite), Dragon duelist drops 99991000 (Dragon Scale)
        CHECK(get(data, row_at(data, 900000u, enemy_tbl) + 308) == 84700000u);
        CHECK(get(data, row_at(data, 900008u, enemy_tbl) + 308) == 99991000u);
        // Verify Iron Keep (m10_19, 4 bonfires -> 8 duel signs) & Lost Bastille (m10_16, 7 bonfires -> 14 duel signs)
        auto gen19 = read_file("param/generatorparam_m10_19_00_00.param");
        auto reg19 = read_file("param/generatorregistparam_m10_19_00_00.param");
        auto reg19_next = read_file("param/generatorregistparam_m10_19_00_00.param");
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned gr = row_at(gen19, 9850 + 2 * i);
            const unsigned gd = row_at(gen19, 9850 + 2 * i + 1);
            CHECK(gr && gen19.at(gr + 132) == 1 && get(gen19, gr + 8) == 99999200 + 2 * i);
            CHECK(gd && gen19.at(gd + 132) == 1 && get(gen19, gd + 8) == 99999200 + 2 * i + 1);
            const unsigned rr = row_at(reg19, 99999200 + 2 * i);
            const unsigned rd = row_at(reg19, 99999200 + 2 * i + 1);
            CHECK(rr && get(reg19, rr + 4) == 820024u && get(reg19, rr + 8) == 820004u);
            CHECK(rd && get(reg19, rd + 4) == 820024u && get(reg19, rd + 8) == 820004u);
            CHECK(get(reg19, rr) != get(reg19_next, rr));
            CHECK(get(reg19, rd) != get(reg19_next, rd));
        }
    }

    // Wave 3b: Covenants only (Bell Keepers + Rat King, Invaders off)
    {
        invader_configure(argv[1], 0);
        CHECK(invader_prepare_covenants(argv[1]));
        check_roster(16, false);
        for (const char* bm : {"10_16", "10_19"}) {
            auto gen = read_file(std::string("param/generatorparam_m") + bm + "_00_00.param");
            auto reg = read_file(std::string("param/generatorregistparam_m") + bm + "_00_00.param");
            auto reg2 = read_file(std::string("param/generatorregistparam_m") + bm + "_00_00.param");
            const unsigned g = row_at(gen, 9994);
            CHECK(g && get(gen, g + 8) == 99999994u && get(gen, g + 92) == 0);
            const unsigned r = row_at(reg, 99999994u);
            CHECK(r && get(reg, r) >= 900000u && get(reg, r) < 900016u && get(reg, r) != get(reg2, r));
        }
        for (const char* rm : {"10_33", "10_34"}) {
            auto gen = read_file(std::string("param/generatorparam_m") + rm + "_00_00.param");
            auto reg = read_file(std::string("param/generatorregistparam_m") + rm + "_00_00.param");
            auto reg2 = read_file(std::string("param/generatorregistparam_m") + rm + "_00_00.param");
            const unsigned g = row_at(gen, 9995);
            CHECK(g && get(gen, g + 8) == 99999995u && get(gen, g + 92) == 0);
            const unsigned r = row_at(reg, 99999995u);
            CHECK(r && get(reg, r) >= 900000u && get(reg, r) < 900016u && get(reg, r) != get(reg2, r));
        }
    }

    // Wave 3c: Full stack combined (Invaders + Sentinels + Covenants + Co-op Signs + Duel Signs = 320 personas)
    {
        invader_configure(argv[1], 100);
        CHECK(invader_prepare_sentinel(1, 100));
        CHECK(invader_prepare_covenants(argv[1]));
        CHECK(invader_prepare_signs(argv[1], 3, 50, 3));
        check_roster(320, true);
        // Verify m10_16 has private invader 9998 (rolling across Red/Blood/Arbiter), Sentinel 9999,
        // Bell Keeper 9994, Co-op signs 9800..9809, AND Duel signs 9850..9863 all coexisting cleanly!
        std::set<unsigned> flavors;
        for (int k = 0; k < 64; ++k) {
            auto gen = read_file("param/generatorparam_m10_16_00_00.param");
            flavors.insert(get(gen, row_at(gen, 9998) + 8));
            CHECK(row_at(gen, 9994) && get(gen, row_at(gen, 9994) + 8) == 99999994u);
            CHECK(row_at(gen, 9999) && get(gen, row_at(gen, 9999) + 8) == 99999999u);
            CHECK(row_at(gen, 9800) && row_at(gen, 9850) && row_at(gen, 9851));
        }
        CHECK(flavors.count(99999996u) && flavors.count(99999997u) && flavors.count(99999998u));
        auto reg16 = read_file("param/generatorregistparam_m10_16_00_00.param");
        CHECK(row_at(reg16, 99999994u) && row_at(reg16, 99999996u) && row_at(reg16, 99999997u) &&
              row_at(reg16, 99999998u) && row_at(reg16, 99999999u));

        // Wave 4a: Undead Purgatory (m10_29) Brotherhood of Blood Arena HQ has Red + Dragon duel signs,
        // while keeping friendly co-op signs restricted to the 19 co-op maps.
        auto gen29 = read_file("param/generatorparam_m10_29_00_00.param");
        auto reg29 = read_file("param/generatorregistparam_m10_29_00_00.param");
        CHECK(!row_at(gen29, 9800));
        CHECK(row_at(gen29, 9850) && get(gen29, row_at(gen29, 9850) + 8) == 99999200u);
        CHECK(row_at(gen29, 9851) && get(gen29, row_at(gen29, 9851) + 8) == 99999201u);
        CHECK(row_at(reg29, 99999200u) && row_at(reg29, 99999201u));
    }
    puts("PASS: Wave 3 duel signs (Red + Dragon), covenants (Arbiters, Blood Aura, Bell Keepers, Rat King), 320-persona full stack");

    // Wave 4b: World telemetry, Bonfire Warp Activity, Worldwide Deaths, Victors' Stone, & Sin-aware Arbiters.
    {
        auto tmp_dir = std::filesystem::temp_directory_path() / "ds2_vonline_world_test";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);
        const auto dir_str = tmp_dir.string();

        vonline_world_init(dir_str.c_str());
        const uint64_t d0 = vonline_world_total_deaths();
        CHECK(d0 >= 412847209ULL);
        vonline_world_record_deaths(7ULL);
        CHECK(vonline_world_total_deaths() >= d0 + 7ULL);

        // Player status & Soul Memory tier bonfire activity (including partial-delta preservation)
        constexpr uint32_t kAllStatus = VOW_STATUS_COVENANT | VOW_STATUS_SINNER |
                                        VOW_STATUS_LEVEL | VOW_STATUS_SOUL_TOTAL;
        vonline_world_update_player_status("AshenHero", kAllStatus, 4u, 2u, 125u, 1200000u);
        vonline_world_update_player_status("", 0u, 0u, 0u, 0u, 0u); // empty delta must not clear fields
        CHECK(vonline_world_covenant() == 4u);
        CHECK(vonline_world_sinner_level() == 2u);
        CHECK(vonline_world_player_level() == 125u);
        CHECK(vonline_world_soul_total() == 1200000u);

        VOnlineAreaActivity acts[6];
        size_t n_late = vonline_world_matching_areas(0, acts, 6);
        CHECK(n_late == 5);
        bool has_late = false;
        for (size_t i = 0; i < n_late; ++i) {
            CHECK(acts[i].area_id >= 10020000u && acts[i].count > 0u);
            if (acts[i].area_id == 20210000u || acts[i].area_id == 20100000u || acts[i].area_id == 20110000u)
                has_late = true;
        }
        CHECK(has_late);

        size_t n_cov = vonline_world_matching_areas(1, acts, 6);
        CHECK(n_cov == 5);
        CHECK(acts[0].area_id == 10160000u || acts[0].area_id == 10190000u ||
              acts[0].area_id == 10330000u || acts[0].area_id == 10340000u);

        // Victors' Stone leaderboard registration, sorting & persistence
        CHECK(vonline_world_power_stone_count() == 50u);
        const uint8_t sample_app[16] = {'A', 0, 's', 0, 'h', 0, 'e', 0, 'n', 0, 0, 0, 0, 0, 0, 0};
        vonline_world_register_power_stone(3u, 200u, sample_app, sizeof(sample_app));
        CHECK(vonline_world_power_stone_count() == 51u);
        VOnlinePowerStoneEntry me{};
        CHECK(vonline_world_power_stone_my_ranking(3u, &me));
        CHECK(me.player_id == 1u && me.score == 200u && me.rank == 9u && me.append_len == 16u);
        VOnlinePowerStoneEntry top10[10];
        CHECK(vonline_world_power_stone_ranking(1u, 10u, top10, 10u) == 10u);
        CHECK(top10[0].score == 342u && top10[0].rank == 1u);
        CHECK(top10[8].player_id == 1u && top10[8].score == 200u);

        // Reload from disk and verify persistence
        vonline_world_init(dir_str.c_str());
        CHECK(vonline_world_sinner_level() == 2u && vonline_world_soul_total() == 1200000u);
        CHECK(vonline_world_power_stone_count() == 51u);
        CHECK(vonline_world_total_deaths() >= d0 + 7ULL);

        // Sin-aware Arbiter weighting: Wretch (sin=2, 60%) vs Innocent (sin=0, 15%)
        invader_configure(argv[1], 100);
        CHECK(invader_prepare_covenants(argv[1]));
        unsigned arbiters_wretch = 0, arbiters_innocent = 0;
        vonline_world_update_player_status("WretchTest", kAllStatus, 6u, 2u, 150u, 2000000u);
        for (int k = 0; k < 400; ++k) {
            auto gen = read_file("param/generatorparam_m10_16_00_00.param");
            if (get(gen, row_at(gen, 9998) + 8) == 99999996u) ++arbiters_wretch;
        }
        vonline_world_update_player_status("PureTest", kAllStatus, 4u, 0u, 50u, 100000u);
        for (int k = 0; k < 400; ++k) {
            auto gen = read_file("param/generatorparam_m10_16_00_00.param");
            if (get(gen, row_at(gen, 9998) + 8) == 99999996u) ++arbiters_innocent;
        }
        CHECK(arbiters_wretch >= 190 && arbiters_wretch <= 290);
        CHECK(arbiters_innocent >= 25 && arbiters_innocent <= 100);
        CHECK(arbiters_wretch > arbiters_innocent * 2);

        std::filesystem::remove_all(tmp_dir, ec);
    }
    puts("PASS: Wave 4 world telemetry, bonfire activity, worldwide deaths, Victors' Stone, Sin-aware Arbiters, m10_29 Arena duels");

    invader_configure(nullptr, 100);
    CHECK(!invader_size("regulation.bnd.dcx"));
    puts("PASS: 15 map events, repeat rolls, archetypes, localizations, frequency and off mode");
}
