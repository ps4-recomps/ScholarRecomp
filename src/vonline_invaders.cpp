// Local, opt-in CUSA01589 1.02 Forlorn encounters. All edits live in memory.
#include "vonline_invaders.h"
#include "vonline_fashion.h"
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
};
// Zero zones denotes the fixed encounter in m10_23. Two other maps reference
// these enemies without an invasion event. Leave their generators untouched.
constexpr Area areas[] = {
    {"10_10", 0xc25fb429, 0x0c02a358, 4001000, 694000, 4, 0x5c2fb44e, 923},
    {"10_14", 0x81ca88a0, 0xcf2c4ae1, 4012000, 694008, 4, 0x9caa3c6e, 926},
    {"10_16", 0x0ff13f6f, 0xf1045a0c, 4017000, 694002, 3, 0xdce42dc9, 932},
    {"10_17", 0xfdf14154, 0xde011836, 4002000, 694004, 6, 0x075fdb69, 935},
    {"10_19", 0xc0130bf8, 0xe52ece93, 4021000, 694005, 2, 0x59547760, 941},
    {"10_23", 0x8a15c8eb, 0xb4f186e3, 4000000, 694003, 0, 0xda9cd25b, 944},
    {"10_25", 0xac37aaba, 0xb540cd43, 4006000, 694006, 1, 0x598ac545, 947},
    {"10_27", 0x7cabe668, 0x6089657c, 4006000, 695005, 3, 0x4a939ff6, 950},
    {"10_32", 0x9e3427e8, 0x2d7bbddd, 4011000, 694007, 2, 0xdcbb7396, 956},
    {"20_11", 0x3ecc7542, 0x00d03177, 4001000, 695002, 3, 0xb2a135b1, 965},
    {"20_21", 0x88e778fc, 0x6e0b344a, 4012000, 695001, 3, 0x9960abb7, 968},
    {"20_24", 0xfc94e4cc, 0xffb94fd9, 4020000, 695003, 2, 0xc4ad5192, 971},
    {"50_35", 0x47aff818, 0x98e2ce10, 4000000, 695006, 5, 0x45df24a9, 974},
    {"50_36", 0xa0c557b2, 0xd1e67960, 4000000, 695007, 3, 0xa28233a9, 977},
    {"50_37", 0x082743db, 0x26bb4839, 4000000, 695008, 3, 0xbdec0d48, 980},
};
constexpr unsigned variants = 4;
constexpr unsigned count = std::size(areas) * variants;
constexpr unsigned first_enemy = 900000, first_npc = 8981;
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

struct Persona {
    std::string name;
    unsigned gear;
};
using Roster = std::vector<Persona>;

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
        roster[i] = {handles[i], gear[i]};
    }
    return roster;
}

// Append sorted private IDs, relocating the row directory and the shared empty
// name at the end of each PARAM. Never replace the two vanilla Forlorn rows.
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
            const unsigned j = i - n, base = j < count ? areas[j / variants].enemy : 810006;
            id = first + j;
            from = rows.at(enemy ? base : base / 100);
        }
        put(dst, p, id);
        put(dst, p + 8, out);
        put<uint32_t>(dst, p + 16, dst.size() - 4);
        std::copy_n(src.begin() + from, stride, dst.begin() + out);
        if (i < n) continue;
        if (enemy) {
            put(dst, out + 16, first_npc + i - n);
            put(dst, out + 348, first_npc + i - n);
        } else {
            const auto& f = kFashionLoadouts[roster[i - n].gear];
            put(dst, out + 108, f.rh1);
            put(dst, out + 120, f.lh1);
            put(dst, out + 132, f.head);
            put(dst, out + 136, f.chest);
            put(dst, out + 140, f.hands);
            put(dst, out + 144, f.legs);
        }
    }
    return dst;
}

#if defined(_WIN32) || defined(__ANDROID__)
unsigned param_row(const Bytes& data, unsigned id, unsigned base = 0) {
    for (unsigned i = 0; i < get<uint16_t>(data, base + 10); ++i) {
        unsigned p = base + 64 + i * 24;
        if (get(data, p) == id) return base + get(data, p + 8);
    }
    throw std::runtime_error("missing sentinel row");
}
#endif

Bytes build_regulation(Bytes dcx, const Roster& roster, bool blue = false, bool signs = false) {
    (void)signs;
    uLongf length = __builtin_bswap32(get(dcx, 28));
    require(length == 9102020);
    Bytes b(length);
    require(uncompress(b.data(), &length, dcx.data() + 76, dcx.size() - 76) == Z_OK && length == b.size());
    const unsigned n = get(b, 12);
    for (unsigned index : {85u, 164u}) {
        const unsigned p = 64 + index * 24, off = get(b, p + 16), len = get(b, p + 8);
        require(off + len <= b.size());
        Bytes updated = extend(Bytes(b.begin() + off, b.begin() + off + len), index == 85, roster);
        b.insert(b.begin() + off + len, updated.size() - len, 0);
        std::copy(updated.begin(), updated.end(), b.begin() + off);
        put<uint64_t>(b, p + 8, updated.size());
        for (unsigned j = 0; j < n; ++j) {
            const unsigned q = 64 + j * 24 + 16;
            if (get(b, q) > off) put<uint32_t>(b, q, get(b, q) + updated.size() - len);
        }
    }
#if defined(_WIN32) || defined(__ANDROID__)
    if (blue) {
        // Role 3 is separate from the offline white and shade summon roles.
        const auto role = param_row(b, 3, get(b, 64 + 35 * 24 + 16));
        require(get(b, role) == 7);
        if (signs) {
            // Keep the Sentinel on role 3. Give unused co-op role 4 the
            // original gold appearance and full-length summon timer.
            const auto gold = param_row(b, 4, get(b, 64 + 35 * 24 + 16));
            require(gold == role + 96 && get(b, gold) == 6);
            std::copy_n(b.begin() + role, 96, b.begin() + gold);
        }
        put(b, role, 3u);
    }
#else
    (void)blue;
#endif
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
};

struct MapFiles {
    Event event;
    Bytes registration;
    unsigned row = 0, previous = variants;
    std::string script, param;
#if defined(_WIN32) || defined(__ANDROID__)
    unsigned assist = 0, branch = 0, resume = 0, blue_row = 0, last_blue = variants;
#endif

    void init(const std::filesystem::path& root, const Area& a) {
        script = std::string("ezstate/event_m") + a.map + "_00_00.esd";
        param = std::string("param/generatorregistparam_m") + a.map + "_00_00.param";
        event.data = load(root / script, a.event_crc);
        registration = load(root / param, a.registration_crc);
        for (unsigned j = 0; j < get<uint16_t>(registration, 10); ++j) {
            const unsigned p = get(registration, 64 + 24 * j + 8);
            if (get(registration, p) == a.enemy) row = p;
        }
        require(row != 0);
        const auto finish = event.state(a.group, 1);
        if (!a.zones) {
            // The fixed encounter writes its completion flag immediately after
            // the summon. Keep only the summon command in that state.
            const auto spawn = Event::base + event.state(2147483585, 1);
            const auto cmds = Event::base + get(event.data, spawn + 24);
            require(get(event.data, spawn + 32) == 2 && get(event.data, cmds + 4) == 131741 &&
                    get(event.data, cmds + 28) == 130101);
            put(event.data, spawn + 32, 1u);
        }
        for (unsigned i = 0; i < a.zones; ++i) {
            const auto zone = event.state(a.group, zone_id(a, i));
            const auto preset = event.call(zone);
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

#if defined(_WIN32) || defined(__ANDROID__)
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

    unsigned install(unsigned spawn, const std::vector<Step>& steps) {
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
        const int64_t destination = spawn ? int64_t(relocate(get(data, spawn))) : -1;
        append(extra[Groups], {spawn ? 2147483000 : 118199, first, n, first});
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

constexpr unsigned blue_gen = 9999;
constexpr unsigned blue_reg = 99999999;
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
#endif

#ifdef _WIN32
#include "vonline_signs.inc"
#endif

struct Session {
    std::mt19937 random;
    unsigned chance;
    Roster roster;
#ifdef _WIN32
    SignDeck signs;
#endif
    std::array<MapFiles, std::size(areas)> maps;
    std::map<std::string, Bytes, std::less<>> fixed;
#if defined(_WIN32) || defined(__ANDROID__)
    std::filesystem::path game;
    unsigned summon = 0;
    std::mt19937 defenders;

    void enable_sentinel(unsigned mode, unsigned percent) {
        auto blue = roll(defenders, true);
        roster.insert(roster.end(), blue.begin(), blue.end());
        for (auto& [path, file] : fixed) {
            if (path.ends_with("npcmenu.fmg")) file = build_names(load(game / path), roster);
        }
        fixed[regulation] = build_regulation(load(game / regulation, 0x2a28af25), roster, true);
        for (unsigned i = 0; i < maps.size(); ++i) {
            auto& m = maps[i];
            auto suffix = std::string("_m") + areas[i].map + "_00_00.param";
            auto& gen = fixed.at("param/generatorparam" + suffix);
            auto loc = "param/generatorlocation" + suffix;
            auto& locations = fixed[loc];
            locations = load(game / loc, sentinel_maps[i].location_crc);
            const auto red = areas[i].generator;
            const auto guard = clone_row(gen, red, blue_gen, 160);
            const auto source = get(gen, guard + 8);
            put(gen, guard + 8, blue_reg);
            gen[guard + 3] = 225;
            clone_row(locations, red, blue_gen, 32);
            m.blue_row = clone_row(m.registration, source, blue_reg, 16);
            put(m.registration, m.blue_row + 4, 810010u);
            put(m.registration, m.blue_row + 8, 810000u);
            m.row = param_row(m.registration, source);
            prepare_guard(m, i, mode == 2);
        }
        summon = percent;
    }
#endif

    Session(const std::filesystem::path& root, unsigned percent, unsigned seed)
        : random(seed), chance(percent), roster(roll(random)) {
#if defined(_WIN32) || defined(__ANDROID__)
        game = root;
#ifdef _WIN32
        signs.rng.seed(seed ^ 0x476f6c64u);
#endif
        defenders.seed(seed ^ 0x426c7565u);
#endif
        fixed[regulation] = build_regulation(load(root / regulation, 0x2a28af25), roster);
        for (auto locale : {"english", "chinese", "french", "germany", "italian", "japanese", "korean",
                            "neutralspanish", "polish", "portuguese", "russian", "spanish"}) {
            auto path = std::string("menu/text/") + locale + "/npcmenu.fmg";
            if (std::filesystem::exists(root / path)) fixed[path] = build_names(load(root / path), roster);
        }
        require(fixed.size() > 1);
        if (!percent) return;
        for (unsigned i = 0; i < maps.size(); ++i) {
            maps[i].init(root, areas[i]);
            // Detach only this generator's one-shot event flag, including on
            // a previously visited map. Keep the summon type and AI intact.
            const auto& a = areas[i];
            auto path = std::string("param/generatorparam_m") + a.map + "_00_00.param";
            auto& data = fixed[path];
            data = load(root / path, a.generator_crc);
            unsigned row = 0;
            for (unsigned j = 0; j < get<uint16_t>(data, 10); ++j) {
                if (get(data, 64 + 24 * j) == a.generator) row = get(data, 72 + 24 * j);
            }
            require(row && get(data, row + 92) != 0);
            put(data, row + 92, 0u);
        }
    }

    unsigned draw(unsigned limit) { return std::uniform_int_distribution<unsigned>(0, limit - 1)(random); }

    static InvaderFile snapshot(const Bytes& data) {
        auto* p = static_cast<uint8_t*>(std::malloc(data.size()));
        if (!p) throw std::bad_alloc();
        std::memcpy(p, data.data(), data.size());
        return {p, data.size()};
    }

    InvaderFile open(std::string_view path) {
        if (auto it = fixed.find(path); it != fixed.end()) {
#ifdef _WIN32
            signs.shuffle(path, it->second);
#endif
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
                put(m.registration, m.row, first_enemy + id);
                std::printf("Invaders: m%s persona %s loadout %u\n", a.map, roster[id].name.c_str(),
                            roster[id].gear + 1);
#if defined(_WIN32) || defined(__ANDROID__)
                if (summon) {
                    auto guard = std::uniform_int_distribution<unsigned>(0, variants - 1)(defenders);
                    if (guard == m.last_blue) guard = (guard + 1) % variants;
                    m.last_blue = guard;
                    auto blue = count + i * variants + guard;
                    put(m.registration, m.blue_row, first_enemy + blue);
                    std::printf("Sentinels: m%s persona %s loadout %u\n", a.map, roster[blue].name.c_str(),
                                roster[blue].gear + 1);
                }
#endif
#ifdef _WIN32
                signs.shuffle(path, m.registration);
#endif
                return snapshot(m.registration);
            }
            if (path == m.script) {
                const bool armed = draw(100) < chance;
                unsigned zone = a.zones ? draw(a.zones) : 0;
#if defined(_WIN32) || defined(__ANDROID__)
                if (summon) {
                    bool help = armed && std::uniform_int_distribution<unsigned>(0, 99)(defenders) < summon;
                    put(m.event.data, m.branch, help ? m.assist : m.resume);
                    std::printf("Sentinels: m%s %s\n", a.map, help ? "eligible" : "skipped");
                }
#endif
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
        unsigned seed = std::random_device{}();
        if (const char* value = std::getenv("DCP_INVADER_SEED")) {
            unsigned requested;
            const char* end = value + std::strlen(value);
            auto result = std::from_chars(value, end, requested);
            if (result.ec == std::errc{} && result.ptr == end) seed = requested;
        }
        session = std::make_unique<Session>(std::filesystem::path(reinterpret_cast<const char8_t*>(app0)),
                                            percent, seed);
        std::printf("Invaders: %zu maps, %u personas, %d%% per load, seed %u\n", std::size(areas), count,
                    percent, seed);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Invaders: using stock files (%s)\n", e.what());
    }
}

#if defined(_WIN32) || defined(__ANDROID__)
int invader_prepare_sentinel(int mode, int percent) {
    if (!session || (mode != 1 && mode != 2) || percent < 1 || percent > 100) return 0;
    try {
        session->enable_sentinel(mode, percent);
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Sentinel: reverting to stock files (%s)\n", e.what());
        session.reset();
        return 0;
    }
}
#endif

#ifdef _WIN32
int invader_prepare_signs(const char* app0, int mode, int gold) {
    if (!app0 || mode < 1 || mode > 3 || gold < 0 || gold > 100 || gold % 25) return 0;
    try {
        auto next =
            session ? std::make_unique<Session>(*session)
                    : std::make_unique<Session>(std::filesystem::path(reinterpret_cast<const char8_t*>(app0)),
                                                0, std::random_device{}());
        auto& s = *next;
        SignBuilder builder(s.game, mode, gold);
        auto friends = roll(s.signs.rng, false, true);
        s.signs.first = first_enemy + s.roster.size();
        s.roster.insert(s.roster.end(), friends.begin(), friends.end());
        for (auto& [path, file] : s.fixed)
            if (path.ends_with("npcmenu.fmg")) file = build_names(load(s.game / path), s.roster);
        s.fixed[regulation] =
            build_regulation(load(s.game / regulation, 0x2a28af25), s.roster, s.summon != 0, true);
        unsigned total = 0;
        for (auto map :
             {"10_10", "10_14", "10_15", "10_16", "10_17", "10_18", "10_19", "10_23", "10_25", "10_27",
              "10_31", "10_32", "20_10", "20_11", "20_21", "20_24", "50_35", "50_36", "50_37"}) {
            try {
                total += builder.add(s, std::string("m") + map + "_00_00");
            } catch (...) {
                std::fprintf(stderr, "Signs: map %s failed validation\n", map);
                throw;
            }
        }
        std::printf("Signs: %u locations on %zu maps, %d%% gold\n", total, s.signs.rows.size(), gold);
        session = std::move(next);
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Signs: disabled (%s)\n", e.what());
        return 0;
    }
}
#endif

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
