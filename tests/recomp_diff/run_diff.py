"""Automated Hardware-True Differential Verification Harness:
  1. Compiles tests/recomp_diff/kernels.c -> x86-64 ELF (AMD Jaguar / PS4 ISA: -march=btver2 -O2 -fPIC)
  2. Links flat virtual-address image (so .text + .rodata + PIC jump tables share exact offsets)
  3. Runs native host x86-64 oracle on the exact compiled x86-64 bytes
  4. Lifts the exact compiled x86-64 bytes -> ARM64 assembly via ds2-recomp lift-raw
  5. Cross-compiles runner_arm64 + lifted .S + aot_trampoline.S + aot_runtime.c with Android NDK Clang
  6. Pushes & executes on a connected ARM64 Android device via adb and diffs EVERY line bit-for-bit!

Usage:
  py -3.12 tests/recomp_diff/run_diff.py [--serial <adb_serial>] [--ndk <ndk_root>]
"""
import argparse, glob, os, shutil, struct, subprocess, sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
TEST_DIR = os.path.dirname(os.path.abspath(__file__))
WORK = os.path.join(REPO, "build", "recomp_diff")
os.makedirs(WORK, exist_ok=True)

KERNELS = [
    "kern_alu_flags",
    "kern_mul_div",
    "kern_shifts_bitops",
    "kern_bmi1",
    "kern_avx1_fp128",
    "kern_avx1_fp256",
    "kern_avx1_int",
    "kern_fp_edges",
    "kern_atomics",
    "kern_switch_loop",
    "kern_x87_math",
    "kern_helper_mix",
    "kern_fib_rec",
    "kern_calls_indirect",
]

def find_tool(name):
    p = shutil.which(name)
    if p:
        return p
    raise RuntimeError(f"Required tool '{name}' not found on PATH")

def find_ndk_clang(ndk_arg):
    roots = []
    if ndk_arg:
        roots.append(ndk_arg)
    for env in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "NDK_HOME"):
        if os.environ.get(env):
            roots.append(os.environ[env])
    sdk = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT")
    if sdk:
        roots.extend(sorted(glob.glob(os.path.join(sdk, "ndk", "*")), reverse=True))
    if os.name == "nt":
        roots.extend(sorted(glob.glob(os.path.join(os.environ.get("SystemDrive", "C:") + os.sep, "Android", "Sdk", "ndk", "*")), reverse=True))
    ext = ".cmd" if os.name == "nt" else ""
    for root in roots:
        matches = sorted(glob.glob(os.path.join(root, "toolchains", "llvm", "prebuilt", "*", "bin", f"aarch64-linux-android*-clang{ext}")), reverse=True)
        for m in matches:
            if not m.endswith(f"++{ext}"):
                return m
    raise RuntimeError("Android NDK aarch64-linux-android*-clang not found (pass --ndk or set ANDROID_NDK_HOME)")

def detect_adb_serial(serial_arg):
    if serial_arg:
        return serial_arg
    out = subprocess.check_output(["adb", "devices"], text=True)
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            return parts[0]
    raise RuntimeError("No connected adb device found (pass --serial)")

def run(cmd, **kw):
    print("+", " ".join(cmd))
    r = subprocess.run(cmd, **kw)
    if r.returncode != 0:
        sys.exit(r.returncode)
    return r

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial", default=None, help="adb device serial (auto-detected if omitted)")
    ap.add_argument("--ndk", default=None, help="Android NDK root path")
    ap.add_argument("--recomp", default=None, help="Path to ds2-recomp executable")
    args = ap.parse_args()

    clang_x64 = find_tool("clang")
    lld_elf   = find_tool("ld.lld")
    nm_tool   = find_tool("llvm-nm")
    ndk_clang = find_ndk_clang(args.ndk)
    adb_serial = detect_adb_serial(args.serial)

    exe_ext = ".exe" if os.name == "nt" else ""
    ds2_recomp = args.recomp
    if not ds2_recomp:
        for cand in [
            os.path.join(REPO, "build", "cmake", "clang64", "bin", f"ds2-recomp{exe_ext}"),
            os.path.join(REPO, "build", "cmake", "linux", "bin", "ds2-recomp"),
        ]:
            if os.path.exists(cand):
                ds2_recomp = cand
                break
    if not ds2_recomp or not os.path.exists(ds2_recomp):
        raise RuntimeError("ds2-recomp executable not found; build it first or pass --recomp")

    # 1. Compile kernels.c for x86-64 Linux ELF (System V ABI, AMD Jaguar = PS4 ISA)
    obj_elf = os.path.join(WORK, "kernels.o")
    run([clang_x64, "-target", "x86_64-unknown-linux-gnu", "-march=btver2", "-O2", "-fPIC",
         "-fvisibility=hidden", "-ffreestanding", "-D__MM_MALLOC_H",
         "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-c",
         os.path.join(TEST_DIR, "kernels.c"), "-o", obj_elf])

    # 2. Link into a flat ELF shared object with base VA 0 so all PT_LOAD segments pack into flat_image.bin
    elf_so = os.path.join(WORK, "kernels.elf")
    run([lld_elf, "-m", "elf_x86_64", "-shared", "-Bsymbolic", "--image-base=0", obj_elf, "-o", elf_so])

    with open(elf_so, "rb") as f:
        elf = f.read()

    e_phoff = struct.unpack_from("<Q", elf, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", elf, 54)
    max_end = 0
    loads = []
    for i in range(e_phnum):
        p_type, p_flags, p_off, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from(
            "<IIQQQQQQ", elf, e_phoff + i * e_phentsize)
        if p_type == 1:  # PT_LOAD
            loads.append((p_off, p_vaddr, p_filesz, p_memsz))
            max_end = max(max_end, p_vaddr + p_memsz)

    flat = bytearray(max_end)
    for p_off, p_vaddr, p_filesz, _ in loads:
        flat[p_vaddr:p_vaddr + p_filesz] = elf[p_off:p_off + p_filesz]

    flat_path = os.path.join(WORK, "flat_image.bin")
    with open(flat_path, "wb") as f:
        f.write(flat)

    nm_out = subprocess.check_output([nm_tool, "-S", "--defined-only", elf_so], text=True)
    syms = {}
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 4 and parts[3] in KERNELS:
            syms[parts[3]] = (int(parts[0], 16), int(parts[1], 16))

    for k in KERNELS:
        assert k in syms, f"missing kernel symbol {k}"
        print(f"  {k:<22} va=0x{syms[k][0]:x}..0x{syms[k][0]+syms[k][1]:x} ({syms[k][1]} B)")

    symtab_h = os.path.join(WORK, "kernels_symtab.h")
    with open(symtab_h, "w") as f:
        f.write("typedef struct { const char *name; uint64_t offset; } KernelSym;\n")
        f.write("static const KernelSym kKernelSyms[] = {\n")
        for k in KERNELS:
            f.write(f'    {{"{k}", 0x{syms[k][0]:x}ULL}},\n')
        f.write("    {NULL, 0}\n};\n")

    # 3. Build & run host x86-64 native oracle
    x64_exe = os.path.join(WORK, f"runner_x64{exe_ext}")
    run([clang_x64, "-O2", "-I", WORK, "-I", TEST_DIR,
         os.path.join(TEST_DIR, "runner_x64.c"), "-o", x64_exe])
    oracle_out = subprocess.check_output([x64_exe, flat_path], text=True)
    print("\n=== Host x86-64 Oracle Output ===")
    print(oracle_out.rstrip())

    # 4. Lift all kernels from flat_image.bin -> ARM64 assembly via ds2-recomp lift-raw
    lifted_s = os.path.join(WORK, "lifted_kernels.S")
    lift_cmd = [ds2_recomp, "lift-raw", flat_path, "-o", lifted_s, "--comments"]
    for k in KERNELS:
        st, sz = syms[k]
        lift_cmd += ["--fn", k, hex(st), hex(st + sz)]
    run(lift_cmd)

    # 5. Cross-compile ARM64 runner + lifted_kernels.S + aot_trampoline.S + aot_runtime.c with Android NDK
    arm64_exe = os.path.join(WORK, "runner_arm64")
    run([ndk_clang, "-O2", "-I", os.path.join(REPO, "src"), "-I", WORK, "-I", TEST_DIR,
         os.path.join(TEST_DIR, "runner_arm64.c"),
         lifted_s,
         os.path.join(REPO, "recomp", "runtime", "aot_trampoline.S"),
         os.path.join(REPO, "recomp", "runtime", "aot_runtime.c"),
         "-lm", "-o", arm64_exe])

    # 6. Push to Android ARM64 hardware via adb and execute
    run(["adb", "-s", adb_serial, "push", arm64_exe, "/data/local/tmp/ds2_diff_arm64"])
    run(["adb", "-s", adb_serial, "push", flat_path, "/data/local/tmp/ds2_diff_flat.bin"])
    run(["adb", "-s", adb_serial, "shell", "chmod +x /data/local/tmp/ds2_diff_arm64"])
    arm64_out = subprocess.check_output(
        ["adb", "-s", adb_serial, "shell", "/data/local/tmp/ds2_diff_arm64 /data/local/tmp/ds2_diff_flat.bin"],
        text=True)
    print("\n=== Android ARM64 Lifted Output ===")
    print(arm64_out.rstrip())

    # 7. Bit-exact line-by-line comparison
    o_lines = [l.strip() for l in oracle_out.strip().splitlines()]
    a_lines = [l.strip() for l in arm64_out.strip().splitlines()]
    mismatches = 0
    print("\n=== Bit-Exact Differential Verdict ===")
    for i in range(max(len(o_lines), len(a_lines))):
        ol = o_lines[i] if i < len(o_lines) else "<EOF>"
        al = a_lines[i] if i < len(a_lines) else "<EOF>"
        if ol != al:
            print(f"  MISMATCH line {i}:\n    x86-64: {ol}\n    ARM64 : {al}")
            mismatches += 1
    if mismatches == 0:
        print(f"PASS: ALL {len(o_lines)}/{len(o_lines)} hardware differential test vectors MATCH BIT-FOR-BIT!")
    else:
        print(f"FAIL: {mismatches} mismatches!")
        sys.exit(1)

if __name__ == "__main__":
    main()
