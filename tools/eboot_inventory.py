"""Phase 0 inventory of the PS4 game's executables: imports, instructions, middleware.

Reads plaintext (fake-PKG) SELF files: the eboot and the game's own sce_module/*.prx. Uses the
template's SELF parser (Dragon's Crown Pro's scripts/ps4_module.py, GPL-2.0-or-later) and
shadPS4's aerolib.inl for NID -> name. Nothing is executed; nothing is written except --out.

Usage:
  python -I tools/eboot_inventory.py --ps4-module <dir with ps4_module.py> --aerolib <aerolib.inl>
      --out <inventory.json> <eboot.bin> [<module.prx> ...]
"""
import argparse
import collections
import json
import re
import sys
from pathlib import Path

PT_LOAD = 1
PF_X = 1
E_TYPES = {0xFE00: 'ET_SCE_EXEC', 0xFE10: 'ET_SCE_DYNEXEC', 0xFE18: 'ET_SCE_DYNAMIC'}

# Instructions a PC may lack, or that differ between AMD and Intel (research: CPU patches).
WATCH = {
    'sse4a': {'extrq', 'insertq', 'movntss', 'movntsd'},
    'movbe': {'movbe'},
    'bmi1': {'andn', 'bextr', 'blsi', 'blsmsk', 'blsr', 'tzcnt'},
    'bmi2': {'bzhi', 'pdep', 'pext', 'rorx', 'sarx', 'shlx', 'shrx', 'mulx'},
    'lzcnt': {'lzcnt'},
    'popcnt': {'popcnt'},
    'tbm': {'blcfill', 'blci', 'blcic', 'blcmsk', 'blcs', 'blsfill', 'blsic', 't1mskc', 'tzmsk'},
    'f16c': {'vcvtph2ps', 'vcvtps2ph'},
    'fma': set(),            # filled below: vfmadd*/vfmsub*/vfnmadd*/vfnmsub*
    'xop_fma4': set(),       # filled below: vfmaddps (FMA4) / vp* XOP forms
    'rcp_rsqrt': {'rcpps', 'rcpss', 'rsqrtps', 'rsqrtss', 'vrcpps', 'vrcpss', 'vrsqrtps', 'vrsqrtss'},
    'syscall': {'syscall', 'int'},
    'rdtsc': {'rdtsc', 'rdtscp'},
    'cpuid': {'cpuid'},
}
FMA3 = re.compile(r'^vf(n?)m(add|sub|addsub|subadd)(132|213|231)(p|s)(s|d)$')
FMA4 = re.compile(r'^vf(n?)m(add|sub|addsub|subadd)(p|s)(s|d)$')
XOP = re.compile(r'^vp(cmov|perm|rot|sha|shl|macs|madcs|com|hadd|hsub)|^vfrcz')

MARKERS = ['FMOD', 'Wwise', 'AK::', 'Havok', 'Scaleform', 'Bink', 'Granny', 'Demonware', 'bdLog',
           'protobuf', 'google::protobuf', 'Lua', 'zlib', 'lz4', 'Oodle', 'Miles', 'CRI ', 'CriWare',
           'ATRAC9', 'Ngs2', 'XVar', 'Season', 'ChallengeRift', 'Neo', '4K', 'Battle.net', 'GameSession',
           'Couch', 'Local Coop', 'LocalCoop', 'Player 2', 'SignIn', 'Sign In', 'Assert']


def load_aerolib(path):
    text = Path(path).read_text(errors='replace')
    return dict(re.findall(r'STUB\(\s*"([^"]+)",\s*([^)\s]+)\s*\)', text))


def scan_code(elf, ph):
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.skipdata = True
    counts = collections.Counter()
    mnemonics = collections.Counter()
    fs_refs = 0
    total = 0
    code_bytes = 0
    for p in ph:
        if p['type'] != PT_LOAD or not p['flags'] & PF_X or not p['filesz']:
            continue
        code = elf[p['offset']:p['offset'] + p['filesz']]
        code_bytes += len(code)
        for _addr, _size, mnem, ops in md.disasm_lite(code, p['vaddr']):
            total += 1
            if mnem == '.byte':
                counts['undecodable_bytes'] += 1
                continue
            mnemonics[mnem] += 1
            if 'fs:' in ops:
                fs_refs += 1
    for group, names in WATCH.items():
        for m in names:
            if mnemonics[m]:
                counts[group] += mnemonics[m]
    for m, n in mnemonics.items():
        if FMA3.match(m):
            counts['fma'] += n
        elif FMA4.match(m) or XOP.match(m):
            counts['xop_fma4'] += n
    counts['fs_operands'] = fs_refs
    avx = sum(n for m, n in mnemonics.items() if m.startswith('v'))
    detail = {g: sorted((m, mnemonics[m]) for m in WATCH[g] if mnemonics[m]) for g in WATCH}
    return dict(code_bytes=code_bytes, instructions=total, avx_instructions=avx,
                groups=dict(counts), detail={k: v for k, v in detail.items() if v})


def scan_strings(elf):
    found = {}
    for m in MARKERS:
        n = len(re.findall(re.escape(m.encode()), elf))
        if n:
            found[m] = n
    mangled = len(re.findall(rb'_ZN[0-9A-Za-z_]{6,}', elf))
    return dict(markers=found, mangled_names=mangled)


def inventory(path, ps4_module, names):
    mod = ps4_module.read_module(path)
    header, ph = mod['header'], mod['ph']
    loads = [dict(vaddr=hex(p['vaddr']), memsz=p['memsz'], flags=p['flags']) for p in ph if p['type'] == PT_LOAD]
    imports = collections.defaultdict(list)
    exports = 0
    for s in mod['symbols']:
        ident = s['identity']
        if not ident:
            continue
        nid, (lib, _ver), (module, _mver) = ident
        if s['section'] == 0:
            imports[lib].append(dict(nid=nid, name=names.get(nid), module=module))
        else:
            exports += 1
    unnamed = sum(1 for lst in imports.values() for i in lst if not i['name'])
    return dict(
        file=path.name, size=mod['size'], sha256=mod['sha256'],
        e_type=E_TYPES.get(header[1], hex(header[1])), entry=hex(header[4]),
        section_headers=header[12], sdk_version=hex(ps4_module.procparam_sdk_version(mod) or 0),
        needed=mod['needed'], loads=loads, exports=exports,
        import_count=sum(len(v) for v in imports.values()), unnamed_imports=unnamed,
        imports={lib: sorted(v, key=lambda i: i['name'] or i['nid']) for lib, v in sorted(imports.items())},
        code=scan_code(mod['elf'], ph), strings=scan_strings(mod['elf']))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--ps4-module', required=True)
    ap.add_argument('--aerolib', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('modules', nargs='+')
    args = ap.parse_args()
    sys.path.insert(0, str(Path(args.ps4_module).resolve()))
    import ps4_module
    names = load_aerolib(args.aerolib)
    result = [inventory(Path(m), ps4_module, names) for m in args.modules]
    Path(args.out).write_text(json.dumps(result, indent=1))
    for r in result:
        print(f"== {r['file']}: {r['size']:,} bytes, {r['e_type']}, sdk {r['sdk_version']}, "
              f"entry {r['entry']}, section headers {r['section_headers']}")
        print(f"   needed: {', '.join(r['needed'])}")
        for l in r['loads']:
            print(f"   LOAD {l['vaddr']} {l['memsz']:,} flags {l['flags']}")
        print(f"   imports {r['import_count']} ({r['unnamed_imports']} unnamed), exports {r['exports']}")
        for lib, lst in r['imports'].items():
            print(f"     {lib:28} {len(lst)}")
        c = r['code']
        print(f"   code {c['code_bytes']:,} bytes, {c['instructions']:,} instructions, {c['avx_instructions']:,} VEX")
        print(f"   groups {c['groups']}")
        for g, d in c['detail'].items():
            print(f"     {g}: {d}")
        print(f"   strings {r['strings']}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
