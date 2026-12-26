#!/usr/bin/env python3
"""Compares the fast copy of each function of a recompiled module with its checked copy.

Usage: compare_copies.py MODULE.dll GENERATED_DIR [GENERATED_DIR ...] [--runs N] [--deep]

Run it after a change to locals.py or to GXRuntime's cpu_direct.h and cpu_values.h (Windows). The
generated directories are the ones the module was built from (<WorkDir>/games/<GAMEID>/fast/main, and
fast/rel). Both copies run on the same random registers and memory (compare_copies.c says how). A
function that differs in most runs is wrong; one run of many may be a random pointer that points
where the two copies cannot see the same memory. --deep runs the real callees instead of a stub.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
KINDS = ("gpr", "fpr", "ps1")


def masks(text):
    """The registers a piece of C writes back, as bits."""
    found = [0, 0, 0]
    for kind, number in re.findall(r"ctx->(gpr|fpr|ps1)\[(\d+)\] = ", text):
        found[KINDS.index(kind)] |= 1 << int(number)
    return found


def read_sites(directories, output):
    """What each fast copy writes back where it returns and at each call: only that can be compared."""
    tables = (directories[0] / "chunks" / "gxv_tables.c").read_text(encoding="utf-8")
    order = [int(a, 16) for a in re.findall(r"^void func_([0-9A-F]{8})\(", tables, re.M)]
    functions = {a: (0, [0] * 3, [0] * 3) for a in order}
    sites = {}
    for path in (p for d in directories for p in (d / "chunks").glob("*.c")):
        text = path.read_text(encoding="utf-8")
        for m in re.finditer(r"^GXV_CC u32 fast_([0-9A-F]{8})\(DOLRECOMP_CONTEXT ctx, u32 lr\) \{\n(.*?)^\}\n",
                             text, re.M | re.S):
            body, returned, tail = m[2], [0] * 3, None
            for line in body.split("\n"):
                for part in re.split(r"(?<=return lr;)", line):
                    if part.endswith("return lr;"):
                        returned = [a | b for a, b in zip(returned, masks(part))]
                if "GXV_TAIL return gxv_" in line:
                    tail = [a & b for a, b in zip(tail or [~0] * 3, masks(line))]
                call = re.search(r"gxv_(?:table\[\d+\]|call_indirect)\(ctx, 0x([0-9A-F]{8})u", line)
                if call:
                    sites[int(call[1], 16)] = masks(line[:call.start()])
            helper = not re.search(r"gxv_table|gxv_call|if \(", body) and "gpr[1]" not in body and \
                re.search(r"gxv_memory \+ r11 [-+] ", body) is not None
            functions[int(m[1], 16)] = (int(helper), returned, tail or [0] * 3)
    with open(output, "w", encoding="ascii") as f:
        f.write(f"{len(order)}\n")
        for a in order:
            helper, returned, tail = functions[a]
            f.write(f"{a:X} {helper} " + " ".join(f"{x:X}" for x in returned + tail) + "\n")
        f.write(f"{len(sites)}\n")
        for a in sorted(sites):
            f.write(f"{a:X} " + " ".join(f"{x:X}" for x in sites[a]) + "\n")
    return len(order)


def find_clang():
    found = shutil.which("clang")
    if found:
        return found
    for root in (os.environ.get("ProgramFiles", ""), os.environ.get("ProgramFiles(x86)", "")):
        for path in Path(root).glob("Microsoft Visual Studio/*/*/VC/Tools/Llvm/x64/bin/clang.exe"):
            return str(path)
    sys.exit("compare_copies.py: clang is missing (build-module.ps1 says how to install it)")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("module", type=Path)
    parser.add_argument("generated", type=Path, nargs="+")
    parser.add_argument("--runs", type=int, default=24)
    parser.add_argument("--deep", action="store_true")
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) * 3 // 4))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        program, sites = os.path.join(folder, "compare_copies.exe"), os.path.join(folder, "sites.txt")
        subprocess.run([find_clang(), "-O2", "-march=x86-64-v3", "-D_CRT_SECURE_NO_WARNINGS",
                        "-I", str(ROOT / "Externals/GXRuntime/include"),
                        "-I", str(ROOT / "Source/Core/Core/PowerPC/StaticRecomp"),
                        str(HERE / "compare_copies.c"), "-o", program], check=True)
        count = read_sites(args.generated, sites)

        def run(part):
            bounds = [str(count * part // parts), str(count * (part + 1) // parts - 1)]
            return subprocess.run([program, str(args.module.resolve()), sites, str(args.runs)] + bounds +
                                  (["deep"] if args.deep else []), capture_output=True, text=True)

        parts = args.jobs * 4
        with ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(run, range(parts)))
    rows, tested, compared, failed = [], 0, 0, 0
    for r in results:
        end = re.search(r"^tested (\d+) compared (\d+)$", r.stdout, re.M)
        if not end:
            failed += 1
            print(f"a part failed: exit code {r.returncode & 0xFFFFFFFF:08X} {r.stderr.strip()}")
            continue
        tested, compared = tested + int(end[1]), compared + int(end[2])
        rows += [(int(m[1]) / int(m[2]), m[0]) for m in re.finditer(r"^.*: (\d+) of (\d+) runs: .*$", r.stdout, re.M)]
    for share, row in sorted(rows, key=lambda r: -r[0]):
        print(row)
    print(f"{tested} functions, {compared} of them compared: {sum(s > 0.5 for s, _ in rows)} differ in most runs, "
          f"{len(rows)} in any")
    return 1 if failed or any(s > 0.5 for s, _ in rows) else 0


if __name__ == "__main__":
    sys.exit(main())
