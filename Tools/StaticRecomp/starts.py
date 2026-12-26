#!/usr/bin/env python3
"""Finds the functions that no call names, for DolRecomp's --function-starts.

Usage: Tools/StaticRecomp/starts.py <main.dol> <out.txt>
       Tools/StaticRecomp/starts.py <module.rel> <out.txt> --base 0x805102E0

DolRecomp starts a function at every target of a direct call. A function only reached through a
pointer (a virtual method, a callback) stays in the one before it, where entries.py finds no entry
point for it: each call of it would begin on the interpreter.

Such a function begins after code that nothing falls out of (blr, b, bctr, rfi) and its padding,
where no branch goes over: a branch from before that point to it or past it, or back over it, means
that both sides are one function. The cases of a jump table are under the branch that checks its
index, or under the branches to its end. A start that is wrong costs time, not correctness: control
goes on in the next function by its address.

With an existing <out.txt> (rel_link.py's .funcs), --add keeps what it lists.
"""
import argparse
import bisect
import struct
import sys
from pathlib import Path

LEAVES = {0x4E800020, 0x4E800420, 0x4C000064}  # blr, bctr, rfi


def dol_sections(data):
    header = struct.unpack(">57I", data[:0xE4])
    return [(header[18 + i], data[header[i]:header[i] + header[36 + i]]) for i in range(7) if header[36 + i]]


def rel_sections(data, base):
    count, table = struct.unpack_from(">II", data, 0x0C)
    found = []
    for i in range(count):
        offset, size = struct.unpack_from(">II", data, table + 8 * i)
        if offset & 1 and size:
            found.append((base + (offset & ~3), data[offset & ~3:(offset & ~3) + size]))
    return found


def branch(address, w):
    """(target, conditional, links) of a relative branch."""
    if w >> 26 == 18:
        d = w & 0x03FFFFFC
        d -= (d & 0x02000000) << 1
    elif w >> 26 == 16:
        d = w & 0xFFFC
        d -= (d & 0x8000) << 1
    else:
        return None
    return d + (0 if w & 2 else address), w >> 26 == 16, w & 1


def starts(base, data):
    words = struct.unpack(f">{len(data) // 4}I", data[:len(data) & ~3])
    end = base + 4 * len(words)
    called, after, clear, jumps = set(), [], set(), []
    leaves = False  # whether nothing falls out of the last instruction
    for i, w in enumerate(words):
        a = base + 4 * i
        if w == 0:
            continue  # padding
        if leaves:
            after.append(a)
            if words[i - 1] == 0 or w >> 16 == 0x9421:  # after padding, or it makes a stack frame
                clear.add(a)
        b = branch(a, w)
        leaves = w in LEAVES or b is not None and not b[1] and not b[2]
        if b and base <= b[0] < end and b[0] != a:
            if b[2]:
                called.add(b[0])
            else:
                jumps.append((a, b[0]))
    # What the branches go over, as the changes of a count. A branch over a function that is known is
    # a call from the end of another one: more functions make more of these.
    known = called | clear
    while True:
        ordered, over = sorted(known), {}
        for a, target in jumps:
            low, high = min(a, target), max(a, target)
            k = bisect.bisect_right(ordered, low if target > a or target not in known else low - 1)
            if k < len(ordered) and ordered[k] <= high:
                continue
            over[low + 4] = over.get(low + 4, 0) + 1
            over[high + 4] = over.get(high + 4, 0) - 1
        points, covered, n = sorted(over), [], 0
        for p in points:
            n += over[p]
            covered.append(n)
        found = set()
        for a in after:
            k = bisect.bisect_right(points, a) - 1
            if a not in called and (k < 0 or covered[k] == 0):
                found.add(a)
        if found <= known:
            return found, called
        known |= found


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("image", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--base", type=lambda s: int(s, 0), help="where a fixed .rel file is loaded")
    parser.add_argument("--add", action="store_true", help="keep the starts that the output lists")
    args = parser.parse_args()
    data = args.image.read_bytes()
    sections = dol_sections(data) if args.base is None else rel_sections(data, args.base)
    found, calls = set(), set()
    for base, code in sections:
        new, called = starts(base, code)
        found |= new
        calls |= called
    kept = {int(line, 16) for line in args.out.read_text().split()} if args.add and args.out.exists() else set()
    args.out.write_text("".join(f"{a:X}\n" for a in sorted(found | kept)), newline="\n")
    print(f"starts.py: {len(calls)} functions are called by name, {len(found)} are not")
    return 0


if __name__ == "__main__":
    sys.exit(main())
