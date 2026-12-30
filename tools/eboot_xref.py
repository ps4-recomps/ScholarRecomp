"""Cross-references in a PS4 executable: which functions use a string, which call a function.

For finding the game functions D3Hack hooks on the Switch (by their strings, XVar names and callers) in the
stripped PS4 eboot. The module is loaded at address 0 as in its program headers; function bounds come from
.eh_frame_hdr inside the code segment (as src/redzone.c finds them). References found:

  code   RIP-relative lea/mov (REX.W 8D/8B, ModRM mod=00 rm=101) whose target is the address;
  data   relative relocations (R_X86_64_RELATIVE) whose addend is the address: pointers in tables,
         for example a registry of named variables;
  calls  direct calls (E8 rel32) to the address.

Usage:
  python -I tools/eboot_xref.py <eboot.bin> --ps4-module <scripts dir> strings <text> [<text> ...] [--exact]
  python -I tools/eboot_xref.py <eboot.bin> --ps4-module <scripts dir> callers <hex address> [...]
  python -I tools/eboot_xref.py <eboot.bin> --ps4-module <scripts dir> function <hex address>
  python -I tools/eboot_xref.py <eboot.bin> --ps4-module <scripts dir> registrations <hex>=<label> [...]
`function` lists a function's RIP-relative references (with strings) and direct calls in address order;
`registrations` lists each call to the given registrars with the name and data objects loaded just before
it (the XVar registrars: docs/01-research.md).
`strings` matches substrings of NUL-terminated strings (--exact: whole strings). Addresses are image offsets,
as the loader's fault reports and the red-zone pass use them. Nothing from the eboot is written anywhere.
"""
import argparse
import bisect
import re
import struct
import sys
from pathlib import Path

PT_LOAD = 1
R_X86_64_RELATIVE = 8


class Image:
    def __init__(self, path, ps4_module):
        sys.path.insert(0, str(ps4_module))
        import ps4_module as pm  # DCP's reader: SELF → ELF, dynamic data
        self.module = pm.read_module(Path(path))
        elf, ph = self.module['elf'], self.module['ph']
        loads = [p for p in ph if p['type'] == PT_LOAD]
        size = max(p['vaddr'] + p['memsz'] for p in loads)
        self.data = bytearray(size)
        self.code = []
        for p in loads:
            self.data[p['vaddr']:p['vaddr'] + p['filesz']] = elf[p['offset']:p['offset'] + p['filesz']]
            if p['flags'] & 1:
                self.code.append((p['vaddr'], p['vaddr'] + p['memsz']))
        self.relocs = [(t, a) for t, kind, _sym, a in self.module['relocs'] if kind == R_X86_64_RELATIVE]
        self.starts = self._function_starts()

    def _function_starts(self):
        """Sorted function starts from .eh_frame_hdr (version 1, pcrel|sdata4, udata4 count, datarel|sdata4)."""
        starts = []
        for begin, end in self.code:
            at = self.data.find(b'\x01\x1b\x03\x3b', begin, end)
            while at >= 0:
                count = struct.unpack_from('<I', self.data, at + 8)[0]
                if 0 < count < 1000000 and at + 12 + count * 8 <= end:
                    table = [at + struct.unpack_from('<i', self.data, at + 12 + i * 8)[0] for i in range(count)]
                    if table == sorted(table) and all(begin <= s < end for s in table):
                        starts += table
                        break
                at = self.data.find(b'\x01\x1b\x03\x3b', at + 1, end)
        return sorted(set(starts))

    def function_of(self, address):
        i = bisect.bisect_right(self.starts, address) - 1
        return self.starts[i] if i >= 0 else None

    def code_refs(self, targets):
        """{target: [instruction address]} for RIP-relative lea/mov with these targets."""
        targets = set(targets)
        found = {t: [] for t in targets}
        pattern = re.compile(rb'[\x48\x4c][\x8d\x8b][\x05\x0d\x15\x1d\x25\x2d\x35\x3d]', re.S)
        for begin, end in self.code:
            for m in pattern.finditer(self.data, begin, end - 7):
                at = m.start()
                target = at + 7 + struct.unpack_from('<i', self.data, at + 3)[0]
                if target in targets:
                    found[target].append(at)
        return found

    def calls_to(self, targets):
        targets = set(targets)
        found = {t: [] for t in targets}
        for begin, end in self.code:
            at = self.data.find(b'\xe8', begin, end - 5)
            while at >= 0:
                target = at + 5 + struct.unpack_from('<i', self.data, at + 1)[0]
                if target in targets:
                    found[target].append(at)
                at = self.data.find(b'\xe8', at + 1, end - 5)
        return found

    def strings(self, text, exact):
        needle = text.encode()
        hits = []
        at = self.data.find(needle)
        while at >= 0:
            start = self.data.rfind(b'\0', 0, at) + 1
            stop = self.data.find(b'\0', at)
            if not exact or (start == at and stop == at + len(needle)):
                hits.append((start, self.data[start:stop].decode('utf-8', 'replace')))
            at = self.data.find(needle, at + 1)
        return sorted(set(hits))


def describe(image, address):
    f = image.function_of(address)
    return '%#x (function %#x+%#x)' % (address, f, address - f) if f is not None else '%#x' % address


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('eboot', type=Path)
    parser.add_argument('--ps4-module', type=Path, required=True, help="folder with DCP's ps4_module.py")
    parser.add_argument('command', choices=('strings', 'callers', 'function', 'registrations'))
    parser.add_argument('items', nargs='+')
    parser.add_argument('--exact', action='store_true')
    args = parser.parse_args()
    image = Image(args.eboot, args.ps4_module)
    print('%s: %d functions (.eh_frame_hdr), %d relative relocations' % (args.eboot.name, len(image.starts),
                                                                           len(image.relocs)))
    if args.command == 'strings':
        for text in args.items:
            hits = image.strings(text, args.exact)
            print('== %r: %d strings' % (text, len(hits)))
            refs = image.code_refs([a for a, _ in hits])
            for address, value in hits[:30]:
                print('  %#x %s' % (address, ascii(value[:100])))
                for at in refs[address][:20]:
                    print('    code ' + describe(image, at))
                for target, addend in image.relocs:
                    if addend == address:
                        print('    data pointer at %#x' % target)
    elif args.command == 'registrations':
        # Calls to these registrars (the XVar ones, docs/01-research.md) with the name string and the data
        # objects (>= the relro start) loaded in the 40 bytes before each call.
        registrars = {int(x.split('=')[0], 16): (x.split('=') + [''])[1] for x in args.items}
        data_start = min(p['vaddr'] for p in image.module['ph'] if p['type'] == 0x61000010) \
            if any(p['type'] == 0x61000010 for p in image.module['ph']) else 0
        lea = re.compile(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]', re.S)
        for target, sites in image.calls_to(list(registrars)).items():
            for at in sorted(sites):
                name, objects = '', []
                for m in lea.finditer(image.data, max(0, at - 40), at):
                    t = m.start() + 7 + struct.unpack_from('<i', image.data, m.start() + 3)[0]
                    stop = image.data.find(b'\0', t, t + 80) if 0 <= t < len(image.data) else -1
                    text = image.data[t:stop] if stop > t else b''
                    if text and all(32 <= c < 127 for c in text):
                        name = text.decode()
                    elif t >= data_start:
                        objects.append('%#x' % t)
                print('%-8s %-40s %-24s at %s' % (registrars[target] or '%#x' % target, name, ' '.join(objects),
                                                  describe(image, at)))
    elif args.command == 'callers':
        targets = [int(x, 16) for x in args.items]
        for target, sites in image.calls_to(targets).items():
            print('== callers of %#x: %d' % (target, len(sites)))
            for at in sites[:60]:
                print('  ' + describe(image, at))
    else:
        for x in args.items:
            address = int(x, 16)
            f = image.function_of(address)
            i = image.starts.index(f) if f in image.starts else -1
            end = image.starts[i + 1] if 0 <= i < len(image.starts) - 1 else f + 0x1000
            print('%#x: function %#x..%#x' % (address, f, end))
            # In address order: RIP-relative references (with the string there, if any) and direct calls.
            # A byte scan, not a disassembly: an occasional false hit inside another instruction is possible.
            found = []
            for m in re.finditer(rb'[\x48\x4c][\x8d\x8b][\x05\x0d\x15\x1d\x25\x2d\x35\x3d]', image.data[f:end]):
                at = f + m.start()
                target = at + 7 + struct.unpack_from('<i', image.data, at + 3)[0]
                if 0 <= target < len(image.data):
                    stop = image.data.find(b'\0', target, target + 200)
                    text = image.data[target:stop] if stop > target else b''
                    printable = text and all(32 <= c < 127 for c in text)
                    found.append((at, 'ref  %#x %s' % (target, ascii(text.decode()) if printable else '')))
            at = image.data.find(b'\xe8', f, end - 5)
            while at >= 0:
                target = at + 5 + struct.unpack_from('<i', image.data, at + 1)[0]
                if target in image.starts:
                    found.append((at, 'call %#x' % target))
                at = image.data.find(b'\xe8', at + 1, end - 5)
            for at, what in sorted(found):
                print('  +%#06x %s' % (at - f, what))


if __name__ == '__main__':
    main()
