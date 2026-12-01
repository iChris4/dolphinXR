#!/usr/bin/env python3
"""Relocatable modules (the SDK's .rel files) linked at canonical addresses, for a module build.

A game that links RELs with OSLink puts them where its allocator says, and may vary that from run
to run (F-Zero GX pads every allocation by a random amount). DolRecomp then compiles each REL at a
canonical address instead: this links every REL there, appends the result to the DOL DolRecomp
reads, and records what the generated code and the chassis need to run that code wherever the game
links it:

  <out.dol>.rels    the modules and their sections, each section a numbered slot whose run-time
                    start the chassis fills in (dolrecomp_rel_base[slot]) from the module's header
                    once the game linked it;
  <out.dol>.relocs  the instructions holding a relocated address (the HA, HI and LO halves of
                    lis/addi, lis/lwz pairs into a module): DolRecomp computes their immediate from
                    the slot's run-time start plus the addend, the value OSLink writes;
  <out.dol>.masks   the code words OSLink rewrites (those, and branches out of their section): their
                    bytes differ with where the module is, so chunk hashes leave them out;
  <out.dol>.funcs   function starts from per-module symbol files, when given (dtk's
                    <symbols dir>/<module>.txt), so that functions only called through pointers get
                    chunks of their own.

Usage: rel_link.py <in.dol> <out.dol> [--symbols DIR] <file.rel>...

A module's name is its file name up to ".rel" (fze.main.rel -> fze.main).

The canonical link follows gcn-recomp's recomp/rel.py (https://github.com/ethannicholas/gcn-recomp),
MIT License, Copyright (c) 2026 Ethan Nicholas:

  Permission is hereby granted, free of charge, to any person obtaining a copy of this software
  and associated documentation files (the "Software"), to deal in the Software without
  restriction, including without limitation the rights to use, copy, modify, merge, publish,
  distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
  Software is furnished to do so, subject to the following conditions: The above copyright notice
  and this permission notice shall be included in all copies or substantial portions of the
  Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
  INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE
  AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
  DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
"""
import os
import re
import struct
import sys

# Canonical layout: where no guest code runs. The code goes above the 24 MB of RAM (8 MB there,
# within a relative branch (32 MB) of the DOL's), or, when there is more of it (Sonic Adventure 2
# Battle: 22 MB in 76 modules), just below 0x80000000, still within a branch of the DOL. Data and
# bss follow from 0x82000000: nothing runs there, and only their run-time addresses are used.
TEXT_BASE_HIGH = 0x81800000
TEXT_HIGH_LIMIT = 0x82000000
DATA_BASE = 0x82000000

R_PPC_NONE, R_PPC_ADDR32, R_PPC_ADDR24, R_PPC_ADDR16, R_PPC_ADDR16_LO = 0, 1, 2, 3, 4
R_PPC_ADDR16_HI, R_PPC_ADDR16_HA, R_PPC_ADDR14, R_PPC_REL24, R_PPC_REL14 = 5, 6, 7, 10, 11
R_PPC_REL32 = 26
R_DOLPHIN_NOP, R_DOLPHIN_SECTION, R_DOLPHIN_END = 201, 202, 203


class Rel:
    def __init__(self, name, data):
        self.name = name
        self.data = data
        (self.id, _, _, nsec, self.sec_off, _, _, self.version) = struct.unpack_from('>8I', data, 0)
        self.prolog_sec, self.epilog_sec, self.unres_sec, self.bss_sec = struct.unpack_from('>4B', data, 0x30)
        self.prolog, self.epilog, self.unresolved = struct.unpack_from('>3I', data, 0x34)
        imp_off, imp_size = struct.unpack_from('>2I', data, 0x28)
        self.sections = []  # (file offset or 0, size, executable)
        for k in range(nsec):
            off, size = struct.unpack_from('>2I', data, self.sec_off + k * 8)
            self.sections.append((off & ~1, size, bool(off & 1)))
        self.imports = []  # (module id, [(type, section, offset, target section, addend)])
        for k in range(imp_size // 8):
            mod, roff = struct.unpack_from('>2I', data, imp_off + k * 8)
            relocs, sec, off = [], 0, 0
            p = roff
            while True:
                delta, typ, tsec, addend = struct.unpack_from('>HBBI', data, p)
                p += 8
                off += delta
                if typ == R_DOLPHIN_END:
                    break
                if typ == R_DOLPHIN_SECTION:
                    sec, off = tsec, 0
                    continue
                if typ != R_DOLPHIN_NOP:
                    relocs.append((typ, sec, off, tsec, addend))
            self.imports.append((mod, relocs))

    def is_bss(self, k):
        off, size, exe = self.sections[k]
        return size != 0 and (k == self.bss_sec or (off == 0 and not exe))


def write_dol(path, sections, bss, entry):
    """sections: [(addr, bytes, is_text)]. At most 7 text and 11 data."""
    text = [s for s in sections if s[2]]
    data = [s for s in sections if not s[2]]
    if len(text) > 7 or len(data) > 11:
        sys.exit('error: too many sections for a DOL')
    offs, addrs, sizes = [0] * 18, [0] * 18, [0] * 18
    body = bytearray()
    pos = 0x100
    for slot, (a, b, _) in list(enumerate(text)) + [(7 + k, s) for k, s in enumerate(data)]:
        offs[slot], addrs[slot], sizes[slot] = pos, a, len(b)
        body += b
        pos += len(b)
    hdr = struct.pack('>18I18I18I3I', *offs, *addrs, *sizes, bss[0], bss[1], entry)
    hdr += bytes(0x100 - len(hdr))
    with open(path, 'wb') as f:
        f.write(hdr + body)


def read_dol_sections(path):
    with open(path, 'rb') as f:
        d = f.read()
    offs = struct.unpack('>18I', d[0:0x48])
    addrs = struct.unpack('>18I', d[0x48:0x90])
    sizes = struct.unpack('>18I', d[0x90:0xD8])
    bss_addr, bss_size, entry = struct.unpack('>3I', d[0xD8:0xE4])
    secs = [(addrs[k], d[offs[k]:offs[k] + sizes[k]], k < 7) for k in range(18) if sizes[k]]
    return secs, (bss_addr, bss_size), entry


SYM_RE = re.compile(r'^(\S+) = (\.?\w+):0x([0-9A-Fa-f]+); // (.*)$')


def section_names(r, splits_path):
    """dtk's section names for a module, from its splits file (`name type:...` per section, in
    order), else none."""
    names = {}
    if os.path.exists(splits_path):
        order = []
        in_secs = False
        for line in open(splits_path):
            if line.startswith('Sections:'):
                in_secs = True
                continue
            if in_secs:
                if not line.startswith('\t'):
                    break
                order.append(line.split()[0])
        live = [k for k, (off, size, exe) in enumerate(r.sections) if size]
        for nm, k in zip(order, live):
            names[nm] = k
    return names


def link(in_dol, out_dol, symdir, paths):
    rels = []
    for p in paths:
        name = os.path.basename(p)
        if name.endswith('.rel'):
            name = name[:-4]
        with open(p, 'rb') as f:
            rels.append(Rel(name, f.read()))
    # A module that imports from one not given cannot be linked: leave it out, and any that
    # depend on it.
    while True:
        have = {r.id for r in rels}
        keep = [r for r in rels if all(m == 0 or m in have for m, _ in r.imports)]
        if len(keep) == len(rels):
            break
        for r in rels:
            if r not in keep:
                missing = sorted(m for m, _ in r.imports if m and m not in have)
                print(f'note: {r.name} left out: it imports from module(s) {missing}', file=sys.stderr)
        rels = keep
    # Modules by id. Two may share one (Sonic Adventure 2 Battle's Chao modules, never linked
    # together): a module's imports from its own id are its own; an import from a shared id
    # elsewhere would be ambiguous.
    ids = {}
    for r in rels:
        ids.setdefault(r.id, []).append(r)

    def target_module(r, mod):
        if mod == r.id:
            return r
        if len(ids[mod]) > 1:
            sys.exit(f'error: {r.name} imports from module id {mod}, which '
                     f'{", ".join(m.name for m in ids[mod])} share')
        return ids[mod][0]

    # Canonical addresses and slots for every section of every module: the code first (its base
    # depends on its size), then the data, then the bss.
    text_size = 0
    for r in rels:
        for k, (off, size, exe) in enumerate(r.sections):
            if size and exe and not r.is_bss(k):
                text_size = ((text_size + 31) & ~31) + size
    if TEXT_BASE_HIGH + text_size <= TEXT_HIGH_LIMIT:
        text_base = TEXT_BASE_HIGH
    else:
        text_base = (0x80000000 - text_size) & ~0xFFFFF
    text_at = text_base
    slot = 0
    for r in rels:
        r.canon = [0] * len(r.sections)
        r.first_slot = slot
        slot += len(r.sections)
        for k, (off, size, exe) in enumerate(r.sections):
            if size and exe and not r.is_bss(k):
                text_at = (text_at + 31) & ~31
                r.canon[k] = text_at
                text_at += size
    data_at = DATA_BASE
    for r in rels:
        for k, (off, size, exe) in enumerate(r.sections):
            if size and not exe and not r.is_bss(k):
                data_at = (data_at + 31) & ~31
                r.canon[k] = data_at
                data_at += size
    bss_base = bss_at = max(0x83000000, (data_at + 0xFFFFF) & ~0xFFFFF)
    for r in rels:
        for k, (off, size, exe) in enumerate(r.sections):
            if size and r.is_bss(k):
                bss_at = (bss_at + 31) & ~31
                r.canon[k] = bss_at
                bss_at += size
    for r in rels:
        r.image = [bytearray(r.data[off:off + size]) if off and size else None
                   for off, size, _ in r.sections]

    relocs = []  # (canonical address, kind, slot, addend)
    masks = set()  # canonical addresses of code words OSLink writes differently from here
    unsupported = 0
    data_branches = 0
    for r in rels:
        for mod, entries in r.imports:
            for typ, sec, off, tsec, addend in entries:
                buf = r.image[sec]
                if buf is None:
                    continue
                exe = r.sections[sec][2]
                where = r.canon[sec] + off
                if mod == 0:
                    target = addend
                else:
                    target = target_module(r, mod).canon[tsec] + addend
                if typ == R_PPC_ADDR32:
                    struct.pack_into('>I', buf, off, target & 0xFFFFFFFF)
                    if exe and mod != 0:
                        masks.add(where & ~3)
                        unsupported += 1
                        print(f'warning: {r.name}: address word in code at {where:08X}', file=sys.stderr)
                elif typ == R_PPC_REL32:
                    struct.pack_into('>I', buf, off, (target - where) & 0xFFFFFFFF)
                    if exe:
                        masks.add(where & ~3)
                elif typ in (R_PPC_ADDR16_LO, R_PPC_ADDR16_HI, R_PPC_ADDR16_HA, R_PPC_ADDR16):
                    v = {R_PPC_ADDR16_LO: target, R_PPC_ADDR16: target,
                         R_PPC_ADDR16_HI: target >> 16,
                         R_PPC_ADDR16_HA: (target + 0x8000) >> 16}[typ] & 0xFFFF
                    struct.pack_into('>H', buf, off, v)
                    if mod != 0 and exe:
                        kind = {R_PPC_ADDR16_LO: 'LO', R_PPC_ADDR16: 'LO',
                                R_PPC_ADDR16_HI: 'HI', R_PPC_ADDR16_HA: 'HA'}[typ]
                        relocs.append((where & ~3, kind, target_module(r, mod).first_slot + tsec,
                                       addend))
                        masks.add(where & ~3)
                elif typ in (R_PPC_REL24, R_PPC_REL14):
                    into_data = False
                    if typ == R_PPC_REL24:
                        if not -0x2000000 <= target - where < 0x2000000:
                            if mod == 0 or target_module(r, mod).sections[tsec][2]:
                                sys.exit(f'error: {r.name}: branch at {where:08X} cannot reach '
                                         f'{target:08X}')
                            # A call into another module's data or bss (Sonic Adventure DX's
                            # cutscene modules call into _Main's bss): there is no code to compile
                            # there, and the canonical data is out of reach. Branch to the section's
                            # own start instead and leave the word unmasked: the chunk never
                            # matches RAM and runs in the interpreter, which branches as linked.
                            data_branches += 1
                            into_data = True
                            target = r.canon[sec]
                        w = struct.unpack_from('>I', buf, off)[0]
                        w = (w & 0xFC000003) | ((target - where) & 0x03FFFFFC)
                    else:
                        w = struct.unpack_from('>I', buf, off)[0]
                        w = (w & 0xFFFF0003) | ((target - where) & 0xFFFC)
                    struct.pack_into('>I', buf, off, w)
                    # Within its own section a branch reads the same wherever the module is.
                    if exe and not (mod == r.id and tsec == sec) and not into_data:
                        masks.add(where & ~3)
                elif typ in (R_PPC_ADDR24, R_PPC_ADDR14):
                    sys.exit(f'error: {r.name}: absolute branch relocation at {sec}:{off:X}')
                else:
                    sys.exit(f'error: {r.name}: relocation type {typ} at {sec}:{off:X}')
    if unsupported:
        print(f'warning: {unsupported} address word(s) in code are compiled as linked here',
              file=sys.stderr)
    if data_branches:
        print(f'note: {data_branches} branch(es) into data out of canonical reach: their chunks '
              'run in the interpreter', file=sys.stderr)
    # The padding after each code section, up to the next one's 32-byte boundary, belongs to the
    # section's last chunk: zeros here, whatever follows the section in RAM when the game links it.
    for r in rels:
        for k, (off, size, exe) in enumerate(r.sections):
            if exe and size:
                end = r.canon[k] + size
                for where in range((end + 3) & ~3, (end + 31) & ~31, 4):
                    masks.add(where)

    if text_base == TEXT_BASE_HIGH and text_at > TEXT_HIGH_LIMIT:
        sys.exit('error: the modules\' code does not fit below the canonical data')
    secs, bss, entry = read_dol_sections(in_dol)
    text = bytearray(text_at - text_base)
    data = bytearray(data_at - DATA_BASE)
    for r in rels:
        for k, (off, size, exe) in enumerate(r.sections):
            if r.image[k] is None or not size:
                continue
            c = r.canon[k]
            if exe:
                text[c - text_base:c - text_base + size] = r.image[k]
            else:
                data[c - DATA_BASE:c - DATA_BASE + size] = r.image[k]
    if text:
        secs.append((text_base, bytes(text), True))
    if data:
        secs.append((DATA_BASE, bytes(data), False))
    write_dol(out_dol, secs, bss, entry)

    with open(out_dol + '.rels', 'w') as f:
        f.write('# module <index> <id> <name> <version> <section count> <section table offset> '
                '<file size> <first slot>\n')
        f.write('# section <slot> <index> <canonical start> <size> <exec> <bss>\n')
        for k, r in enumerate(rels):
            f.write(f'module {k} {r.id} {r.name} {r.version} {len(r.sections)} {r.sec_off:X} '
                    f'{len(r.data):X} {r.first_slot}\n')
            for s, (off, size, exe) in enumerate(r.sections):
                if size:
                    f.write(f'section {r.first_slot + s} {s} {r.canon[s]:X} {size:X} {int(exe)} '
                            f'{int(r.is_bss(s))}\n')
        f.write(f'slots {slot}\n')
        f.write(f'code {text_base:X} {text_at:X}\n')
    with open(out_dol + '.relocs', 'w') as f:
        for where, kind, s, addend in sorted(relocs):
            f.write(f'{where:X} {kind} {s} {addend:X}\n')
    with open(out_dol + '.masks', 'w') as f:
        for where in sorted(masks):
            f.write(f'{where:X}\n')

    # Every module's code starts a function, and so do its entry points: without them a module's
    # last function runs on into the next module's code (DolRecomp starts functions at call
    # targets), and that chunk can never match RAM, where only one of the two modules is.
    funcs = set()
    for r in rels:
        for k, (off, size, exe) in enumerate(r.sections):
            if exe and size:
                funcs.add(r.canon[k])
        for sec, off in ((r.prolog_sec, r.prolog), (r.epilog_sec, r.epilog),
                         (r.unres_sec, r.unresolved)):
            if 0 < sec < len(r.sections) and r.sections[sec][2] and off < r.sections[sec][1]:
                funcs.add(r.canon[sec] + off)
    if symdir:
        for r in rels:
            sp = os.path.join(symdir, r.name + '.txt')
            if not os.path.exists(sp):
                print(f'note: no symbols for {r.name}', file=sys.stderr)
                continue
            secmap = section_names(r, os.path.join(symdir, r.name + '.splits.txt'))
            for line in open(sp):
                m = SYM_RE.match(line.strip())
                if not m or 'type:function' not in m.group(4):
                    continue
                _, sect, addr, _ = m.groups()
                k = secmap.get(sect)
                if k is None or not r.sections[k][2]:
                    continue
                funcs.add(r.canon[k] + int(addr, 16))
    with open(out_dol + '.funcs', 'w') as f:
        for a in sorted(funcs):
            f.write(f'{a:X}\n')

    print(f'{len(rels)} modules: code {text_base:08X}-{text_at:08X}, data {DATA_BASE:08X}-{data_at:08X}, '
          f'bss {bss_base:08X}-{bss_at:08X}; {len(relocs)} relocated instructions, '
          f'{len(masks)} masked words, {len(funcs)} function starts, {slot} slots')


def main():
    args = sys.argv[1:]
    symdir = None
    if '--symbols' in args:
        i = args.index('--symbols')
        symdir = args[i + 1]
        del args[i:i + 2]
    if len(args) < 3:
        sys.exit(__doc__)
    link(args[0], args[1], symdir, args[2:])


if __name__ == '__main__':
    main()
