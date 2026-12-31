// Local, opt-in CUSA01589 1.02 Forlorn encounters. All edits live in memory.
#include "vonline_invaders.h"
#include "vonline_fashion.h"
#include <algorithm>
#include <array>
#include <charconv>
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
using Roster = std::array<Persona, count>;

Roster roll(std::mt19937& rng) {
    constexpr const char* titles[] = {"Ash",  "Rust", "Last", "Lost", "Mist", "Red",  "Dire", "Old",
                                      "Pale", "Grey", "Iron", "Salt", "Mad",  "Cold", "Dusk", "Wild"};
    constexpr const char* names[] = {"Rook",   "Bell",  "Wisp",  "Wolf",  "Fox",  "Lark", "Moth",  "Crow",
                                     "Knight", "Hound", "Thorn", "Drake", "Sage", "Fang", "Saint", "Shade"};
    std::vector<std::string> handles;
    for (auto title : titles)
        for (auto name : names)
            handles.emplace_back(std::string(title) + name);
    std::shuffle(handles.begin(), handles.end(), rng);
    std::vector<unsigned> gear;
    for (unsigned i = 0; i < FASHION_COUNT; ++i)
        gear.push_back(i);
    std::shuffle(gear.begin(), gear.end(), rng);
    static_assert(count <= FASHION_COUNT && count <= std::size(titles) * std::size(names));
    Roster roster;
    for (unsigned i = 0; i < count; ++i)
        roster[i] = {handles[i], gear[i]};
    return roster;
}

// Append sorted private IDs, relocating the row directory and the shared empty
// name at the end of each PARAM. Never replace the two vanilla Forlorn rows.
Bytes extend(const Bytes& src, bool enemy, const Roster& roster) {
    const unsigned stride = enemy ? 360 : 212;
    const unsigned n = get<uint16_t>(src, 10), start = 64 + n * 24, end = start + n * stride;
    const unsigned first = enemy ? first_enemy : first_npc;
    require(n && end + 4 == src.size() && get(src, 0) == end && get(src, 48) == start);
    Bytes dst(src.size() + count * (24 + stride));
    std::copy_n(src.begin(), 64, dst.begin());
    put<uint16_t>(dst, 10, n + count);
    put<uint32_t>(dst, 0, dst.size() - 4);
    put(dst, 48, start + count * 24);
    std::map<unsigned, unsigned> rows;
    for (unsigned i = 0; i < n + count; ++i) {
        const unsigned p = 64 + i * 24, out = start + count * 24 + i * stride;
        unsigned id, from;
        if (i < n) {
            id = get(src, p);
            from = get(src, p + 8);
            require(id < first && from == start + i * stride && get(src, p + 16) == end);
            rows[id] = from;
        } else {
            const unsigned j = i - n, base = areas[j / variants].enemy;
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

#ifdef _WIN32
unsigned param_row(const Bytes& data, unsigned id, unsigned base = 0) {
    for (unsigned i = 0; i < get<uint16_t>(data, base + 10); ++i) {
        unsigned p = base + 64 + i * 24;
        if (get(data, p) == id) return base + get(data, p + 8);
    }
    throw std::runtime_error("missing sentinel row");
}
#endif

Bytes build_regulation(Bytes dcx, const Roster& roster, bool blue = false) {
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
#ifdef _WIN32
    if (blue) {
        // ChrNetworkPhantomParam is shared by all co-op phantoms.
        // This tint is intentionally limited to the diagnostic session.
        const auto role = param_row(b, 1, get(b, 64 + 35 * 24 + 16));
        require(get(b, role) == 2);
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
    const unsigned ranges = get(src, 12), entries = get(src, 16), table = get(src, 20);
    require(ranges == 87 && entries == 821 && table == 1072 && get(src, 4) == src.size());
    Bytes out = src;
    unsigned split = 0;
    for (unsigned i = 0; i < ranges; ++i) {
        const unsigned p = 28 + 12 * i;
        if (split) {
            require(get(src, p + 4) >= first_npc + count);
            put(out, p, get(src, p) + count);
        } else if (get(src, p + 8) == first_npc - 1) {
            split = get(src, p) + first_npc - get(src, p + 4);
            put(out, p + 8, first_npc + count - 1);
        }
    }
    require(split == 681 && src.size() >= table + 4 * entries);
    out.insert(out.begin() + table + 4 * split, 4 * count, 0);
    put(out, 16, entries + count);
    for (unsigned i = 0; i < entries; ++i) {
        const auto offset = get(src, table + 4 * i);
        if (offset) put(out, table + 4 * (i + (i >= split ? count : 0)), offset + 4 * count);
    }
    for (unsigned i = 0; i < count; ++i) {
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

#ifdef _WIN32
void prepare_guard(Event& event) {
    auto& b = event.data;
    constexpr unsigned base = Event::base;
    // Retire Glencour's sign and reuse its existing generator argument (550).
    put<uint64_t>(b, base + event.state(118123, 0) + 16, 0);
    const unsigned command = get(b, base + event.state(118123, 1) + 24);
    require(command == 271728);
    put(b, base + command, 1u);
    put(b, base + command + 4, 131741u);

    // The invasion helper generates red in state 1. Delay entry into
    // state 4 and issue the second GenerateNpcPhantom there.
    const auto wait = event.condition(event.state(2147483507, 1));
    const auto arrival = event.state(2147483507, 4);
    require(get(b, wait) == arrival && get(b, base + arrival + 32) == 0);
    put<uint64_t>(b, base + arrival + 24, command);
    put<uint64_t>(b, base + arrival + 32, 1);
    // Zone 2 is unreachable in this fixture. Borrow its argument storage
    // for a copy of the native timer expression, leaving the original intact.
    constexpr unsigned timer = 375072 - base;
    std::copy_n(b.begin() + base + 371436, 16, b.begin() + base + timer);
    put(b, base + timer + 4, 8.0);
    put<uint64_t>(b, wait + 40, timer);
    put<uint64_t>(b, wait + 48, 16);
}
#endif

struct Session {
    std::mt19937 random;
    unsigned chance;
    Roster roster;
    std::array<MapFiles, std::size(areas)> maps;
    std::map<std::string, Bytes, std::less<>> fixed;
#ifdef _WIN32
    std::filesystem::path game;
    bool sentinel = false;

    void enable_sentinel() {
        auto& m = maps[2];
        auto& gen = fixed.at("param/generatorparam_m10_16_00_00.param");
        constexpr auto loc = "param/generatorlocation_m10_16_00_00.param";
        auto& locations = fixed[loc];
        locations = load(game / loc, 0x214032f0);
        const auto guard = param_row(gen, 550), red = param_row(gen, 932);
        const auto position = param_row(locations, 550);
        require(get(gen, guard + 8) == 85000002 && gen[guard + 3] == 225);
        std::copy_n(gen.begin() + red, 160, gen.begin() + guard);
        put(gen, guard + 8, 85000002u);
        gen[guard + 3] = 225;
        m.registration[param_row(m.registration, 85000002) + 12] = 2;
        put(locations, position, -49.f);
        put(locations, position + 4, 5.35f);
        put(locations, position + 8, 66.4f);
        prepare_guard(m.event);
        fixed[regulation] = build_regulation(load(game / regulation, 0x2a28af25), roster, true);
        sentinel = true;
    }
#endif

    Session(const std::filesystem::path& root, unsigned percent, unsigned seed)
        : random(seed), chance(percent), roster(roll(random)) {
#ifdef _WIN32
        game = root;
#endif
        fixed[regulation] = build_regulation(load(root / regulation, 0x2a28af25), roster);
        for (auto locale : {"english", "chinese", "french", "germany", "italian", "japanese", "korean",
                            "neutralspanish", "polish", "portuguese", "russian", "spanish"}) {
            auto path = std::string("menu/text/") + locale + "/npcmenu.fmg";
            if (std::filesystem::exists(root / path)) fixed[path] = build_names(load(root / path), roster);
        }
        require(fixed.size() > 1);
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
        if (auto it = fixed.find(path); it != fixed.end()) return snapshot(it->second);
        for (unsigned i = 0; i < maps.size(); ++i) {
            auto& m = maps[i];
            const Area& a = areas[i];
            if (path == m.param) {
                unsigned pick = draw(variants);
                if (pick == m.previous) pick = (pick + 1 + draw(variants - 1)) % variants;
                m.previous = pick;
                unsigned id = i * variants + pick;
                put(m.registration, m.row, first_enemy + id);
                std::printf("Invaders: m%s persona %s loadout %u\n", a.map, roster[id].name.c_str(),
                            roster[id].gear + 1);
                return snapshot(m.registration);
            }
            if (path == m.script) {
                const bool armed = draw(100) < chance;
                unsigned zone = a.zones ? draw(a.zones) : 0;
#ifdef _WIN32
                if (sentinel && i == 2) zone = 0;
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

#ifdef _WIN32
int invader_prepare_sentinel() {
    if (!session || session->chance != 100) return 0;
    try {
        session->enable_sentinel();
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Sentinel: reverting to stock files (%s)\n", e.what());
        session.reset();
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
    auto it = session->fixed.find(relative(path));
    return it == session->fixed.end() ? 0 : it->second.size();
}
