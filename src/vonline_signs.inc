// Windows-only additions to the in-memory event and PARAM overlays.
// Object coordinates come from the player's MSBs, never a bundled map dump.
struct SignSite {
    unsigned instance;
    bool gate;
    float x, y, z, yaw;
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
                float x = get<float>(b, p + 16) - ox + distance * std::sin(angle);
                float y = get<float>(b, p + 20) - oy + (gate ? 0.3f : 0.1f);
                float z = get<float>(b, p + 24) - oz + distance * std::cos(angle);
                require(std::isfinite(x) && std::isfinite(y) && std::isfinite(z));
                sites.push_back({id, gate, x, y, z, yaw});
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

struct SignDeck {
    std::mt19937 rng;
    unsigned first = 0;
    std::map<std::string, std::vector<unsigned>, std::less<>> rows;
    void shuffle(std::string_view path, Bytes& registration) {
        auto it = rows.find(path);
        if (it == rows.end()) return;
        std::array<unsigned, count> choices{};
        for (unsigned i = 0; i < count; ++i)
            choices[i] = first + i;
        std::shuffle(choices.begin(), choices.end(), rng);
        unsigned i = 0;
        for (auto p : it->second) {
            if (get(registration, p) == choices[i]) std::swap(choices[i], choices.back());
            put(registration, p, choices[i++]);
        }
    }
};

struct SignBuilder {
    SignIds fires, doors;
    Bytes generator, registration;
    unsigned mode, gold;
    SignBuilder(const std::filesystem::path& root, unsigned mode, unsigned gold) : mode(mode), gold(gold) {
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
    }

    template <class S> unsigned add(S& session, const std::string& name) {
        auto sites = sign_sites(session.game, name, fires, doors, mode);
        if (sites.empty()) return 0;
        require(sites.size() < 32);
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
        std::vector<unsigned> registrations;
        auto original = gen;
        for (unsigned i = 0; i < sites.size(); ++i) {
            const auto& site = sites[i];
            bool yellow = std::uniform_int_distribution<unsigned>(0, 99)(deck.rng) < gold;
            unsigned id = 9800 + i, rid = 99999000 + 2 * i + yellow;
            unsigned p = add_sign_row(gen, id, generator);
            put(gen, p + 8, rid);
            // Inherit the nearest existing cooperative summon region.
            float best = 1e30f;
            put(gen, p + 52, 0u);
            for (unsigned j = 0; j < get<uint16_t>(original, 10); ++j) {
                unsigned row = get(original, 72 + j * 24);
                if (original.at(row + 132) != 1 && original.at(row + 132) != 3) continue;
                unsigned l = param_row(loc, get(original, 64 + j * 24));
                float x = get<float>(loc, l) - site.x, y = get<float>(loc, l + 4) - site.y,
                      z = get<float>(loc, l + 8) - site.z;
                float d = x * x + 4 * y * y + z * z;
                if (d < best) {
                    best = d;
                    put(gen, p + 52, get(original, row + 52));
                }
            }
            unsigned l = add_sign_row(loc, id, Bytes(32));
            put(loc, l, site.x);
            put(loc, l + 4, site.y);
            put(loc, l + 8, site.z);
            put(loc, l + 16, site.yaw);
            auto r = add_sign_row(reg, rid, registration);
            put(reg, r, deck.first + i);
            registrations.push_back(rid);
            steps[0].commands.push_back({131741, {id}});
        }
        for (auto rid : registrations)
            deck.rows[path].push_back(param_row(reg, rid));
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
            invasion->row += 24 * sites.size();
            if (session.summon) {
                invasion->blue_row += 24 * sites.size();
                const auto helper = sentinel_maps[invasion - session.maps.data()].helper;
                auto& e = invasion->event;
                invasion->branch = e.condition(e.state(helper, 1));
                invasion->resume = get(event, invasion->branch);
                invasion->assist = e.state(2147483000, 0);
            }
        }
        return sites.size();
    }
};
