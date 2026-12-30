#include "boot_image.h"

#include <cstdio>
#include <cstring>

namespace ds2recomp {

namespace {

bool read_u64_le(FILE* f, uint64_t& out) {
    uint8_t b[8];
    if (std::fread(b, 1, 8, f) != 8) return false;
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | b[i];
    out = v;
    return true;
}

} // namespace

bool BootImage::load(const std::string& path, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot open boot image: " + path;
        return false;
    }

    char magic[8];
    if (std::fread(magic, 1, 8, f) != 8 || std::memcmp(magic, "DCPBOOT1", 8) != 0) {
        std::fclose(f);
        err = "bad DCPBOOT1 magic";
        return false;
    }

    uint64_t ns = 0, nr = 0, import_count = 0;
    if (!read_u64_le(f, image_size) || !read_u64_le(f, entry) || !read_u64_le(f, ns) ||
        !read_u64_le(f, nr) || !read_u64_le(f, import_count) || !read_u64_le(f, capabilities)) {
        std::fclose(f);
        err = "truncated DCPBOOT1 header";
        return false;
    }

    if (!image_size || image_size > 512ULL * 1024 * 1024 || entry >= image_size ||
        !ns || ns > 64 || nr > 1000000 || import_count > 100000) {
        std::fclose(f);
        err = "DCPBOOT1 header limits exceeded";
        return false;
    }

    if (!read_u64_le(f, procparam)) {
        std::fclose(f);
        err = "truncated procparam";
        return false;
    }
    for (int i = 0; i < 4; ++i) {
        if (!read_u64_le(f, main_tls[i])) {
            std::fclose(f);
            err = "truncated main_tls";
            return false;
        }
    }

    uint64_t module_count = 0;
    if (!read_u64_le(f, module_count) || module_count > 16) {
        std::fclose(f);
        err = "invalid module_count";
        return false;
    }

    modules.resize(static_cast<size_t>(module_count));
    for (uint64_t m = 0; m < module_count; ++m) {
        auto& x = modules[static_cast<size_t>(m)];
        if (!read_u64_le(f, x.base) || !read_u64_le(f, x.size) || !read_u64_le(f, x.init) ||
            !read_u64_le(f, x.tls_address) || !read_u64_le(f, x.tls_memsz) ||
            !read_u64_le(f, x.tls_filesz) || !read_u64_le(f, x.tls_module)) {
            std::fclose(f);
            err = "truncated module table";
            return false;
        }
        x.label = "module" + std::to_string(m);
    }

    uint64_t nb = 0;
    if (!read_u64_le(f, nb) || nb > import_count) {
        std::fclose(f);
        err = "invalid binding count";
        return false;
    }

    bindings.resize(static_cast<size_t>(nb));
    binding_by_import.reserve(static_cast<size_t>(nb) * 2);
    for (uint64_t i = 0; i < nb; ++i) {
        auto& b = bindings[static_cast<size_t>(i)];
        if (!read_u64_le(f, b.import_index) || !read_u64_le(f, b.address) || !read_u64_le(f, b.kind)) {
            std::fclose(f);
            err = "truncated binding table";
            return false;
        }
        binding_by_import[b.import_index] = b;
    }

    segments.resize(static_cast<size_t>(ns));
    for (uint64_t i = 0; i < ns; ++i) {
        auto& s = segments[static_cast<size_t>(i)];
        if (!read_u64_le(f, s.address) || !read_u64_le(f, s.size) || !read_u64_le(f, s.flags)) {
            std::fclose(f);
            err = "truncated segment table";
            return false;
        }
    }

    import_names.resize(static_cast<size_t>(import_count));
    for (uint64_t i = 0; i < import_count; ++i) {
        char buf[128];
        if (std::fread(buf, 1, 128, f) != 128) {
            std::fclose(f);
            err = "truncated import names";
            return false;
        }
        buf[127] = '\0';
        import_names[static_cast<size_t>(i)] = buf;
    }

    relocs.resize(static_cast<size_t>(nr));
    reloc_by_target.reserve(static_cast<size_t>(nr) * 2);
    for (uint64_t i = 0; i < nr; ++i) {
        auto& r = relocs[static_cast<size_t>(i)];
        if (!read_u64_le(f, r.target) || !read_u64_le(f, r.kind) ||
            !read_u64_le(f, r.value) || !read_u64_le(f, r.addend)) {
            std::fclose(f);
            err = "truncated reloc table";
            return false;
        }
        reloc_by_target[r.target] = static_cast<size_t>(i);
    }

    data.resize(static_cast<size_t>(image_size));
    if (std::fread(data.data(), 1, data.size(), f) != data.size()) {
        std::fclose(f);
        err = "truncated image payload";
        return false;
    }
    if (std::fgetc(f) != EOF) {
        std::fclose(f);
        err = "trailing bytes after image payload";
        return false;
    }
    std::fclose(f);

    // Infer friendly labels for linked modules from their exported import names.
    for (size_t m = 0; m < modules.size(); ++m) {
        auto& mod = modules[m];
        bool has_fios = false, has_libc = false;
        for (const auto& b : bindings) {
            if (b.address >= mod.base && b.address < mod.base + mod.size && b.import_index < import_names.size()) {
                const auto& nm = import_names[static_cast<size_t>(b.import_index)];
                if (nm.find("libSceFios2:") != std::string::npos || nm.find("sceFios") != std::string::npos) has_fios = true;
                if (nm.find("libc:") != std::string::npos || nm.find("_Z") != std::string::npos) has_libc = true;
            }
        }
        if (has_fios) mod.label = "libSceFios2.prx";
        else if (has_libc) mod.label = "libc.prx";
    }

    return true;
}

const Segment* BootImage::find_segment(uint64_t va) const {
    for (const auto& s : segments) {
        if (va >= s.address && va - s.address < s.size) return &s;
    }
    return nullptr;
}

bool BootImage::is_mapped(uint64_t va, uint64_t len) const {
    for (const auto& s : segments) {
        if (va >= s.address && len <= s.size && va - s.address <= s.size - len) return true;
    }
    return false;
}

bool BootImage::is_executable(uint64_t va) const {
    const Segment* s = find_segment(va);
    return s && s->executable();
}

const Reloc* BootImage::find_reloc(uint64_t va) const {
    auto it = reloc_by_target.find(va);
    if (it == reloc_by_target.end()) return nullptr;
    return &relocs[it->second];
}

int BootImage::find_module_index(uint64_t va) const {
    for (size_t i = 0; i < modules.size(); ++i) {
        if (va >= modules[i].base && va - modules[i].base < modules[i].size) {
            return static_cast<int>(i);
        }
    }
    return -1; // main eboot
}

bool BootImage::read_u32(uint64_t va, uint32_t& out) const {
    if (va + 4 > data.size()) return false;
    std::memcpy(&out, data.data() + va, 4);
    return true;
}

bool BootImage::read_i32(uint64_t va, int32_t& out) const {
    if (va + 4 > data.size()) return false;
    std::memcpy(&out, data.data() + va, 4);
    return true;
}

bool BootImage::read_u64(uint64_t va, uint64_t& out) const {
    if (va + 8 > data.size()) return false;
    std::memcpy(&out, data.data() + va, 8);
    return true;
}

} // namespace ds2recomp
