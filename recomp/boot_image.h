#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ds2recomp {

struct LinkedModule {
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t init = 0;
    uint64_t tls_address = 0;
    uint64_t tls_memsz = 0;
    uint64_t tls_filesz = 0;
    uint64_t tls_module = 0;
    std::string label;
};

struct Segment {
    uint64_t address = 0;
    uint64_t size = 0;
    uint64_t flags = 0; // bit 0 = X, bit 1 = W, bit 2 = R

    bool executable() const { return (flags & 1u) != 0; }
    bool writable() const { return (flags & 2u) != 0; }
    bool readable() const { return (flags & 4u) != 0; }
};

struct NativeBinding {
    uint64_t import_index = 0;
    uint64_t address = 0;
    uint64_t kind = 0; // 1 = func, 2 = data
};

struct Reloc {
    uint64_t target = 0;
    uint64_t kind = 0;   // 0 = relative, 1 = func import, 2 = data import
    uint64_t value = 0;  // relative offset or import index
    uint64_t addend = 0;
};

struct BootImage {
    uint64_t image_size = 0;
    uint64_t entry = 0;
    uint64_t capabilities = 0;
    uint64_t procparam = 0;
    uint64_t main_tls[4] = {0, 0, 0, 0};

    std::vector<LinkedModule> modules;
    std::vector<NativeBinding> bindings;
    std::vector<Segment> segments;
    std::vector<std::string> import_names;
    std::vector<Reloc> relocs;
    std::vector<uint8_t> data;

    // Fast lookup indices
    std::unordered_map<uint64_t, size_t> reloc_by_target;
    std::unordered_map<uint64_t, NativeBinding> binding_by_import;

    bool load(const std::string& path, std::string& err);

    const Segment* find_segment(uint64_t va) const;
    bool is_mapped(uint64_t va, uint64_t len) const;
    bool is_executable(uint64_t va) const;
    const Reloc* find_reloc(uint64_t va) const;
    int find_module_index(uint64_t va) const;

    bool read_u32(uint64_t va, uint32_t& out) const;
    bool read_i32(uint64_t va, int32_t& out) const;
    bool read_u64(uint64_t va, uint64_t& out) const;
};

} // namespace ds2recomp
