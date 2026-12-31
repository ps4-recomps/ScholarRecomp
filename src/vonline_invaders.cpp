// Local, opt-in CUSA01589 1.02 Virtual Invaders, Blue Sentinels, and Summon Signs.
// All edits live in memory; stock Forlorn generators, registrations, and progression stay intact.
#include "vonline_invaders.h"
#include "vonline_fashion.h"
#include "vonline_world.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <zlib.h>

namespace {
using Bytes = std::vector<uint8_t>;
struct Area {
    const char* map;
    uint32_t event_crc, registration_crc;
    unsigned group, enemy, zones;
    uint32_t generator_crc, generator;
    float sentinel_hp_scale;
};
// Zero zones denotes the fixed encounter in m10_23. Two other maps reference
// these enemies without an invasion event. Leave their generators untouched.
// sentinel_hp_scale adapts co-op base 810006 (4,900 HP) to each map's tier.
constexpr Area areas[] = {
    {"10_10", 0xc25fb429, 0x0c02a358, 4001000, 694000, 4, 0x5c2fb44e, 923, 0.72f},
    {"10_14", 0x81ca88a0, 0xcf2c4ae1, 4012000, 694008, 4, 0x9caa3c6e, 926, 1.05f},
    {"10_16", 0x0ff13f6f, 0xf1045a0c, 4017000, 694002, 3, 0xdce42dc9, 932, 0.78f},
    {"10_17", 0xfdf14154, 0xde011836, 4002000, 694004, 6, 0x075fdb69, 935, 0.92f},
    {"10_19", 0xc0130bf8, 0xe52ece93, 4021000, 694005, 2, 0x59547760, 941, 1.15f},
    {"10_23", 0x8a15c8eb, 0xb4f186e3, 4000000, 694003, 0, 0xda9cd25b, 944, 0.85f},
    {"10_25", 0xac37aaba, 0xb540cd43, 4006000, 694006, 1, 0x598ac545, 947, 0.85f},
    {"10_27", 0x7cabe668, 0x6089657c, 4006000, 695005, 3, 0x4a939ff6, 950, 1.25f},
    {"10_32", 0x9e3427e8, 0x2d7bbddd, 4011000, 694007, 2, 0xdcbb7396, 956, 1.05f},
    {"20_11", 0x3ecc7542, 0x00d03177, 4001000, 695002, 3, 0xb2a135b1, 965, 1.55f},
    {"20_21", 0x88e778fc, 0x6e0b344a, 4012000, 695001, 3, 0x9960abb7, 968, 1.45f},
    {"20_24", 0xfc94e4cc, 0xffb94fd9, 4020000, 695003, 2, 0xc4ad5192, 971, 1.65f},
    {"50_35", 0x47aff818, 0x98e2ce10, 4000000, 695006, 5, 0x45df24a9, 974, 1.95f},
    {"50_36", 0xa0c557b2, 0xd1e67960, 4000000, 695007, 3, 0xa28233a9, 977, 2.00f},
    {"50_37", 0x082743db, 0x26bb4839, 4000000, 695008, 3, 0xbdec0d48, 980, 2.05f},
};
constexpr unsigned variants = 4;
constexpr unsigned count = std::size(areas) * variants;
constexpr unsigned first_enemy = 900000, first_npc = 8981;
constexpr unsigned bell_gen = 9994;
constexpr unsigned bell_reg = 99999994;
constexpr unsigned rat_gen = 9995;
constexpr unsigned rat_reg = 99999995;
constexpr unsigned arbiter_reg = 99999996;
constexpr unsigned blood_reg = 99999997;
constexpr unsigned invader_gen = 9998;
constexpr unsigned invader_reg = 99999998;
constexpr unsigned blue_gen = 9999;
constexpr unsigned blue_reg = 99999999;

// Native & appended ItemLotParam2_Chr (#120) reward drop lots.
constexpr unsigned lot_red_spite = 84700000;      // stock: 100% Token of Spite + Cracked Red Eye Orb
constexpr unsigned lot_blue_fidelity = 84710000;  // stock: 100% Token of Fidelity + Cracked Blue Eye Orb
constexpr unsigned lot_dragon_scale = 99991000;   // custom: 100% Dragon Scale
constexpr unsigned lot_rat_king = 99991001;       // custom: 100% Rat Tail + Pharros' Lockstone
constexpr unsigned lot_bell_keeper = 99991002;    // custom: 100% Titanite Chunk + Twinkling/PDB/Slab
constexpr unsigned lot_invader_effigy = 99991003; // custom: 100% Human Effigy + Awestone
constexpr const char* regulation = "regulation.bnd.dcx";

void require(bool ok) {
    if (!ok) throw std::runtime_error("unexpected 1.02 data layout");
}

template <class T = uint32_t> T get(const Bytes& b, size_t p) {
    require(p <= b.size() && sizeof(T) <= b.size() - p);
    T v;
    std::memcpy(&v, b.data() + p, sizeof(v));
    return v;
}
template <class T = uint32_t> void put(Bytes& b, size_t p, T v) {
    require(p <= b.size() && sizeof(T) <= b.size() - p);
    std::memcpy(b.data() + p, &v, sizeof(v));
}

Bytes load(const std::filesystem::path& path, uint32_t crc = 0) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    auto n = in.tellg();
    if (n <= 0 || n > 16000000) throw std::runtime_error("missing or oversized invader input");
    Bytes b(static_cast<size_t>(n));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(b.data()), n) || (crc && crc32(0, b.data(), b.size()) != crc))
        throw std::runtime_error("incompatible invader input");
    return b;
}

unsigned param_row(const Bytes& data, unsigned id, unsigned base = 0) {
    for (unsigned i = 0; i < get<uint16_t>(data, base + 10); ++i) {
        unsigned p = base + 64 + i * 24;
        if (get(data, p) == id) return base + get(data, p + 8);
    }
    throw std::runtime_error("missing param row");
}

struct Persona {
    std::string name;
    unsigned gear;
    unsigned base_enemy;
    float hp_scale;
    bool friendly;
    unsigned drop_lot = 0;
};
using Roster = std::vector<Persona>;

Roster roll_themed(std::mt19937& rng, unsigned total, const char* const* prefixes, size_t prefix_count,
                   unsigned base_enemy, float hp_scale, bool friendly, unsigned drop_lot) {
    constexpr const char* names[] = {"Rook",   "Bell",  "Wisp",  "Wolf",  "Fox",  "Lark", "Moth",  "Crow",
                                     "Knight", "Hound", "Thorn", "Drake", "Sage", "Fang", "Saint", "Shade"};
    std::vector<std::string> handles;
    for (size_t i = 0; i < prefix_count; ++i)
        for (auto name : names)
            handles.emplace_back(std::string(prefixes[i]) + name);
    std::shuffle(handles.begin(), handles.end(), rng);
    std::vector<unsigned> gear;
    for (unsigned i = 0; i < FASHION_COUNT; ++i)
        gear.push_back(i);
    std::shuffle(gear.begin(), gear.end(), rng);
    require(total <= handles.size() && total <= FASHION_COUNT);
    Roster out(total);
    for (unsigned i = 0; i < total; ++i)
        out[i] = {handles[i], gear[i], base_enemy, hp_scale, friendly, drop_lot};
    return out;
}

Roster roll(std::mt19937& rng, bool blue = false, bool friendly = false) {
    constexpr const char* titles[] = {"Ash",  "Rust", "Last", "Lost", "Mist", "Red",  "Dire", "Old",
                                      "Pale", "Grey", "Iron", "Salt", "Mad",  "Cold", "Dusk", "Wild"};
    constexpr const char* names[] = {"Rook",   "Bell",  "Wisp",  "Wolf",  "Fox",  "Lark", "Moth",  "Crow",
                                     "Knight", "Hound", "Thorn", "Drake", "Sage", "Fang", "Saint", "Shade"};
    std::vector<std::string> handles;
    constexpr const char* allies[] = {"Oak",  "Elm",   "Rune", "Frost", "Warm", "Fey",  "Wind", "Rain",
                                      "Rose", "Brave", "Ivy",  "Soul",  "Wolf", "Lone", "Plum", "West"};
    for (auto title : friendly ? allies : titles)
        for (auto name : names)
            handles.emplace_back(std::string(title) + name);
    std::shuffle(handles.begin(), handles.end(), rng);
    std::vector<unsigned> gear;
    for (unsigned i = 0; i < FASHION_COUNT; ++i)
        gear.push_back(i);
    std::shuffle(gear.begin(), gear.end(), rng);
    static_assert(count <= FASHION_COUNT && count <= std::size(titles) * std::size(names));
    Roster roster(count);
    constexpr const char* guards[] = {"Azure", "Oath", "Blue", "Sky",  "True", "Dawn", "Moon", "Star",
                                      "Light", "Sea",  "Sun",  "High", "Snow", "Fair", "Lake", "Gold"};
    for (unsigned i = 0; i < count; ++i) {
        if (blue) {
            for (unsigned j = 0; j < std::size(titles); ++j) {
                if (!handles[i].starts_with(titles[j])) continue;
                handles[i].replace(0, std::strlen(titles[j]), guards[j]);
                break;
            }
        }
        unsigned base_enemy = 810006u;
        float hp_scale = 1.0f;
        if (!blue && !friendly) {
            base_enemy = areas[i / variants].enemy;
        } else if (blue) {
            hp_scale = areas[i / variants].sentinel_hp_scale;
        }
        roster[i] = {handles[i], gear[i], base_enemy, hp_scale, blue || friendly};
    }
    return roster;
}

void apply_archetype(Bytes& dst, unsigned out, const FashionLoadout& f, bool friendly) {
    // Clear inherited spell, ring, and ammo slots so each loadout matches its archetype cleanly.
    for (unsigned k = 0; k < 10; ++k) put(dst, out + 68 + 4 * k, 0u);
    for (unsigned k = 0; k < 4; ++k) put(dst, out + 148 + 4 * k, 0u);
    for (unsigned k = 0; k < 4; ++k) put(dst, out + 164 + 4 * k, 0u);

    // Give friendly phantoms an Estus Flask (matching native SotFS co-op NPCs).
    if (friendly) put(dst, out + 28, 60155020u);

    // Set exact RH1/LH1 and bare fist (3405000) in backup weapon slots so allies
    // never swap away from their Fashion Souls loadout to a cloned base weapon.
    put(dst, out + 108, f.rh1);
    put(dst, out + 112, 3405000u);
    put(dst, out + 116, 3405000u);
    put(dst, out + 120, f.lh1);
    put(dst, out + 124, 3405000u);
    put(dst, out + 128, 3405000u);
    put(dst, out + 132, f.head);
    put(dst, out + 136, f.chest);
    put(dst, out + 140, f.hands);
    put(dst, out + 144, f.legs);

    auto set_spells = [&](std::initializer_list<uint32_t> spells) {
        unsigned k = 0;
        for (uint32_t sp : spells) {
            if (k < 10) put(dst, out + 68 + 4 * k++, sp);
        }
        // Clear Bluestone Ring+2 for crisp caster pacing (verified on native SotFS casters).
        put(dst, out + 148, 40330002u);
    };

    switch (f.archetype) {
    case FASHION_ARCH_BOW: {
        // Greatarrows, standard arrows, heavy bolts (verified on Manhunter O'Harrah 8920).
        constexpr uint32_t ammo[4] = {190100130u, 190100120u, 190100180u, 190100210u};
        for (unsigned k = 0; k < 4; ++k) put(dst, out + 164 + 4 * k, ammo[k]);
        break;
    }
    case FASHION_ARCH_PYRO:
        set_spells({73090000u, 73020000u, 73040000u, 73030000u, 73150000u, 73160000u, 73050000u, 73070000u});
        break;
    case FASHION_ARCH_SORCERY:
        set_spells({71300000u, 71140000u, 71090000u, 71060000u, 71150000u, 71040000u, 71010000u});
        break;
    case FASHION_ARCH_HEX:
        set_spells({74010000u, 74020000u, 74010001u, 75310000u, 75300000u, 71060000u});
        break;
    case FASHION_ARCH_MIRACLE:
        set_spells({72130000u, 72150000u, 72160000u, 72180000u, 72140000u, 72040000u});
        break;
    default:
        break;
    }
}

void scale_enemy_hp(Bytes& dst, unsigned out, float scale) {
    if (std::fabs(scale - 1.0f) < 0.001f) return;
    auto scale_field = [&](unsigned off) {
        const unsigned hp = get(dst, out + off);
        if (hp > 0) {
            const unsigned next = std::max(100u, static_cast<unsigned>(std::lround(hp * scale)));
            put(dst, out + off, next);
        }
    };
    scale_field(40); // NG base HP
    for (unsigned ng = 0; ng < 7; ++ng)
        scale_field(320 + ng * 4); // NG+1..NG+7 HP
}

// Append sorted private IDs, relocating the row directory and the shared empty
// name at the end of each PARAM. Never replace vanilla Forlorn or NPC rows.
Bytes extend(const Bytes& src, bool enemy, const Roster& roster) {
    const auto total = static_cast<unsigned>(roster.size());
    const unsigned stride = enemy ? 360 : 212;
    const unsigned n = get<uint16_t>(src, 10), start = 64 + n * 24, end = start + n * stride;
    const unsigned first = enemy ? first_enemy : first_npc;
    require(n && end + 4 == src.size() && get(src, 0) == end && get(src, 48) == start);
    Bytes dst(src.size() + total * (24 + stride));
    std::copy_n(src.begin(), 64, dst.begin());
    put<uint16_t>(dst, 10, n + total);
    put<uint32_t>(dst, 0, dst.size() - 4);
    put(dst, 48, start + total * 24);
    std::map<unsigned, unsigned> rows;
    for (unsigned i = 0; i < n + total; ++i) {
        const unsigned p = 64 + i * 24, out = start + total * 24 + i * stride;
        unsigned id, from;
        if (i < n) {
            id = get(src, p);
            from = get(src, p + 8);
            require(id < first && from == start + i * stride && get(src, p + 16) == end);
            rows[id] = from;
        } else {
            const unsigned j = i - n;
            const auto& persona = roster[j];
            id = first + j;
            from = rows.at(enemy ? persona.base_enemy : persona.base_enemy / 100);
        }
        put(dst, p, id);
        put(dst, p + 8, out);
        put<uint32_t>(dst, p + 16, dst.size() - 4);
        std::copy_n(src.begin() + from, stride, dst.begin() + out);
        if (i < n) continue;
        const auto& persona = roster[i - n];
        if (enemy) {
            put(dst, out + 16, first_npc + i - n);
            put(dst, out + 348, first_npc + i - n);
            if (persona.drop_lot) put(dst, out + 308, persona.drop_lot);
            scale_enemy_hp(dst, out, persona.hp_scale);
        } else {
            apply_archetype(dst, out, kFashionLoadouts[persona.gear], persona.friendly);
        }
    }
    return dst;
}

// Append private covenant reward rows (99991000..99991003) to ItemLotParam2_Chr (#120).
// ItemLotParam2_Chr has stride 124, no trailing name string (end == src.size()), and max stock ID 99990001.
Bytes extend_item_lots(const Bytes& src) {
    struct DropEntry {
        uint32_t item_id;
        float chance;
    };
    struct CustomLot {
        unsigned id;
        std::initializer_list<DropEntry> drops;
    };
    constexpr unsigned stride = 124;
    const CustomLot lots[] = {
        {lot_dragon_scale, {{62130000u, 100.0f}}},
        {lot_rat_king, {{62140000u, 100.0f}, {60536000u, 100.0f}}},
        {lot_bell_keeper, {{60980000u, 100.0f}, {60990000u, 25.0f}, {61000000u, 25.0f}, {61030000u, 15.0f}}},
        {lot_invader_effigy, {{60151000u, 100.0f}, {62150000u, 100.0f}}},
    };
    const unsigned add = static_cast<unsigned>(std::size(lots));
    const unsigned n = get<uint16_t>(src, 10), start = 64 + n * 24, end = start + n * stride;
    require(n && end == src.size() && get(src, 0) == end && get(src, 48) == start);
    const unsigned template_off = param_row(src, 1191000u);
    Bytes dst(src.size() + add * (24 + stride));
    std::copy_n(src.begin(), 64, dst.begin());
    put<uint16_t>(dst, 10, n + add);
    put<uint32_t>(dst, 0, static_cast<uint32_t>(dst.size()));
    put(dst, 48, start + add * 24);
    for (unsigned i = 0; i < n + add; ++i) {
        const unsigned p = 64 + i * 24, out = start + add * 24 + i * stride;
        if (i < n) {
            const unsigned id = get(src, p), from = get(src, p + 8);
            require(id < lots[0].id && from == start + i * stride);
            put(dst, p, id);
            put(dst, p + 8, out);
            put(dst, p + 16, get(src, p + 16));
            std::copy_n(src.begin() + from, stride, dst.begin() + out);
        } else {
            const auto& lot = lots[i - n];
            put(dst, p, lot.id);
            put(dst, p + 8, out);
            put(dst, p + 16, 0u);
            std::copy_n(src.begin() + template_off, stride, dst.begin() + out);
            // Reset qty/reinforce/category/item/chance arrays; keep header [3, 1, 0, 0].
            std::fill(dst.begin() + out + 4, dst.begin() + out + 44, uint8_t{0});
            for (unsigned k = 0; k < 10; ++k) {
                put(dst, out + 44 + 4 * k, 60510000u);
                put(dst, out + 84 + 4 * k, 0.0f);
            }
            unsigned k = 0;
            for (const auto& d : lot.drops) {
                dst[out + 4 + k] = 1;  // quantity
                dst[out + 34 + k] = 1; // item category (consumable/material)
                put(dst, out + 44 + 4 * k, d.item_id);
                put(dst, out + 84 + 4 * k, d.chance);
                ++k;
            }
        }
    }
    return dst;
}

Bytes build_regulation(Bytes dcx, const Roster& roster, bool blue = false, bool covenant_lots = false) {
    uLongf length = __builtin_bswap32(get(dcx, 28));
    require(length == 9102020);
    Bytes b(length);
    require(uncompress(b.data(), &length, dcx.data() + 76, dcx.size() - 76) == Z_OK && length == b.size());
    const unsigned n = get(b, 12);
    auto patch_bnd_entry = [&](unsigned index, const Bytes& updated) {
        const unsigned p = 64 + index * 24, off = get(b, p + 16), len = get(b, p + 8);
        require(off + len <= b.size() && updated.size() >= len);
        b.insert(b.begin() + off + len, updated.size() - len, 0);
        std::copy(updated.begin(), updated.end(), b.begin() + off);
        put<uint64_t>(b, p + 8, updated.size());
        for (unsigned j = 0; j < n; ++j) {
            const unsigned q = 64 + j * 24 + 16;
            if (get(b, q) > off) put<uint32_t>(b, q, get(b, q) + updated.size() - len);
        }
    };
    for (unsigned index : {85u, 164u}) {
        const unsigned p = 64 + index * 24, off = get(b, p + 16), len = get(b, p + 8);
        require(off + len <= b.size());
        patch_bnd_entry(index, extend(Bytes(b.begin() + off, b.begin() + off + len), index == 85, roster));
    }
    if (covenant_lots) {
        const unsigned p = 64 + 120u * 24, off = get(b, p + 16), len = get(b, p + 8);
        require(off + len <= b.size());
        patch_bnd_entry(120u, extend_item_lots(Bytes(b.begin() + off, b.begin() + off + len)));
    }
    if (blue) {
        // Keep native Gold Heir of the Sun (row 3) untouched so gold summon signs keep
        // their true Sunbro title and Sunlight Medal boss-clear reward (lot 10040).
        // DS2's session validator (0x10bb280) gates role 5 on an online P2P red slot,
        // so host Blue Sentinels on unused co-op role 4: copy row 3's full-length timer
        // and co-op flags, then apply Blue Sentinel color (3).
        const unsigned table = get(b, 64 + 35 * 24 + 16);
        const auto gold = param_row(b, 3, table);
        const auto guard = param_row(b, 4, table);
        require(guard == gold + 96 && get(b, gold) == 7 && get(b, guard) == 6);
        std::copy_n(b.begin() + gold, 96, b.begin() + guard);
        put(b, guard, 3u);
    }
    uLongf size = compressBound(b.size());
    dcx.resize(76 + size);
    require(compress2(dcx.data() + 76, &size, b.data(), b.size(), 9) == Z_OK);
    dcx.resize(76 + size);
    put(dcx, 28, __builtin_bswap32(b.size()));
    put(dcx, 32, __builtin_bswap32(size));
    return dcx;
}

// All 1.02 localizations share the same range directory. Extend the range
// ending at 8980 and insert offsets before the following range.
Bytes build_names(const Bytes& src, const Roster& roster) {
    const auto total = static_cast<unsigned>(roster.size());
    const unsigned ranges = get(src, 12), entries = get(src, 16), table = get(src, 20);
    require(ranges == 87 && entries == 821 && table == 1072 && get(src, 4) == src.size());
    Bytes out = src;
    unsigned split = 0;
    for (unsigned i = 0; i < ranges; ++i) {
        const unsigned p = 28 + 12 * i;
        if (split) {
            require(get(src, p + 4) >= first_npc + total);
            put(out, p, get(src, p) + total);
        } else if (get(src, p + 8) == first_npc - 1) {
            split = get(src, p) + first_npc - get(src, p + 4);
            put(out, p + 8, first_npc + total - 1);
        }
    }
    require(split == 681 && src.size() >= table + 4 * entries);
    out.insert(out.begin() + table + 4 * split, 4 * total, 0);
    put(out, 16, entries + total);
    for (unsigned i = 0; i < entries; ++i) {
        const auto offset = get(src, table + 4 * i);
        if (offset) put(out, table + 4 * (i + (i >= split ? total : 0)), offset + 4 * total);
    }
    for (unsigned i = 0; i < total; ++i) {
        put<uint32_t>(out, table + 4 * (split + i), out.size());
        for (auto c : roster[i].name) {
            out.push_back(c);
            out.push_back(0);
        }
        out.push_back(0);
        out.push_back(0);
    }
    out.resize((out.size() + 15) & ~size_t(15));
    put<uint32_t>(out, 4, out.size());
    return out;
}

// EzState fsSL 64-bit, offsets relative to the data section. Only used on
// known map CRCs. Resolve IDs instead of relying on state ordering.
struct Event {
    static constexpr unsigned base = 108;
    Bytes data;
    unsigned state(unsigned group, unsigned id) const {
        for (unsigned i = 0; i < get(data, 40); ++i) {
            const unsigned p = base + 72 + i * 32;
            if (get(data, p) != group) continue;
            for (unsigned j = 0; j < get(data, p + 16); ++j) {
                unsigned s = get(data, p + 8) + 72 * j;
                if (get(data, base + s) == id) return s;
            }
        }
        throw std::runtime_error("missing Forlorn state");
    }
    unsigned condition(unsigned state) const {
        return base + get(data, base + get(data, base + state + 8));
    }
    unsigned call(unsigned state) const {
        unsigned cmd = base + get(data, base + state + 24);
        require(get(data, cmd) == 6);
        return get(data, cmd + 4);
    }
    void replace_call_u32_arg(unsigned state, unsigned old_val, unsigned new_val) {
        const unsigned cmd = base + get(data, base + state + 24);
        require(get(data, cmd) == 6);
        const unsigned arg_off = base + get(data, cmd + 8);
        const unsigned arg_cnt = get(data, cmd + 16);
        unsigned hits = 0;
        for (unsigned a = 0; a < arg_cnt; ++a) {
            const unsigned ao = arg_off + 16 * a;
            const unsigned bo = base + get(data, ao);
            const unsigned bl = get(data, ao + 8);
            if (bl == 6 && data.at(bo) == 0x82 && data.at(bo + 5) == 0xa1 && get(data, bo + 1) == old_val) {
                put(data, bo + 1, new_val);
                ++hits;
            }
        }
        require(hits == 1);
    }
};

struct SentinelMap {
    uint32_t location_crc, helper;
};
constexpr SentinelMap sentinel_maps[] = {
    {0x5ebde3dc, 2147483577}, {0x99a3ce35, 2147483572}, {0x214032f0, 2147483507}, {0x5ff28c14, 2147483580},
    {0x0754ef45, 2147483541}, {0x09376fea, 2147483585}, {0xec40fed7, 2147483539}, {0xd03618f3, 2147483575},
    {0x6f6135e8, 2147483598}, {0x9b2c466c, 2147483582}, {0xa3ebe2b6, 2147483568}, {0xeed0c2ec, 2147483568},
    {0xfd89be64, 2147483607}, {0x5d2e8574, 2147483588}, {0x252df5d7, 2147483570},
};
static_assert(std::size(sentinel_maps) == std::size(areas));

unsigned clone_row(Bytes& b, unsigned source, unsigned id, unsigned stride) {
    unsigned n = get<uint16_t>(b, 10), end = get(b, 0), start = 64 + n * 24;
    require(get(b, 48) == start && start + n * stride == end && end + 4 == b.size());
    unsigned from = param_row(b, source);
    b.insert(b.begin() + start, 24, 0);
    put(b, start, id);
    put(b, start + 8, end);
    put<uint16_t>(b, 10, n + 1);
    put(b, 0, end + 24 + stride);
    put(b, 48, start + 24);
    for (unsigned p = 64; p <= start; p += 24) {
        require(p == start || get(b, p) < id);
        put(b, p + 8, get(b, p + 8) + 24);
        put(b, p + 16, end + 24 + stride);
    }
    b.insert(b.begin() + end + 24, stride, 0);
    std::copy_n(b.begin() + from + 24, stride, b.begin() + end + 24);
    return end + 24;
}

struct MapFiles {
    Event event;
    Bytes registration;
    unsigned source_reg_id = 0;
    unsigned row = 0, previous = variants;
    std::string script, param;
    unsigned assist = 0, branch = 0, resume = 0, blue_row = 0, last_blue = variants;

    void init(const std::filesystem::path& root, const Area& a) {
        script = std::string("ezstate/event_m") + a.map + "_00_00.esd";
        param = std::string("param/generatorregistparam_m") + a.map + "_00_00.param";
        event.data = load(root / script, a.event_crc);
        registration = load(root / param, a.registration_crc);
        for (unsigned j = 0; j < get<uint16_t>(registration, 10); ++j) {
            const unsigned id = get(registration, 64 + 24 * j);
            const unsigned p = get(registration, 64 + 24 * j + 8);
            if (get(registration, p) == a.enemy) source_reg_id = id;
        }
        require(source_reg_id != 0);
        // Clone Forlorn's registration to a private ID so vanilla Forlorn stays untouched.
        row = clone_row(registration, source_reg_id, invader_reg, 16);
        const auto finish = event.state(a.group, 1);
        if (!a.zones) {
            // Point the fixed encounter at private generator 9998 and omit the completion flag write.
            event.replace_call_u32_arg(event.state(a.group, 2), a.generator, invader_gen);
            const auto spawn = Event::base + event.state(2147483585, 1);
            const auto cmds = Event::base + get(event.data, spawn + 24);
            require(get(event.data, spawn + 32) == 2 && get(event.data, cmds + 4) == 131741 &&
                    get(event.data, cmds + 28) == 130101);
            put(event.data, spawn + 32, 1u);
        }
        for (unsigned i = 0; i < a.zones; ++i) {
            const auto zone = event.state(a.group, zone_id(a, i));
            const auto preset = event.call(zone);
            // Point each zone call at private generator 9998 so Forlorn defeat tracking
            // (which watches a.generator) never fires on virtual invaders.
            event.replace_call_u32_arg(zone, a.generator, invader_gen);
            // Enter the native area and multiplayer eligibility checks directly.
            // Skip the cached lottery result and stop after this one encounter,
            // without setting a completed-lottery flag for the original game.
            put(event.data, event.condition(event.state(preset, 0)), event.state(preset, 3));
            unsigned sub = base_of_child(event.condition(zone));
            put(event.data, sub, finish);
        }
    }
    unsigned base_of_child(unsigned cond) const {
        require(get(event.data, cond + 32) == 1);
        return Event::base + get(event.data, Event::base + get(event.data, cond + 24));
    }
    static unsigned zone_id(const Area& a, unsigned zone) {
        // m10_10 has a separate global flag check in state 6.
        if (a.enemy == 694000) return zone == 3 ? 7 : 3 + zone;
        return 4 + zone;
    }
};

// Extend the six contiguous fsSL tables. Every link is relative to the
// data section, including the condition list and the script name.
struct SentinelEvent {
    enum Table { Groups, States, Conditions, Commands, Arguments, Links, Code };
    static constexpr unsigned stride[] = {32, 72, 56, 24, 16, 8};
    static constexpr unsigned base = Event::base;
    Bytes& data;
    unsigned start[7]{72}, count[6]{};
    Bytes extra[7];

    explicit SentinelEvent(Bytes& b) : data(b) {
        for (unsigned i = 0; i < Code; ++i) {
            count[i] = get(b, 40 + i * 8);
            start[i + 1] = start[i] + count[i] * stride[i];
        }
        require(start[Links] == get(b, 76) && base + start[Code] < b.size());
    }

    struct Command {
        unsigned id;
        std::vector<unsigned> args;
    };
    struct Step {
        std::vector<Command> commands;
        Bytes condition;
        bool exit_on_failure = false;
    };

    static void append(Bytes& b, std::initializer_list<int64_t> fields) {
        for (auto v : fields) {
            b.resize(b.size() + 8);
            put(b, b.size() - 8, v);
        }
    }

    unsigned install(unsigned spawn, const std::vector<Step>& steps, unsigned group = 2147483000) {
        unsigned n = steps.size(), commands = 0, args = 0;
        for (auto& step : steps) {
            commands += step.commands.size();
            for (auto& cmd : step.commands)
                args += cmd.args.size();
        }
        unsigned checks = n;
        for (auto& step : steps)
            checks += step.exit_on_failure;
        const unsigned add[] = {1, n + 1, checks, commands, args, checks};
        auto relocate = [&](unsigned old) {
            unsigned offset = old;
            for (unsigned i = 0; i < Code; ++i)
                if (old >= start[i + 1]) offset += add[i] * stride[i];
            return offset;
        };
        auto next = [&](unsigned i) -> int64_t {
            if (i == Code) return relocate(get(data, 84)) + extra[i].size();
            return relocate(start[i]) + stride[i] * count[i] + extra[i].size();
        };
        const auto first = next(States);
        const int64_t destination = relocate(get(data, spawn));
        append(extra[Groups], {group, first, n, first});
        for (unsigned i = 0; i < n; ++i) {
            const auto& step = steps[i];
            auto size = static_cast<int64_t>(step.commands.size());
            append(extra[States], {i, next(Links), step.exit_on_failure ? 2 : 1, size ? next(Commands) : -1,
                                   size, -1, 0, -1, 0});
            for (auto& cmd : step.commands) {
                append(extra[Commands],
                       {(int64_t(cmd.id) << 32) | 1, next(Arguments), int64_t(cmd.args.size())});
                for (auto arg : cmd.args) {
                    const bool input = arg == UINT32_MAX;
                    append(extra[Arguments], {next(Code), input ? 3 : 6});
                    auto& code = extra[Code];
                    if (input) {
                        // Reuse the invader helper's first spawn point.
                        code.insert(code.end(), {0x41, 0xb8, 0xa1});
                    } else {
                        code.push_back(0x82);
                        code.resize(code.size() + 4);
                        put(code, code.size() - 4, arg);
                        code.push_back(0xa1);
                    }
                }
            }
            append(extra[Links], {next(Conditions)});
            append(extra[Conditions], {i + 1 == n ? destination : first + 72 * (i + 1), -1, 0, -1, 0,
                                       next(Code), int64_t(step.condition.size())});
            extra[Code].insert(extra[Code].end(), step.condition.begin(), step.condition.end());
            if (step.exit_on_failure) {
                // A nonmember must still finish the invader's original helper.
                append(extra[Links], {next(Conditions)});
                append(extra[Conditions], {destination, -1, 0, -1, 0, next(Code), 2});
                extra[Code].insert(extra[Code].end(), {0x41, 0xa1});
            }
        }
        // Multi-state groups end with a duplicate of their initial state.
        extra[States].resize((n + 1) * 72);
        std::copy_n(extra[States].begin(), 72, extra[States].begin() + n * 72);

        const std::initializer_list<unsigned> offsets[] = {{8, 24}, {8, 24, 40, 56}, {0, 8, 24, 40}, {8}, {0},
                                                           {0}};
        for (unsigned i = 0; i < Code; ++i) {
            require(extra[i].size() == add[i] * stride[i]);
            for (unsigned p = start[i]; p < start[i + 1]; p += stride[i]) {
                for (auto field : offsets[i]) {
                    unsigned addr = base + p + field;
                    const auto old = get(data, addr);
                    if (old != UINT32_MAX) put(data, addr, relocate(old));
                }
            }
            put(data, 40 + i * 8, count[i] + add[i]);
        }
        const auto name = get(data, 84);
        if (extra[Code].size() % 2) extra[Code].push_back(0);
        const unsigned delta = relocate(start[Code]) - start[Code] + extra[Code].size();
        put(data, 76, relocate(start[Links]));
        put(data, base + 32, count[Groups] + 1);
        for (unsigned p : {20u, 84u, 92u, 100u, base + 40})
            put(data, p, get(data, p) + delta);
        data.insert(data.begin() + base + name, extra[Code].begin(), extra[Code].end());
        for (int i = Links; i >= 0; --i)
            data.insert(data.begin() + base + start[i + 1], extra[i].begin(), extra[i].end());
        return first;
    }
};

void prepare_guard(MapFiles& map, unsigned i, bool covenant) {
    auto& e = map.event;
    unsigned helper = sentinel_maps[i].helper;
    auto spawn = e.state(helper, 1);
    require(get(e.data, Event::base + get(e.data, Event::base + spawn + 24) + 4) == 131741);
    // GetStateTime(3) >= 8. A separate transition checks GetPlayerCovenant() == 4.
    Bytes wait = {0x43, 0x84, 0xa6, 0x81, 0, 0, 0, 0, 0, 0, 0, 0, 0x94, 0x40, 0x96, 0xa1};
    put(wait, 4, 8.0);
    const Bytes yes = {0x41, 0xa1};
    std::vector<SentinelEvent::Step> steps;
    if (covenant)
        steps.push_back({{}, {0x82, 0x39, 0xfd, 1, 0, 0x84, 0xa6, 0x44, 0x95, 0x40, 0x96, 0xa1}, true});
    steps.push_back({{}, wait});
    if (areas[i].zones) steps.back().commands.push_back({131703, {blue_gen, UINT32_MAX}});
    steps.push_back({{{131741, {blue_gen}}}, yes});
    map.assist = SentinelEvent(e.data).install(e.condition(spawn), steps);
    map.branch = e.condition(e.state(helper, 1));
    map.resume = get(e.data, map.branch);
}

#include "vonline_signs.inc"

struct CovenantArea {
    const char* map;
    const char* label;
    unsigned group;
    unsigned src_gen;
    unsigned src_gen2;
    unsigned priv_gen;
    unsigned priv_reg;
    unsigned base_enemy;
    float hp_scale;
    unsigned drop_lot;
    unsigned ai1;
    unsigned ai2;
    bool rat;
};
constexpr CovenantArea covenant_areas[] = {
    {"10_16", "Bell Keeper (Belfry Luna)", 111284, 541, 0, bell_gen, bell_reg, 694002, 0.95f, lot_bell_keeper,
     820024, 820004, false},
    {"10_19", "Bell Keeper (Belfry Sol)", 111284, 570, 0, bell_gen, bell_reg, 694005, 1.00f, lot_bell_keeper,
     820025, 820004, false},
    {"10_33", "Rat King (Doors of Pharros)", 118220, 630, 631, rat_gen, rat_reg, 694007, 0.85f, lot_rat_king,
     820024, 820004, true},
    {"10_34", "Rat King (Grave of Saints)", 118220, 640, 641, rat_gen, rat_reg, 694002, 0.78f, lot_rat_king,
     820024, 820004, true},
};

struct CovenantDeck {
    std::string param_path;
    const char* label;
    unsigned priv_reg;
    unsigned first_idx;
    unsigned pool;
    unsigned last_pick;
};

struct Session {
    std::mt19937 random;
    unsigned chance;
    Roster roster;
    unsigned sentinel_first = 0;
    unsigned arbiter_first = 0;
    unsigned blood_first = 0;
    bool has_covenants = false;
    bool has_covenant_lots = false;
    SignDeck signs;
    std::vector<CovenantDeck> covenant_decks;
    std::array<MapFiles, std::size(areas)> maps;
    std::map<std::string, Bytes, std::less<>> fixed;
    std::filesystem::path game;
    unsigned summon = 0;
    std::mt19937 defenders;
    std::mt19937 covenants_rng;

    void rebuild_tables(bool blue) {
        fixed[regulation] = build_regulation(load(game / regulation, 0x2a28af25), roster, blue,
                                             has_covenant_lots);
        for (auto locale : {"english", "chinese", "french", "germany", "italian", "japanese", "korean",
                            "neutralspanish", "polish", "portuguese", "russian", "spanish"}) {
            auto path = std::string("menu/text/") + locale + "/npcmenu.fmg";
            if (std::filesystem::exists(game / path)) fixed[path] = build_names(load(game / path), roster);
        }
        require(fixed.size() > 1);
    }

    Bytes& fixed_file(const std::string& path) {
        auto [it, inserted] = fixed.try_emplace(path);
        if (inserted) it->second = load(game / path);
        return it->second;
    }

    void enable_sentinel(unsigned mode, unsigned percent) {
        auto blue = roll(defenders, true);
        sentinel_first = first_enemy + static_cast<unsigned>(roster.size());
        roster.insert(roster.end(), blue.begin(), blue.end());
        rebuild_tables(true);
        for (unsigned i = 0; i < maps.size(); ++i) {
            auto& m = maps[i];
            auto suffix = std::string("_m") + areas[i].map + "_00_00.param";
            auto& gen = fixed.at("param/generatorparam" + suffix);
            auto& locations = fixed.at("param/generatorlocation" + suffix);
            const auto red = areas[i].generator;
            const auto guard = clone_row(gen, red, blue_gen, 160);
            put(gen, guard + 8, blue_reg);
            gen[guard + 3] = 225;
            put(gen, guard + 92, 0u);
            clone_row(locations, red, blue_gen, 32);
            m.blue_row = clone_row(m.registration, m.source_reg_id, blue_reg, 16);
            // Upgraded SotFS co-op human AI (supports spells, bows, shields, and melee).
            put(m.registration, m.blue_row + 4, 810024u);
            put(m.registration, m.blue_row + 8, 810004u);
            m.row = param_row(m.registration, invader_reg);
            prepare_guard(m, i, mode == 2);
        }
        summon = percent;
    }

    void enable_covenants() {
        has_covenants = true;
        has_covenant_lots = true;
        // 1. Add Blue Sentinel Arbiter (role 6) and Brotherhood of Blood Aura (role 10) variants
        //    for all 15 Virtual Invader maps when Virtual Invaders is active.
        if (chance > 0) {
            for (unsigned i = 0; i < count; ++i)
                roster[i].drop_lot = lot_invader_effigy;
            constexpr const char* arbiter_prefixes[] = {"Arbiter", "Just", "Law", "Ward", "Vigil", "Crest"};
            constexpr const char* blood_prefixes[] = {"Blood", "Crimson", "Scarlet", "Gore", "Bane", "Dread"};
            auto arbiters = roll_themed(covenants_rng, static_cast<unsigned>(std::size(areas) * 2),
                                        arbiter_prefixes, std::size(arbiter_prefixes), 694002, 1.0f, false,
                                        lot_blue_fidelity);
            auto bloods = roll_themed(covenants_rng, static_cast<unsigned>(std::size(areas) * 2),
                                      blood_prefixes, std::size(blood_prefixes), 694002, 1.0f, false,
                                      lot_red_spite);
            for (unsigned i = 0; i < std::size(areas); ++i) {
                for (unsigned k = 0; k < 2; ++k) {
                    arbiters[i * 2 + k].base_enemy = areas[i].enemy;
                    bloods[i * 2 + k].base_enemy = areas[i].enemy;
                }
            }
            arbiter_first = first_enemy + static_cast<unsigned>(roster.size());
            roster.insert(roster.end(), arbiters.begin(), arbiters.end());
            blood_first = first_enemy + static_cast<unsigned>(roster.size());
            roster.insert(roster.end(), bloods.begin(), bloods.end());

            for (unsigned i = 0; i < maps.size(); ++i) {
                auto& m = maps[i];
                const unsigned inv_off = param_row(m.registration, invader_reg);
                Bytes reg_tpl(m.registration.begin() + inv_off, m.registration.begin() + inv_off + 16);
                unsigned ar = add_sign_row(m.registration, arbiter_reg, reg_tpl);
                put(m.registration, ar, arbiter_first + i * 2);
                unsigned br = add_sign_row(m.registration, blood_reg, reg_tpl);
                put(m.registration, br, blood_first + i * 2);
                m.row = param_row(m.registration, invader_reg);
                if (summon) m.blue_row = param_row(m.registration, blue_reg);
            }
        }

        // 2. Wire native covenant territory guardians:
        //    Bell Keepers (role 11) in Belfry Luna (m10_16) & Belfry Sol (m10_19),
        //    Rat King Guardians (role 12) in Doors of Pharros (m10_33) & Grave of Saints (m10_34).
        constexpr const char* bell_prefixes[] = {"Bell", "Clang", "Tower", "Chime"};
        constexpr const char* rat_prefixes[] = {"Rat", "Vermin", "Burrow", "Gnaw"};
        auto bell_pool = roll_themed(covenants_rng, variants * 2, bell_prefixes, 4, 694002, 1.0f, false,
                                     lot_bell_keeper);
        auto rat_pool = roll_themed(covenants_rng, variants * 2, rat_prefixes, 4, 694002, 0.85f, false,
                                    lot_rat_king);
        unsigned bell_cursor = 0, rat_cursor = 0;
        for (const auto& ca : covenant_areas) {
            const unsigned first_idx = static_cast<unsigned>(roster.size());
            auto& pool = ca.rat ? rat_pool : bell_pool;
            unsigned& cursor = ca.rat ? rat_cursor : bell_cursor;
            for (unsigned k = 0; k < variants; ++k) {
                Persona p = pool[cursor++];
                p.base_enemy = ca.base_enemy;
                p.hp_scale = ca.hp_scale;
                p.drop_lot = ca.drop_lot;
                roster.push_back(std::move(p));
            }

            const std::string name = std::string("m") + ca.map + "_00_00";
            const std::string suffix = "_" + name + ".param";
            const std::string gen_path = "param/generatorparam" + suffix;
            const std::string loc_path = "param/generatorlocation" + suffix;
            const std::string reg_path = "param/generatorregistparam" + suffix;
            const std::string esd_path = "ezstate/event_" + name + ".esd";

            MapFiles* invasion = nullptr;
            for (auto& m : maps)
                if (m.param == reg_path) invasion = &m;

            auto& gen = fixed_file(gen_path);
            auto& loc = fixed_file(loc_path);
            auto& reg = invasion ? invasion->registration : fixed_file(reg_path);
            auto& esd = invasion ? invasion->event.data : fixed_file(esd_path);

            const unsigned src_gen_off = param_row(gen, ca.src_gen);
            Bytes gen_tpl(gen.begin() + src_gen_off, gen.begin() + src_gen_off + 160);
            const unsigned ng = add_sign_row(gen, ca.priv_gen, gen_tpl);
            put(gen, ng + 8, ca.priv_reg);
            put(gen, ng + 92, 0u);

            const unsigned src_loc_off = param_row(loc, ca.src_gen);
            Bytes loc_tpl(loc.begin() + src_loc_off, loc.begin() + src_loc_off + 32);
            add_sign_row(loc, ca.priv_gen, loc_tpl);

            Bytes reg_tpl(16, 0);
            put(reg_tpl, 0, first_enemy + first_idx);
            put(reg_tpl, 4, ca.ai1);
            put(reg_tpl, 8, ca.ai2);
            add_sign_row(reg, ca.priv_reg, reg_tpl);

            if (invasion) {
                invasion->row = param_row(reg, invader_reg);
                if (summon) invasion->blue_row = param_row(reg, blue_reg);
            }

            Event ev{esd};
            if (!ca.src_gen2) {
                ev.replace_call_u32_arg(ev.state(ca.group, 1), ca.src_gen, ca.priv_gen);
            } else {
                ev.replace_call_u32_arg(ev.state(ca.group, 2), ca.src_gen, ca.priv_gen);
                ev.replace_call_u32_arg(ev.state(ca.group, 3), ca.src_gen2, ca.priv_gen);
            }
            esd = std::move(ev.data);

            covenant_decks.push_back({reg_path, ca.label, ca.priv_reg, first_idx, variants, variants});
        }

        rebuild_tables(summon != 0);
    }

    void shuffle_covenants(std::string_view path, Bytes& reg) {
        for (auto& d : covenant_decks) {
            if (d.param_path != path) continue;
            unsigned pick = std::uniform_int_distribution<unsigned>(0, d.pool - 1)(covenants_rng);
            if (pick == d.last_pick && d.pool > 1) pick = (pick + 1) % d.pool;
            d.last_pick = pick;
            const unsigned idx = d.first_idx + pick;
            put(reg, param_row(reg, d.priv_reg), first_enemy + idx);
            std::printf("Covenants: %s persona %s loadout %u\n", d.label, roster[idx].name.c_str(),
                        roster[idx].gear + 1);
        }
    }

    Session(const std::filesystem::path& root, unsigned percent, unsigned seed)
        : random(seed), chance(percent), game(root) {
        signs.rng.seed(seed ^ 0x476f6c64u);
        defenders.seed(seed ^ 0x426c7565u);
        covenants_rng.seed(seed ^ 0x436f7665u);
        if (!percent) return;
        roster = roll(random);
        rebuild_tables(false);
        for (unsigned i = 0; i < maps.size(); ++i) {
            const auto& a = areas[i];
            maps[i].init(root, a);
            // Clone Forlorn's generator and location to private ID 9998 with its
            // one-shot flag cleared, leaving vanilla Forlorn's generator intact.
            auto suffix = std::string("_m") + a.map + "_00_00.param";
            auto gen_path = "param/generatorparam" + suffix;
            auto loc_path = "param/generatorlocation" + suffix;
            auto& gen = fixed[gen_path];
            gen = load(root / gen_path, a.generator_crc);
            auto& loc = fixed[loc_path];
            loc = load(root / loc_path, sentinel_maps[i].location_crc);
            const auto inv = clone_row(gen, a.generator, invader_gen, 160);
            require(get(gen, inv + 92) != 0);
            put(gen, inv + 8, invader_reg);
            put(gen, inv + 92, 0u);
            clone_row(loc, a.generator, invader_gen, 32);
        }
    }

    unsigned draw(unsigned limit) { return std::uniform_int_distribution<unsigned>(0, limit - 1)(random); }

    unsigned pick_invader_reg(const char* map_code) {
        if (!has_covenants) return invader_reg;
        if (const char* env = std::getenv("DCP_INVADER_FLAVOR"); env && *env) {
            if (!std::strcmp(env, "arbiter")) return arbiter_reg;
            if (!std::strcmp(env, "blood")) return blood_reg;
            if (!std::strcmp(env, "red")) return invader_reg;
        }
        unsigned sin_level = vonline_world_sinner_level();
        if (const char* senv = std::getenv("DCP_SINNER_LEVEL"); senv && *senv) {
            sin_level = static_cast<unsigned>(std::strtoul(senv, nullptr, 10));
        }
        const unsigned arbiter_pct = (sin_level >= 2u) ? 60u : (sin_level == 1u ? 40u : 15u);
        const unsigned blood_pct = (sin_level >= 2u) ? 20u : (sin_level == 1u ? 25u : 30u);
        const unsigned r = std::uniform_int_distribution<unsigned>(0, 99)(covenants_rng);
        unsigned chosen = invader_reg;
        const char* kind = "Dark Spirit";
        if (r < arbiter_pct) {
            chosen = arbiter_reg;
            kind = "Blue Arbiter";
        } else if (r < arbiter_pct + blood_pct) {
            chosen = blood_reg;
            kind = "Blood Aura";
        }
        std::printf("Covenants: m%s invader flavor %s (sin=%u)\n", map_code, kind, sin_level);
        return chosen;
    }

    static InvaderFile snapshot(const Bytes& data) {
        auto* p = static_cast<uint8_t*>(std::malloc(data.size()));
        if (!p) throw std::bad_alloc();
        std::memcpy(p, data.data(), data.size());
        return {p, data.size()};
    }

    InvaderFile open(std::string_view path) {
        if (auto it = fixed.find(path); it != fixed.end()) {
            if (has_covenants && chance > 0) {
                for (unsigned i = 0; i < maps.size(); ++i) {
                    const auto gen_path = std::string("param/generatorparam_m") + areas[i].map + "_00_00.param";
                    if (path == gen_path) {
                        const unsigned off = param_row(it->second, invader_gen);
                        put(it->second, off + 8, pick_invader_reg(areas[i].map));
                        break;
                    }
                }
            }
            shuffle_covenants(path, it->second);
            signs.shuffle(path, it->second);
            return snapshot(it->second);
        }
        for (unsigned i = 0; i < maps.size(); ++i) {
            auto& m = maps[i];
            const Area& a = areas[i];
            if (!chance) break;
            if (path == m.param) {
                unsigned pick = draw(variants);
                if (pick == m.previous) pick = (pick + 1 + draw(variants - 1)) % variants;
                m.previous = pick;
                unsigned id = i * variants + pick;
                put(m.registration, param_row(m.registration, invader_reg), first_enemy + id);
                std::printf("Invaders: m%s persona %s loadout %u\n", a.map, roster[id].name.c_str(),
                            roster[id].gear + 1);
                if (has_covenants && arbiter_first && blood_first) {
                    unsigned ap = std::uniform_int_distribution<unsigned>(0, 1)(covenants_rng);
                    unsigned bp = std::uniform_int_distribution<unsigned>(0, 1)(covenants_rng);
                    put(m.registration, param_row(m.registration, arbiter_reg), arbiter_first + i * 2 + ap);
                    put(m.registration, param_row(m.registration, blood_reg), blood_first + i * 2 + bp);
                }
                if (summon) {
                    auto guard = std::uniform_int_distribution<unsigned>(0, variants - 1)(defenders);
                    if (guard == m.last_blue) guard = (guard + 1) % variants;
                    m.last_blue = guard;
                    auto blue_idx = (sentinel_first - first_enemy) + i * variants + guard;
                    put(m.registration, param_row(m.registration, blue_reg), first_enemy + blue_idx);
                    std::printf("Sentinels: m%s persona %s loadout %u\n", a.map,
                                roster[blue_idx].name.c_str(), roster[blue_idx].gear + 1);
                }
                shuffle_covenants(path, m.registration);
                signs.shuffle(path, m.registration);
                return snapshot(m.registration);
            }
            if (path == m.script) {
                const bool armed = draw(100) < chance;
                unsigned zone = a.zones ? draw(a.zones) : 0;
                if (summon) {
                    bool help = armed && std::uniform_int_distribution<unsigned>(0, 99)(defenders) < summon;
                    put(m.event.data, m.branch, help ? m.assist : m.resume);
                    std::printf("Sentinels: m%s %s\n", a.map, help ? "eligible" : "skipped");
                }
                const unsigned state = armed ? (a.zones ? m.zone_id(a, zone) : 2) : 1;
                put(m.event.data, m.event.condition(m.event.state(a.group, 0)),
                    m.event.state(a.group, state));
                std::printf("Invaders: m%s %s (%u%%, zone %u)\n", a.map, armed ? "armed" : "skipped",
                            chance, zone + 1);
                return snapshot(m.event.data);
            }
        }
        return {};
    }
};
std::unique_ptr<Session> session;
std::mutex open_lock;

unsigned configured_seed() {
    unsigned seed = std::random_device{}();
    if (const char* value = std::getenv("DCP_INVADER_SEED")) {
        unsigned requested;
        const char* end = value + std::strlen(value);
        auto result = std::from_chars(value, end, requested);
        if (result.ec == std::errc{} && result.ptr == end) seed = requested;
    }
    return seed;
}

std::string_view relative(const char* path) {
    std::string_view s(path);
    if (s.starts_with("/app0/")) s.remove_prefix(6);
    if (s.starts_with("/hostapp/")) s.remove_prefix(9);
    return s;
}
} // namespace

void invader_configure(const char* app0, int percent) {
    session.reset();
    if (!app0 || percent <= 0 || percent > 100) return;
    try {
        const unsigned seed = configured_seed();
        session = std::make_unique<Session>(std::filesystem::path(reinterpret_cast<const char8_t*>(app0)),
                                            percent, seed);
        std::printf("Invaders: %zu maps, %u personas (private gen %u), %d%% per load, seed %u\n",
                    std::size(areas), count, invader_gen, percent, seed);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Invaders: using stock files (%s)\n", e.what());
    }
}

int invader_prepare_sentinel(int mode, int percent) {
    if (!session || !session->chance || (mode != 1 && mode != 2) || percent < 1 || percent > 100) return 0;
    try {
        session->enable_sentinel(mode, percent);
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Sentinel: reverting to stock files (%s)\n", e.what());
        session.reset();
        return 0;
    }
}

int invader_prepare_covenants(const char* app0) {
    if (!app0) return 0;
    try {
        auto next =
            session ? std::make_unique<Session>(*session)
                    : std::make_unique<Session>(std::filesystem::path(reinterpret_cast<const char8_t*>(app0)),
                                                0, configured_seed());
        next->enable_covenants();
        std::printf("Covenants: %zu territories (Bell Keepers + Rat King)%s\n",
                    std::size(covenant_areas),
                    next->chance ? " + Blue Arbiters & Blood Aura invaders" : "");
        session = std::move(next);
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Covenants: disabled (%s)\n", e.what());
        return 0;
    }
}

int invader_prepare_signs(const char* app0, int mode, int gold, int duels) {
    if (!app0 || mode < 0 || mode > 3 || duels < 0 || duels > 3 || (!mode && !duels) ||
        gold < 0 || gold > 100 || gold % 25)
        return 0;
    try {
        auto next =
            session ? std::make_unique<Session>(*session)
                    : std::make_unique<Session>(std::filesystem::path(reinterpret_cast<const char8_t*>(app0)),
                                                0, configured_seed());
        auto& s = *next;
        SignBuilder builder(s.game, static_cast<unsigned>(mode), static_cast<unsigned>(gold),
                            static_cast<unsigned>(duels));
        if (mode) {
            auto friends = roll(s.signs.rng, false, true);
            for (unsigned i = 0; i < friends.size(); ++i)
                friends[i].hp_scale = sign_tier_hp_scale[i / sign_per_tier];
            s.signs.first = first_enemy + static_cast<unsigned>(s.roster.size());
            s.roster.insert(s.roster.end(), friends.begin(), friends.end());
        }
        if (duels) {
            s.has_covenant_lots = true;
            constexpr const char* red_prefixes[] = {"Duel", "Blade", "Vile", "Grim", "Fierce", "Cruel"};
            constexpr const char* dragon_prefixes[] = {"Scale", "Wyrm", "Drake", "Claw", "Talon", "Flame"};
            auto all_reds = roll_themed(s.signs.rng, sign_tiers * duel_per_kind_tier, red_prefixes,
                                        std::size(red_prefixes), 694002, 1.0f, false, lot_red_spite);
            auto all_dragons = roll_themed(s.signs.rng, sign_tiers * duel_per_kind_tier, dragon_prefixes,
                                           std::size(dragon_prefixes), 694002, 1.0f, true, lot_dragon_scale);
            s.signs.duel_first = first_enemy + static_cast<unsigned>(s.roster.size());
            for (unsigned t = 0; t < sign_tiers; ++t) {
                for (unsigned k = 0; k < duel_per_kind_tier; ++k) {
                    Persona p = all_reds[t * duel_per_kind_tier + k];
                    p.hp_scale = duel_tier_hp_scale[t];
                    s.roster.push_back(std::move(p));
                }
                for (unsigned k = 0; k < duel_per_kind_tier; ++k) {
                    Persona p = all_dragons[t * duel_per_kind_tier + k];
                    p.hp_scale = duel_tier_hp_scale[t];
                    s.roster.push_back(std::move(p));
                }
            }
        }
        s.rebuild_tables(s.summon != 0);
        unsigned total_friendly = 0, total_duels = 0;
        for (auto map :
             {"10_10", "10_14", "10_15", "10_16", "10_17", "10_18", "10_19", "10_23", "10_25", "10_27",
              "10_29", "10_31", "10_32", "20_10", "20_11", "20_21", "20_24", "50_35", "50_36", "50_37"}) {
            const bool friendly_ok = std::strcmp(map, "10_29") != 0;
            try {
                total_friendly += builder.add(s, map, &total_duels, friendly_ok);
            } catch (...) {
                std::fprintf(stderr, "Signs: map %s failed validation\n", map);
                throw;
            }
        }
        if (mode) {
            std::printf("Signs: %u co-op locations on %zu maps (4 scaled tiers), %d%% gold\n",
                        total_friendly, s.signs.rows.size(), gold);
        }
        if (duels) {
            std::printf("Duels: %u hostile duel signs (%s) across %zu maps\n", total_duels,
                        duels == 3 ? "Red + Dragon" : (duels == 2 ? "Dragon Eyes" : "Red Signs"),
                        s.signs.rows.size());
        }
        session = std::move(next);
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Signs: disabled (%s)\n", e.what());
        return 0;
    }
}

InvaderFile invader_open(const char* path) {
    if (!session) return {};
    try {
        std::lock_guard guard(open_lock);
        return session->open(relative(path));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Invaders: cannot open %s (%s)\n", path, e.what());
        return {};
    }
}

size_t invader_size(const char* path) {
    if (!session) return 0;
    const auto name = relative(path);
    for (const auto& map : session->maps) {
        if (map.param.empty()) break;
        if (name == map.param) return map.registration.size();
        if (name == map.script) return map.event.data.size();
    }
    auto it = session->fixed.find(name);
    return it == session->fixed.end() ? 0 : it->second.size();
}
