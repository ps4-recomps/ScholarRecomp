// Cross-platform additions to the in-memory event and PARAM overlays for
// Virtual Summon Signs (White/Gold co-op) and Virtual Duel Signs (Red/Dragon PvP).
// Object coordinates come from the player's MSBs, never a bundled map dump.
struct SignSite {
    unsigned instance;
    bool gate;
    float x, y, z, yaw;
    float bx, by, bz; // raw bonfire/gate center minus map offset
};

using SignIds = std::map<unsigned, unsigned>;
SignIds sign_fields(const Bytes& table, unsigned base = 0) {
    SignIds result;
    for (unsigned i = 0; i < get<uint16_t>(table, base + 10); ++i) {
        unsigned row = base + 64 + 24 * i;
        result.emplace(get(table, row), get(table, base + get(table, row + 8)));
    }
    return result;
}

std::vector<SignSite> sign_sites(const std::filesystem::path& root, const std::string& name,
                                 const SignIds& fires, const SignIds& doors, unsigned mode) {
    auto objects = sign_fields(load(root / "param" / ("mapobjectinstanceparam_" + name + ".param")));
    auto b = load(root / "map" / name / (name + ".msb"));
    require(get(b, 0) == 0x2042534d);
    auto prefix = [&](unsigned p, std::u16string_view text) {
        for (auto c : text) {
            if (get<uint16_t>(b, p) != c) return false;
            p += 2;
        }
        return true;
    };
    float ox = 0, oy = 0, oz = 0;
    std::vector<SignSite> sites;
    for (unsigned section = 16; section;) {
        auto size = get(b, section + 4), tag = get(b, section + 8);
        require(size > 0 && size < 100000 && section + 8ull + size * 8 < b.size());
        bool parts = prefix(tag, u"PARTS_PARAM_ST"), events = prefix(tag, u"EVENT_PARAM_ST");
        if (parts || events)
            for (unsigned i = 1; i < size; ++i) {
                auto p = get(b, section + 8 + 8 * i);
                require(p < b.size());
                if (events) {
                    if (get<uint16_t>(b, p + 12) == 5) {
                        auto offset = p + get(b, p + 16);
                        ox = get<float>(b, offset);
                        oy = get<float>(b, offset + 4);
                        oz = get<float>(b, offset + 8);
                    }
                    continue;
                }
                unsigned model = p + get(b, p);
                bool gate = prefix(model, u"o00_050");
                if (!(mode & (gate ? 2 : 1)) || (!gate && !prefix(model, u"o00_0100_"))) continue;
                auto id = get(b, p + 160);
                if (!objects.contains(id)) continue;
                unsigned key = objects.at(id);
                if (gate ? (!doors.contains(key) || doors.at(key) != 1) : !fires.contains(key)) continue;
                // Place on the approach side, leaving the interaction point clear.
                float yaw = get<float>(b, p + 32), angle = yaw * 0.01745329252f;
                float distance = gate ? -5.0f : 1.7f;
                float bx = get<float>(b, p + 16) - ox;
                float by = get<float>(b, p + 20) - oy;
                float bz = get<float>(b, p + 24) - oz;
                float x = bx + distance * std::sin(angle);
                float y = by + (gate ? 0.3f : 0.1f);
                float z = bz + distance * std::cos(angle);
                require(std::isfinite(x) && std::isfinite(y) && std::isfinite(z));
                sites.push_back({id, gate, x, y, z, yaw, bx, by, bz});
            }
        if (parts) break;
        auto next = get(b, section + 8 + 8 * size);
        require(!next || next > section);
        section = next;
    }
    return sites;
}

// Insert a sorted directory entry and append a private payload. Original
// payloads move by one directory entry but retain their IDs and contents.
unsigned add_sign_row(Bytes& b, unsigned id, const Bytes& payload) {
    unsigned n = get<uint16_t>(b, 10), end = get(b, 0), start = 64 + n * 24;
    require(n < 65535 && get(b, 48) == start && start + n * payload.size() == end && end + 4 == b.size());
    unsigned at = 64;
    while (at < start && get(b, at) < id)
        at += 24;
    require(at == start || get(b, at) != id);
    b.insert(b.begin() + at, 24, 0);
    put(b, at, id);
    put(b, at + 8, end);
    put<uint16_t>(b, 10, n + 1);
    unsigned tail = end + 24 + payload.size();
    put(b, 0, tail);
    put(b, 48, start + 24);
    for (unsigned p = 64; p <= start; p += 24) {
        put(b, p + 8, get(b, p + 8) + 24);
        put(b, p + 16, tail);
    }
    b.insert(b.begin() + end + 24, payload.begin(), payload.end());
    return end + 24;
}

// Four progression tiers (15 unique friendly personas per tier = 60 total;
// 8 Red + 8 Dragon hostile duelists per tier = 64 total) so allies and duelists
// scale cleanly across early, mid, late, and DLC areas.
constexpr unsigned sign_tiers = 4;
constexpr unsigned sign_per_tier = count / sign_tiers;
constexpr unsigned duel_per_kind_tier = 8;
constexpr unsigned duel_per_tier = duel_per_kind_tier * 2;
constexpr unsigned duel_total = sign_tiers * duel_per_tier;
static_assert(sign_tiers * sign_per_tier == count);

unsigned map_sign_tier(std::string_view map_code) {
    if (map_code == "50_35" || map_code == "50_36" || map_code == "50_37") return 3; // DLC
    if (map_code == "10_15" || map_code == "20_10" || map_code == "20_11" ||
        map_code == "20_21" || map_code == "20_24") return 2; // Late game
    if (map_code == "10_14" || map_code == "10_17" || map_code == "10_19" ||
        map_code == "10_27" || map_code == "10_29" || map_code == "10_32") return 1; // Mid game
    return 0; // Early game (10_10, 10_16, 10_18, 10_23, 10_25, 10_31)
}

constexpr float sign_tier_hp_scale[sign_tiers] = {0.78f, 1.15f, 1.75f, 2.15f};
constexpr float duel_tier_hp_scale[sign_tiers] = {0.85f, 1.25f, 1.70f, 2.15f};

struct SignMapRows {
    unsigned tier = 0;
    std::vector<unsigned> friendly_rids;
    std::vector<unsigned> red_rids;
    std::vector<unsigned> dragon_rids;
};

struct SignDeck {
    std::mt19937 rng;
    unsigned first = 0;
    unsigned duel_first = 0;
    std::map<std::string, SignMapRows, std::less<>> rows;

    static void shuffle_group(std::mt19937& rng, Bytes& registration,
                              const std::vector<unsigned>& rids, unsigned base, unsigned pool) {
        if (rids.empty()) return;
        std::vector<unsigned> choices(pool);
        for (unsigned i = 0; i < pool; ++i)
            choices[i] = base + i;
        std::shuffle(choices.begin(), choices.end(), rng);
        unsigned i = 0;
        for (auto rid : rids) {
            unsigned p = param_row(registration, rid);
            if (get(registration, p) == choices[i] && i + 1 < pool) std::swap(choices[i], choices.back());
            put(registration, p, choices[i++]);
        }
    }

    void shuffle(std::string_view path, Bytes& registration) {
        auto it = rows.find(path);
        if (it == rows.end()) return;
        const auto& m = it->second;
        if (first && !m.friendly_rids.empty()) {
            shuffle_group(rng, registration, m.friendly_rids,
                          first + m.tier * sign_per_tier, sign_per_tier);
        }
        if (duel_first && !m.red_rids.empty()) {
            shuffle_group(rng, registration, m.red_rids,
                          duel_first + m.tier * duel_per_tier, duel_per_kind_tier);
        }
        if (duel_first && !m.dragon_rids.empty()) {
            shuffle_group(rng, registration, m.dragon_rids,
                          duel_first + m.tier * duel_per_tier + duel_per_kind_tier, duel_per_kind_tier);
        }
    }
};

struct SignBuilder {
    SignIds fires, doors;
    Bytes generator, registration, duel_registration;
    unsigned mode, gold, duels;
    SignBuilder(const std::filesystem::path& root, unsigned mode, unsigned gold, unsigned duels)
        : mode(mode), gold(gold), duels(duels) {
        auto dcx = load(root / ::regulation, 0x2a28af25);
        uLongf length = 9102020;
        Bytes raw(length);
        require(uncompress(raw.data(), &length, dcx.data() + 76, dcx.size() - 76) == Z_OK &&
                length == raw.size());
        fires = sign_fields(raw, get(raw, 80 + 24 * 136));
        doors = sign_fields(raw, get(raw, 80 + 24 * 148));
        auto copy = [&](const char* file, unsigned crc, unsigned id, unsigned stride) {
            auto b = load(root / file, crc);
            unsigned p = param_row(b, id);
            require(p + stride <= b.size());
            return Bytes(b.begin() + p, b.begin() + p + stride);
        };
        generator = copy("param/generatorparam_m10_16_00_00.param", areas[2].generator_crc, 547, 160);
        registration = copy("param/generatorregistparam_m10_16_00_00.param", areas[2].registration_crc,
                            get(generator, 8), 16);
        // Friendly co-op AI (handles spells, bows, shields, and melee).
        put(registration, 4, 810024u);
        put(registration, 8, 810004u);
        // Hostile PvP duelist AI for Red Sign Soapstone & Dragon Eye duels.
        duel_registration = registration;
        put(duel_registration, 4, 820024u);
        put(duel_registration, 8, 820004u);
    }

    template <class S> unsigned add(S& session, const std::string& map_code,
                                    unsigned* out_duels = nullptr, bool friendly_allowed = true) {
        const std::string name = "m" + map_code + "_00_00";
        auto sites = (friendly_allowed && mode) ? sign_sites(session.game, name, fires, doors, mode)
                                                : std::vector<SignSite>{};
        auto duel_bonfires = duels ? sign_sites(session.game, name, fires, doors, 1) : std::vector<SignSite>{};
        if (sites.empty() && duel_bonfires.empty()) return 0;
        require(sites.size() <= sign_per_tier - 1);
        require(duel_bonfires.size() <= duel_per_kind_tier);
        const unsigned tier = map_sign_tier(map_code);
        const auto suffix = "_" + name + ".param";
        auto file = [&](const std::string& path) -> Bytes& {
            auto [it, inserted] = session.fixed.try_emplace(path);
            if (inserted) it->second = load(session.game / path);
            return it->second;
        };
        auto& gen = file("param/generatorparam" + suffix);
        auto& loc = file("param/generatorlocation" + suffix);
        auto path = "param/generatorregistparam" + suffix;
        MapFiles* invasion = nullptr;
        for (auto& map : session.maps)
            if (map.param == path) invasion = &map;
        auto& reg = invasion ? invasion->registration : file(path);
        auto& event = invasion ? invasion->event.data : file("ezstate/event_" + name + ".esd");
        auto& deck = session.signs;
        std::vector<SentinelEvent::Step> steps = {{{}, {0x41, 0xa1}}};
        auto original = gen;
        auto nearest_region = [&](float sx, float sy, float sz) -> unsigned {
            float best = 1e30f;
            unsigned best_reg = 0;
            for (unsigned j = 0; j < get<uint16_t>(original, 10); ++j) {
                unsigned row = get(original, 72 + j * 24);
                if (original.at(row + 132) != 1 && original.at(row + 132) != 3) continue;
                unsigned l = param_row(loc, get(original, 64 + j * 24));
                float x = get<float>(loc, l) - sx, y = get<float>(loc, l + 4) - sy,
                      z = get<float>(loc, l + 8) - sz;
                float d = x * x + 4 * y * y + z * z;
                if (d < best) {
                    best = d;
                    best_reg = get(original, row + 52);
                }
            }
            return best_reg;
        };

        auto& entry = deck.rows[path];
        entry.tier = tier;
        entry.friendly_rids.clear();
        entry.red_rids.clear();
        entry.dragon_rids.clear();

        // 1. Friendly White / Gold Heir of the Sun summon signs
        for (unsigned i = 0; i < sites.size(); ++i) {
            const auto& site = sites[i];
            bool yellow = std::uniform_int_distribution<unsigned>(0, 99)(deck.rng) < gold;
            unsigned id = 9800 + i, rid = 99999000 + 2 * i + yellow;
            unsigned p = add_sign_row(gen, id, generator);
            put(gen, p + 8, rid);
            put(gen, p + 52, nearest_region(site.x, site.y, site.z));
            unsigned l = add_sign_row(loc, id, Bytes(32));
            put(loc, l, site.x);
            put(loc, l + 4, site.y);
            put(loc, l + 8, site.z);
            put(loc, l + 16, site.yaw);
            auto r = add_sign_row(reg, rid, registration);
            put(reg, r, deck.first + tier * sign_per_tier + i);
            entry.friendly_rids.push_back(rid);
            steps[0].commands.push_back({131741, {id}});
        }

        // 2. Hostile Red Sign Soapstone (role 7) & Dragon Eye (role 13) duel signs beside bonfires.
        // Placed on the approach arc (+65 deg for Red, -65 deg for Dragon) at 1.85m so they stay
        // well clear of tight room corners/props while remaining ~1.9m from both the bonfire
        // and the friendly co-op sign (0 deg, 1.7m).
        unsigned duel_added = 0;
        for (unsigned i = 0; i < duel_bonfires.size(); ++i) {
            const auto& site = duel_bonfires[i];
            auto add_duel = [&](bool dragon) {
                const float deg_offset = dragon ? -65.0f : 65.0f;
                const float angle = (site.yaw + deg_offset) * 0.01745329252f;
                const float dx = site.bx + 1.85f * std::sin(angle);
                const float dy = site.by + 0.1f;
                const float dz = site.bz + 1.85f * std::cos(angle);
                require(std::isfinite(dx) && std::isfinite(dy) && std::isfinite(dz));
                const unsigned id = 9850 + 2 * i + (dragon ? 1u : 0u);
                const unsigned rid = 99999200 + 2 * i + (dragon ? 1u : 0u);
                unsigned p = add_sign_row(gen, id, generator);
                put(gen, p + 8, rid);
                put(gen, p + 52, nearest_region(dx, dy, dz));
                unsigned l = add_sign_row(loc, id, Bytes(32));
                put(loc, l, dx);
                put(loc, l + 4, dy);
                put(loc, l + 8, dz);
                put(loc, l + 16, site.yaw + deg_offset);
                auto r = add_sign_row(reg, rid, duel_registration);
                const unsigned enemy_base = deck.duel_first + tier * duel_per_tier +
                                            (dragon ? duel_per_kind_tier : 0u);
                put(reg, r, enemy_base + i);
                if (dragon)
                    entry.dragon_rids.push_back(rid);
                else
                    entry.red_rids.push_back(rid);
                steps[0].commands.push_back({131741, {id}});
                ++duel_added;
            };
            if (duels & 1) add_duel(false); // Red Sign Soapstone
            if (duels & 2) add_duel(true);  // Dragon Eye
        }
        if (out_duels) *out_duels += duel_added;

        // An independent top-level group is not scheduled by the map.
        // Chain once through a helper, then resume the original transition.
        constexpr unsigned helper_id = 2147482999;
        for (unsigned i = 0; i < get(event, 40); ++i)
            require(get(event, 180 + i * 32) != helper_id);
        auto startup = [&] {
            auto state = 108 + get(event, 188);
            require(!get(event, state) && get(event, state + 16) == 1);
            auto c = 108 + get(event, 108 + get(event, state + 8));
            require(get(event, c + 48) == 2 && get<uint16_t>(event, 108 + get(event, c + 40)) == 0xa141);
            return c;
        };
        auto first = SentinelEvent(event).install(startup(), steps, helper_id);
        put(event, startup(), first);
        if (invasion) {
            invasion->row = param_row(reg, invader_reg);
            if (session.summon) {
                invasion->blue_row = param_row(reg, blue_reg);
                const auto helper = sentinel_maps[invasion - session.maps.data()].helper;
                auto& e = invasion->event;
                invasion->branch = e.condition(e.state(helper, 1));
                invasion->resume = get(event, invasion->branch);
                invasion->assist = e.state(2147483000, 0);
            }
        }
        return static_cast<unsigned>(sites.size());
    }
};
