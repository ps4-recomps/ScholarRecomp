#include "eh_frame.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace ds2recomp {

namespace {

// DWARF EH pointer encodings
constexpr uint8_t DW_EH_PE_omit    = 0xff;
constexpr uint8_t DW_EH_PE_uleb128 = 0x01;
constexpr uint8_t DW_EH_PE_udata2  = 0x02;
constexpr uint8_t DW_EH_PE_udata4  = 0x03;
constexpr uint8_t DW_EH_PE_udata8  = 0x04;
constexpr uint8_t DW_EH_PE_sleb128 = 0x09;
constexpr uint8_t DW_EH_PE_sdata2  = 0x0a;
constexpr uint8_t DW_EH_PE_sdata4  = 0x0b;
constexpr uint8_t DW_EH_PE_sdata8  = 0x0c;

constexpr uint8_t DW_EH_PE_pcrel   = 0x10;
constexpr uint8_t DW_EH_PE_datarel = 0x30;
constexpr uint8_t DW_EH_PE_indirect = 0x80;

bool read_uleb128(const uint8_t* base, size_t limit, size_t& pos, uint64_t& out) {
    uint64_t result = 0;
    unsigned shift = 0;
    while (pos < limit) {
        uint8_t byte = base[pos++];
        result |= uint64_t(byte & 0x7fu) << shift;
        if ((byte & 0x80u) == 0) {
            out = result;
            return true;
        }
        shift += 7;
        if (shift >= 64) return false;
    }
    return false;
}

bool read_sleb128(const uint8_t* base, size_t limit, size_t& pos, int64_t& out) {
    int64_t result = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    while (pos < limit) {
        byte = base[pos++];
        result |= int64_t(byte & 0x7fu) << shift;
        shift += 7;
        if ((byte & 0x80u) == 0) {
            if (shift < 64 && (byte & 0x40u)) {
                result |= -(int64_t(1) << shift);
            }
            out = result;
            return true;
        }
        if (shift >= 64) return false;
    }
    return false;
}

bool read_encoded(const uint8_t* img, size_t img_size, uint64_t& va, uint8_t enc,
                  uint64_t datarel_base, uint64_t& out, bool is_size = false) {
    if (enc == DW_EH_PE_omit) {
        out = 0;
        return true;
    }
    uint64_t field_va = va;
    uint8_t fmt = enc & 0x0fu;
    uint8_t app = enc & 0x70u;

    int64_t sval = 0;
    uint64_t uval = 0;
    bool is_signed = false;

    size_t pos = static_cast<size_t>(va);
    switch (fmt) {
    case 0x00: // absptr (64-bit)
    case DW_EH_PE_udata8:
        if (va + 8 > img_size) return false;
        std::memcpy(&uval, img + va, 8);
        va += 8;
        break;
    case DW_EH_PE_udata2:
        if (va + 2 > img_size) return false;
        { uint16_t t; std::memcpy(&t, img + va, 2); uval = t; }
        va += 2;
        break;
    case DW_EH_PE_udata4:
        if (va + 4 > img_size) return false;
        { uint32_t t; std::memcpy(&t, img + va, 4); uval = t; }
        va += 4;
        break;
    case DW_EH_PE_sdata2:
        if (va + 2 > img_size) return false;
        { int16_t t; std::memcpy(&t, img + va, 2); sval = t; }
        is_signed = true;
        va += 2;
        break;
    case DW_EH_PE_sdata4:
        if (va + 4 > img_size) return false;
        { int32_t t; std::memcpy(&t, img + va, 4); sval = t; }
        is_signed = true;
        va += 4;
        break;
    case DW_EH_PE_sdata8:
        if (va + 8 > img_size) return false;
        std::memcpy(&sval, img + va, 8);
        is_signed = true;
        va += 8;
        break;
    case DW_EH_PE_uleb128:
        if (!read_uleb128(img, img_size, pos, uval)) return false;
        va = pos;
        break;
    case DW_EH_PE_sleb128:
        if (!read_sleb128(img, img_size, pos, sval)) return false;
        is_signed = true;
        va = pos;
        break;
    default:
        return false;
    }

    if (is_size) {
        out = is_signed ? static_cast<uint64_t>(sval) : uval;
        return true;
    }

    if ((is_signed && sval == 0) || (!is_signed && uval == 0)) {
        out = 0;
        return true;
    }

    uint64_t res = 0;
    if (app == 0x00) {
        res = is_signed ? static_cast<uint64_t>(sval) : uval;
    } else if (app == DW_EH_PE_pcrel) {
        res = is_signed ? static_cast<uint64_t>(static_cast<int64_t>(field_va) + sval) : (field_va + uval);
    } else if (app == DW_EH_PE_datarel) {
        res = is_signed ? static_cast<uint64_t>(static_cast<int64_t>(datarel_base) + sval) : (datarel_base + uval);
    } else {
        return false;
    }

    if (enc & DW_EH_PE_indirect) {
        // Indirect pointer points to a slot; return the slot VA (cannot deref without reloc, rare for FDEs).
    }
    out = res;
    return true;
}

struct CieInfo {
    uint8_t fde_enc = 0;
    uint8_t lsda_enc = DW_EH_PE_omit;
    bool has_aug_data = false;
    bool valid = false;
};

CieInfo parse_cie(const uint8_t* img, size_t img_size, uint64_t cie_va, uint64_t datarel_base) {
    CieInfo info;
    if (cie_va + 8 > img_size) return info;
    uint32_t len = 0;
    std::memcpy(&len, img + cie_va, 4);
    if (len == 0 || len == 0xffffffffu || cie_va + 4 + len > img_size) return info;
    uint32_t cie_id = 0;
    std::memcpy(&cie_id, img + cie_va + 4, 4);
    if (cie_id != 0) return info;

    uint64_t end = cie_va + 4 + len;
    size_t pos = static_cast<size_t>(cie_va + 8);
    if (pos >= end) return info;
    uint8_t version = img[pos++];
    if (version != 1 && version != 3) return info;

    const char* aug = reinterpret_cast<const char*>(img + pos);
    size_t aug_len = 0;
    while (pos < end && img[pos] != 0) {
        ++pos;
        ++aug_len;
    }
    if (pos >= end) return info;
    ++pos; // NUL

    uint64_t code_align = 0;
    int64_t data_align = 0;
    uint64_t ret_reg = 0;
    if (!read_uleb128(img, end, pos, code_align)) return info;
    if (!read_sleb128(img, end, pos, data_align)) return info;
    if (version == 1) {
        if (pos >= end) return info;
        ++pos;
    } else {
        if (!read_uleb128(img, end, pos, ret_reg)) return info;
    }

    if (aug_len > 0 && aug[0] == 'z') {
        info.has_aug_data = true;
        uint64_t aug_data_len = 0;
        if (!read_uleb128(img, end, pos, aug_data_len)) return info;
        uint64_t aug_end = pos + aug_data_len;
        if (aug_end > end) return info;

        for (size_t i = 1; i < aug_len && pos < aug_end; ++i) {
            char c = aug[i];
            if (c == 'L') {
                info.lsda_enc = img[pos++];
            } else if (c == 'R') {
                info.fde_enc = img[pos++];
            } else if (c == 'P') {
                uint8_t p_enc = img[pos++];
                uint64_t p_va = pos;
                uint64_t dummy = 0;
                if (!read_encoded(img, aug_end, p_va, p_enc, datarel_base, dummy)) return info;
                pos = static_cast<size_t>(p_va);
            } else if (c == 'S') {
                // signal frame marker, no payload
            }
        }
    }

    info.valid = true;
    return info;
}

void parse_lsda(const uint8_t* img, size_t img_size, uint64_t lsda_va,
                uint64_t func_start, uint64_t func_end, std::vector<uint64_t>& out_pads) {
    if (!lsda_va || lsda_va + 4 > img_size) return;
    uint64_t cur = lsda_va;
    uint8_t lp_start_enc = img[cur++];
    uint64_t lp_start = func_start;
    if (lp_start_enc != DW_EH_PE_omit) {
        if (!read_encoded(img, img_size, cur, lp_start_enc, 0, lp_start)) return;
    }

    if (cur >= img_size) return;
    uint8_t ttype_enc = img[cur++];
    if (ttype_enc != DW_EH_PE_omit) {
        size_t pos = static_cast<size_t>(cur);
        uint64_t ttype_off = 0;
        if (!read_uleb128(img, img_size, pos, ttype_off)) return;
        cur = pos;
    }

    if (cur >= img_size) return;
    uint8_t cs_enc = img[cur++];
    size_t pos = static_cast<size_t>(cur);
    uint64_t cs_len = 0;
    if (!read_uleb128(img, img_size, pos, cs_len)) return;
    cur = pos;
    uint64_t cs_end = cur + cs_len;
    if (cs_end > img_size) return;

    while (cur < cs_end) {
        uint64_t cs_start = 0, cs_size = 0, cs_lp = 0;
        if (!read_encoded(img, cs_end, cur, cs_enc, 0, cs_start, true)) break;
        if (!read_encoded(img, cs_end, cur, cs_enc, 0, cs_size, true)) break;
        if (!read_encoded(img, cs_end, cur, cs_enc, 0, cs_lp, true)) break;
        size_t apos = static_cast<size_t>(cur);
        uint64_t action = 0;
        if (!read_uleb128(img, cs_end, apos, action)) break;
        cur = apos;

        if (cs_lp != 0) {
            uint64_t pad = lp_start + cs_lp;
            if (pad >= func_start && pad < func_end) {
                out_pads.push_back(pad);
            }
        }
    }

    std::sort(out_pads.begin(), out_pads.end());
    out_pads.erase(std::unique(out_pads.begin(), out_pads.end()), out_pads.end());
}

} // namespace

bool discover_eh_frame(const BootImage& img, EhFrameDiscovery& out, std::string& err) {
    out = {};
    const uint8_t* raw = img.data.data();
    const size_t raw_size = img.data.size();

    std::unordered_map<uint64_t, CieInfo> cie_cache;

    for (const auto& seg : img.segments) {
        if (!seg.executable()) continue;
        uint64_t seg_start = seg.address;
        uint64_t seg_end = seg.address + seg.size;

        // Scan for .eh_frame_hdr signature: version=1, eh_frame_ptr=pcrel|sdata4 (0x1b),
        // fde_count=udata4 (0x03), table=datarel|sdata4 (0x3b).
        for (uint64_t at = seg_start; at + 16 <= seg_end; ++at) {
            if (raw[at] != 1 || raw[at + 1] != 0x1b || raw[at + 2] != 0x03 || raw[at + 3] != 0x3b) {
                continue;
            }
            int32_t eh_rel = 0;
            uint32_t count = 0;
            std::memcpy(&eh_rel, raw + at + 4, 4);
            std::memcpy(&count, raw + at + 8, 4);
            if (!count || count > 1000000 || at + 12 + uint64_t(count) * 8 > seg_end) continue;

            // Validate sorted table of initial_loc entries within [seg_start, seg_end).
            bool valid = true;
            uint64_t prev_loc = 0;
            size_t in_range = 0;
            for (uint32_t i = 0; i < count; ++i) {
                int32_t loc_rel = 0;
                std::memcpy(&loc_rel, raw + at + 12 + uint64_t(i) * 8, 4);
                uint64_t loc = static_cast<uint64_t>(static_cast<int64_t>(at) + loc_rel);
                if (loc < seg_start || loc >= seg_end) continue;
                if (in_range && loc <= prev_loc) {
                    valid = false;
                    break;
                }
                prev_loc = loc;
                ++in_range;
            }
            if (!valid || in_range == 0 || in_range < count / 2) continue;

            int mod_idx = img.find_module_index(seg_start);
            EhFrameRegion reg;
            reg.seg_start = seg_start;
            reg.seg_end = seg_end;
            reg.hdr_va = at;
            reg.eh_frame_va = static_cast<uint64_t>(static_cast<int64_t>(at + 4) + eh_rel);
            reg.fde_count = count;
            reg.module_index = mod_idx;
            reg.module_label = (mod_idx < 0) ? "eboot.bin" : img.modules[static_cast<size_t>(mod_idx)].label;
            out.regions.push_back(reg);

            // Parse every FDE entry from the table.
            for (uint32_t i = 0; i < count; ++i) {
                int32_t loc_rel = 0, fde_rel = 0;
                std::memcpy(&loc_rel, raw + at + 12 + uint64_t(i) * 8, 4);
                std::memcpy(&fde_rel, raw + at + 12 + uint64_t(i) * 8 + 4, 4);
                uint64_t loc = static_cast<uint64_t>(static_cast<int64_t>(at) + loc_rel);
                uint64_t fde_va = static_cast<uint64_t>(static_cast<int64_t>(at) + fde_rel);
                if (loc < seg_start || loc >= seg_end) continue;
                if (fde_va + 8 > raw_size) continue;

                uint32_t fde_len = 0, cie_ptr = 0;
                std::memcpy(&fde_len, raw + fde_va, 4);
                std::memcpy(&cie_ptr, raw + fde_va + 4, 4);
                if (fde_len == 0 || fde_len == 0xffffffffu || cie_ptr == 0 || fde_va + 4 + fde_len > raw_size) {
                    continue;
                }
                uint64_t cie_va = (fde_va + 4) - cie_ptr;
                auto it = cie_cache.find(cie_va);
                if (it == cie_cache.end()) {
                    it = cie_cache.emplace(cie_va, parse_cie(raw, raw_size, cie_va, at)).first;
                }
                const CieInfo& cie = it->second;
                if (!cie.valid) continue;

                uint64_t cur = fde_va + 8;
                uint64_t fde_end = fde_va + 4 + fde_len;
                uint64_t pc_begin = 0, pc_range = 0;
                if (!read_encoded(raw, fde_end, cur, cie.fde_enc, at, pc_begin, false)) continue;
                if (!read_encoded(raw, fde_end, cur, cie.fde_enc, at, pc_range, true)) continue;
                if (pc_range == 0) continue;

                FunctionInfo fn;
                fn.start = pc_begin;
                fn.end = pc_begin + pc_range;
                fn.module_index = mod_idx;
                fn.from_fde = true;

                if (cie.has_aug_data && cur < fde_end) {
                    size_t pos = static_cast<size_t>(cur);
                    uint64_t aug_len = 0;
                    if (read_uleb128(raw, fde_end, pos, aug_len) && pos + aug_len <= fde_end) {
                        uint64_t lsda_cur = pos;
                        if (cie.lsda_enc != DW_EH_PE_omit && aug_len > 0) {
                            uint64_t lsda_va = 0;
                            if (read_encoded(raw, pos + aug_len, lsda_cur, cie.lsda_enc, at, lsda_va, false) && lsda_va != 0) {
                                fn.lsda = lsda_va;
                                parse_lsda(raw, raw_size, lsda_va, fn.start, fn.end, fn.landing_pads);
                                ++out.total_lsda_functions;
                                out.total_landing_pads += fn.landing_pads.size();
                            }
                        }
                    }
                }

                out.functions.push_back(std::move(fn));
            }

            // Skip past this table inside the segment
            at += 12 + uint64_t(count) * 8;
        }
    }

    if (out.regions.empty()) {
        err = "no .eh_frame_hdr tables discovered in executable segments";
        return false;
    }

    std::sort(out.functions.begin(), out.functions.end(),
              [](const FunctionInfo& a, const FunctionInfo& b) { return a.start < b.start; });
    return true;
}

} // namespace ds2recomp
