#include "arm64_asm.h"
#include "boot_image.h"
#include "cfg.h"
#include "eh_frame.h"
#include "lifter.h"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace ds2recomp;

namespace {

void usage() {
    std::fprintf(stderr,
        "Usage:\n"
        "  ds2-recomp analyze <boot.bin> [--dump-mnemonics <path>]\n"
        "  ds2-recomp lift <boot.bin> -o <out_dir> [--module libc|fios|eboot|all] [--shards N] [--func 0xVA] [--comments]\n"
        "  ds2-recomp lift-bin <boot.bin> -o <game_aot.bin> [--threads N]\n"
        "  ds2-recomp lift-raw <raw.bin> -o <out.S> --symbol <name> [--base 0xVA] [--comments]\n"
        "  ds2-recomp verify-asm <shard.S> <clang_shard.o>\n"
        "  ds2-recomp verify-asm-dir <recomp_all_dir> <clang_obj_dir>\n");
}

int cmd_analyze(int argc, char** argv) {
    if (argc < 3) {
        usage();
        return 1;
    }
    std::string boot_path = argv[2];
    std::string dump_mnemonics_path;
    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "--dump-mnemonics") == 0 && i + 1 < argc) {
            dump_mnemonics_path = argv[++i];
        }
    }

    BootImage img;
    std::string err;
    if (!img.load(boot_path, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    std::printf("=== DCPBOOT1 Image Summary ===\n");
    std::printf("Image size:    %" PRIu64 " bytes (%.2f MiB)\n", img.image_size, double(img.image_size) / (1024.0 * 1024.0));
    std::printf("Entry point:   0x%" PRIx64 "\n", img.entry);
    std::printf("Segments:      %zu  |  Linked modules: %zu  |  Imports: %zu (%zu bundled)  |  Relocs: %zu\n",
                img.segments.size(), img.modules.size(), img.import_names.size(), img.bindings.size(), img.relocs.size());

    EhFrameDiscovery eh;
    if (!discover_eh_frame(img, eh, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    std::printf("\n=== .eh_frame_hdr Discovery ===\n");
    for (const auto& r : eh.regions) {
        std::printf("  %-16s seg=0x%08" PRIx64 "..0x%08" PRIx64 " hdr=0x%08" PRIx64 " FDEs=%u\n",
                    r.module_label.c_str(), r.seg_start, r.seg_end, r.hdr_va, r.fde_count);
    }

    AnalysisReport rep;
    run_static_analysis(img, eh, rep);

    std::printf("\n=== CFG-Guided Static Analysis (Reachable Code Only) ===\n");
    std::printf("Functions:             %" PRIu64 " (%" PRIu64 " FDE + %" PRIu64 " extra) + %" PRIu64 " PLT stubs\n",
                rep.functions_analyzed, rep.fde_functions, rep.discovered_extra_functions, rep.plt_stubs);
    std::printf("Basic blocks:          %" PRIu64 "  |  Total insns: %" PRIu64 "  |  Decode failures: %" PRIu64 "\n",
                rep.total_blocks, rep.total_insns, rep.decode_failures);
    std::printf("Unique mnemonics:      %zu (AVX1: %" PRIu64 " / 256b: %" PRIu64 ", SSE: %" PRIu64 ", BMI: %" PRIu64
                ", x87: %" PRIu64 ", LOCK: %" PRIu64 ", GS TLS: %" PRIu64 ")\n",
                rep.mnemonic_counts.size(), rep.avx_insns, rep.avx_256_insns, rep.sse_insns,
                rep.bmi_insns, rep.x87_insns, rep.lock_insns, rep.gs_insns);
    std::printf("PIC jump tables:       %" PRIu64 "  |  Vtable/reg indirect jmps: %" PRIu64 " / %" PRIu64 "\n",
                rep.ind_jmp_pic_table, rep.ind_jmp_tail_vtable, rep.ind_jmp_other);

    if (!dump_mnemonics_path.empty()) {
        std::vector<std::pair<std::string, uint64_t>> sorted_m(rep.mnemonic_counts.begin(), rep.mnemonic_counts.end());
        std::sort(sorted_m.begin(), sorted_m.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        FILE* mf = std::fopen(dump_mnemonics_path.c_str(), "w");
        if (mf) {
            for (const auto& [name, cnt] : sorted_m) {
                std::fprintf(mf, "%s\t%" PRIu64 "\n", name.c_str(), cnt);
            }
            std::fclose(mf);
        }
    }
    return 0;
}

int cmd_lift(int argc, char** argv) {
    if (argc < 3) {
        usage();
        return 1;
    }
    std::string boot_path = argv[2];
    std::string out_dir;
    LiftOptions opts;

    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "-o") == 0 && i + 1 < argc) out_dir = argv[++i];
        else if (std::strcmp(argv[i], "--module") == 0 && i + 1 < argc) opts.module_filter = argv[++i];
        else if (std::strcmp(argv[i], "--shards") == 0 && i + 1 < argc) opts.shard_count = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--func") == 0 && i + 1 < argc) opts.single_func_va = std::strtoull(argv[++i], nullptr, 0);
        else if (std::strcmp(argv[i], "--comments") == 0) opts.emit_comments = true;
    }
    if (out_dir.empty()) {
        std::fprintf(stderr, "error: -o <out_dir> is required\n");
        return 1;
    }

    BootImage img;
    std::string err;
    if (!img.load(boot_path, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    EhFrameDiscovery eh;
    if (!discover_eh_frame(img, eh, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    AnalysisReport analysis;
    run_static_analysis(img, eh, analysis);

    LiftStats stats;
    if (!lift_boot_image(img, eh, analysis, out_dir, opts, stats, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    std::printf("=== Lift Summary (%s) ===\n", opts.module_filter.c_str());
    std::printf("Functions lifted:   %" PRIu64 "\n", stats.functions_lifted);
    std::printf("Basic blocks:       %" PRIu64 "\n", stats.blocks_lifted);
    std::printf("Instructions:       %" PRIu64 " (handled: %" PRIu64 ", unhandled: %" PRIu64 ", %.4f%% coverage)\n",
                stats.insns_lifted, stats.insns_lifted - stats.insns_unhandled, stats.insns_unhandled,
                stats.insns_lifted ? 100.0 * double(stats.insns_lifted - stats.insns_unhandled) / double(stats.insns_lifted) : 100.0);
    std::printf("PIC jump tables:    %" PRIu64 "\n", stats.pic_tables_lifted);
    if (!stats.unhandled_mnemonics.empty()) {
        std::vector<std::pair<std::string, uint64_t>> u(stats.unhandled_mnemonics.begin(), stats.unhandled_mnemonics.end());
        std::sort(u.begin(), u.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::printf("Top unhandled mnemonics (%zu unique):\n", u.size());
        for (size_t i = 0; i < u.size() && i < 25; ++i) {
            std::printf("  %-18s %" PRIu64 "\n", u[i].first.c_str(), u[i].second);
        }
    }
    return 0;
}

int cmd_lift_raw(int argc, char** argv) {
    if (argc < 3) {
        usage();
        return 1;
    }
    std::string in_path = argv[2];
    std::string out_path;
    struct FuncSpec { uint64_t start; uint64_t end; std::string name; };
    std::vector<FuncSpec> funcs;
    uint64_t single_start = 0, single_end = 0;
    std::string single_sym = "lifted_fn";
    bool comments = false;

    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "-o") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (std::strcmp(argv[i], "--symbol") == 0 && i + 1 < argc) single_sym = argv[++i];
        else if (std::strcmp(argv[i], "--start") == 0 && i + 1 < argc) single_start = std::strtoull(argv[++i], nullptr, 0);
        else if (std::strcmp(argv[i], "--end") == 0 && i + 1 < argc) single_end = std::strtoull(argv[++i], nullptr, 0);
        else if (std::strcmp(argv[i], "--fn") == 0 && i + 3 < argc) {
            // --fn <name> <start> <end>
            FuncSpec fs;
            fs.name = argv[++i];
            fs.start = std::strtoull(argv[++i], nullptr, 0);
            fs.end = std::strtoull(argv[++i], nullptr, 0);
            funcs.push_back(std::move(fs));
        }
        else if (std::strcmp(argv[i], "--comments") == 0) comments = true;
    }
    if (out_path.empty()) {
        std::fprintf(stderr, "error: -o <out.S> is required\n");
        return 1;
    }

    std::ifstream ifs(in_path, std::ios::binary);
    if (!ifs) { std::fprintf(stderr, "error: cannot read %s\n", in_path.c_str()); return 1; }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(ifs)), {});

    if (funcs.empty()) {
        funcs.push_back({single_start, single_end ? single_end : bytes.size(), single_sym});
    }

    Arm64Emitter em;
    em.buf += "#if defined(__APPLE__)\n#define SYM(name) _##name\n#else\n#define SYM(name) name\n#endif\n.text\n";
    LiftStats stats;
    for (const auto& f : funcs) {
        if (!lift_raw_function(bytes.data(), bytes.size(), f.start, f.end, f.name, em, stats, comments)) {
            std::fprintf(stderr, "error: failed to lift %s (0x%" PRIx64 "..0x%" PRIx64 ")\n", f.name.c_str(), f.start, f.end);
            return 1;
        }
    }
    std::ofstream ofs(out_path, std::ios::binary);
    if (!ofs) { std::fprintf(stderr, "error: cannot write %s\n", out_path.c_str()); return 1; }
    ofs.write(em.buf.data(), static_cast<std::streamsize>(em.buf.size()));

    std::printf("Lifted %zu funcs from %s -> %s (%" PRIu64 " insns, %" PRIu64 " PIC tables, %" PRIu64 " unhandled)\n",
                funcs.size(), in_path.c_str(), out_path.c_str(), stats.insns_lifted, stats.pic_tables_lifted, stats.insns_unhandled);
    for (const auto& [m, c] : stats.unhandled_mnemonics) {
        std::fprintf(stderr, "  UNHANDLED: %s (%" PRIu64 ")\n", m.c_str(), c);
    }
    return stats.insns_unhandled ? 2 : 0;
}

int cmd_lift_bin(int argc, char** argv) {
    if (argc < 3) {
        usage();
        return 1;
    }
    std::string boot_path = argv[2];
    std::string out_path;
    uint32_t threads = 0;
    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "-o") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (std::strcmp(argv[i], "--threads") == 0 && i + 1 < argc) threads = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    }
    if (out_path.empty()) {
        std::fprintf(stderr, "error: -o <game_aot.bin> is required\n");
        return 1;
    }

    auto t0 = std::chrono::steady_clock::now();
    BootImage img;
    std::string err;
    if (!img.load(boot_path, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    EhFrameDiscovery eh;
    if (!discover_eh_frame(img, eh, err)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    AnalysisReport analysis;
    run_static_analysis(img, eh, analysis);
    auto t1 = std::chrono::steady_clock::now();

    LiftStats stats;
    if (!lift_boot_image_to_bundle(img, eh, analysis, out_path, threads, stats, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    auto t2 = std::chrono::steady_clock::now();
    double dt_an = std::chrono::duration<double>(t1 - t0).count();
    double dt_lf = std::chrono::duration<double>(t2 - t1).count();
    uint64_t fsz = std::filesystem::file_size(out_path);
    std::printf("=== Direct Binary Bundle Summary ===\n");
    std::printf("Output:      %s (%.2f MiB)\n", out_path.c_str(), double(fsz) / (1024.0 * 1024.0));
    std::printf("Functions:   %" PRIu64 "  |  Blocks: %" PRIu64 "  |  Insns: %" PRIu64 " (unhandled: %" PRIu64 ")\n",
                stats.functions_lifted, stats.blocks_lifted, stats.insns_lifted, stats.insns_unhandled);
    std::printf("Timing:      analyze=%.2fs  lift+assemble+link=%.2fs  total=%.2fs\n",
                dt_an, dt_lf, dt_an + dt_lf);
    return 0;
}

int cmd_verify_asm(int argc, char** argv) {
    if (argc < 4) { usage(); return 1; }
    std::string report, err;
    if (!verify_asm_against_clang_obj(argv[2], argv[3], report, err)) {
        std::fprintf(stderr, "FAIL: %s\n", err.c_str());
        return 1;
    }
    std::printf("PASS: %s (%s)\n", argv[2], report.c_str());
    return 0;
}

int cmd_verify_asm_dir(int argc, char** argv) {
    if (argc < 4) { usage(); return 1; }
    std::filesystem::path s_dir(argv[2]);
    std::filesystem::path o_dir(argv[3]);
    int passed = 0, failed = 0;
    for (int i = 0; i < 64; ++i) {
        char sname[32], oname[48];
        std::snprintf(sname, sizeof(sname), "shard_%03d.S", i);
        std::snprintf(oname, sizeof(oname), "asm_shard_%03d.S.o", i);
        auto sp = s_dir / sname;
        auto op = o_dir / oname;
        if (!std::filesystem::exists(sp) || !std::filesystem::exists(op)) continue;
        std::string report, err;
        if (verify_asm_against_clang_obj(sp.string(), op.string(), report, err)) {
            std::printf("PASS %s: %s\n", sname, report.c_str());
            ++passed;
        } else {
            std::fprintf(stderr, "FAIL %s: %s\n", sname, err.c_str());
            ++failed;
        }
    }
    std::printf("=== Summary: %d passed, %d failed ===\n", passed, failed);
    return failed ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 1;
    }
    if (std::strcmp(argv[1], "analyze") == 0) return cmd_analyze(argc, argv);
    if (std::strcmp(argv[1], "lift") == 0) return cmd_lift(argc, argv);
    if (std::strcmp(argv[1], "lift-bin") == 0) return cmd_lift_bin(argc, argv);
    if (std::strcmp(argv[1], "lift-raw") == 0) return cmd_lift_raw(argc, argv);
    if (std::strcmp(argv[1], "verify-asm") == 0) return cmd_verify_asm(argc, argv);
    if (std::strcmp(argv[1], "verify-asm-dir") == 0) return cmd_verify_asm_dir(argc, argv);
    usage();
    return 1;
}
