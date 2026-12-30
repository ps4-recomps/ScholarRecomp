#pragma once

#include "boot_image.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ds2recomp {

struct FunctionInfo {
    uint64_t start = 0;
    uint64_t end = 0;      // exclusive
    uint64_t lsda = 0;     // 0 if none
    int module_index = -1; // -1 = eboot, >= 0 = modules[idx]
    bool from_fde = true;
    std::vector<uint64_t> landing_pads;
};

struct EhFrameRegion {
    uint64_t seg_start = 0;
    uint64_t seg_end = 0;
    uint64_t hdr_va = 0;
    uint64_t eh_frame_va = 0;
    uint32_t fde_count = 0;
    int module_index = -1;
    std::string module_label;
};

struct EhFrameDiscovery {
    std::vector<EhFrameRegion> regions;
    std::vector<FunctionInfo> functions;
    uint64_t total_lsda_functions = 0;
    uint64_t total_landing_pads = 0;
};

bool discover_eh_frame(const BootImage& img, EhFrameDiscovery& out, std::string& err);

} // namespace ds2recomp
