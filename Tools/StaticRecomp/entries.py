#!/usr/bin/env python3
"""Prunes the entry points of DolRecomp's functions, so that the compiler can optimize across
guest instructions.

Usage: Tools/StaticRecomp/entries.py --generated DIR [--jobs N]

DolRecomp lets a function be entered at every guest instruction: each one is a case of the
function's entry switch and a label. A label the switch can reach is a point where every guest
register must be in memory, so nothing is kept in a host register from one guest instruction to
the next, and each function starts with an indirect jump through a table of all its instructions.

The guest only ever resumes at a few of them: a function's start, the target of a branch, the
instruction after a call or after one that returned to the chassis, the target of a jump table.
This keeps those (jump tables are found as the words of the executable that are addresses in its
code, and as what follows an unconditional branch) and drops the other labels. Entering a function
anywhere else (an exception handler returning to the instruction that faulted) still works: the
interpreter runs instructions from there, one per dispatch, up to the next entry.

Along the way, in each straight run of instructions:
- MSR[FP] is tested once, by the first floating-point instruction;
- ctx->pc is only written where something can read it: an exit, a helper that may take an
  exception, the slow path of a memory access (mem_read32_at and the like in core/cpu.h);
- ctx is declared restrict, and every callee that is given it noescape: a store to guest memory
  cannot change a guest register, so registers stay known across it.
"""
import argparse
import re
import struct
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

FUNCTION = re.compile(r"^(?:static )?void ((?:func|loop)_[0-9A-F]{8}\w*)\(CPUState\* ctx\) \{\n.*?^\}\n", re.M | re.S)
DECLARATION = re.compile(r"\bvoid ((?:func|loop)_[0-9A-F]{8}\w*)\(CPUState\* ctx\)")
CASE = re.compile(r"^    case 0x([0-9A-F]{8})u: goto label_([0-9A-F]{8});\n", re.M)
# A guest code address in C: a constant, or, in a relocatable module, its section's run-time start
# plus an offset (DolRecomp --rel-layout).
PC = r"(?:0x[0-9A-F]{8}u|\(dolrecomp_rel_base\[\d+\] \+ 0x[0-9A-F]+u\))"
SWITCH_ON_PC = r"switch \((?:ctx->pc|DOLRECOMP_REL_CANON\(ctx->pc, (\d+)u, 0x([0-9A-F]{8})u\))\) \{"
ENTRY_SWITCH = re.compile(r"(entry_dispatch:[^\n]*\n    " + SWITCH_ON_PC + r"\n)((?:    case [^\n]*\n)*)"
                          r"    default: return;\n    \}\n")
FP_CHECK = re.compile(r"^    if \(!ppc_fp_available_inline\(ctx, " + PC + r"\)\) return;\n", re.M)
PC_STORE = re.compile(r"^    ctx->pc = (" + PC + r");\n(?=(?:    ctx->downcount -= \d+;\n)?    // [0-9A-F]{8}: )", re.M)
COMMENT = re.compile(r"^    // ([0-9A-F]{8}): (\S+)", re.M)
MEMORY = re.compile(r"\bmem_(read|write)(8|16|32|64)\(ctx, ")
# Helpers that neither read ctx->pc nor leave the instruction.
PLAIN_HELPERS = re.compile(
    r"\bppc_(?:f(?:adds?|subs?|muls?|divs?|cmp)|frsp|frsp_op|ps_(?:add|sub|mul|div|madd)_op|"
    r"ps_(?:madds|muls|sum)[01])\(")
UNCONDITIONAL = {"b", "blr", "bctr", "rfi"}


def code_words(image):
    """Every aligned word of a DOL that is an aligned address in one of its text sections."""
    header = struct.unpack(">57I", image[:0xE4])
    offsets, addresses, sizes = header[0:18], header[18:36], header[36:54]
    text = [(addresses[i], addresses[i] + sizes[i]) for i in range(7) if sizes[i]]
    found = set()
    for i in range(18):
        data = image[offsets[i]:offsets[i] + (sizes[i] & ~3)]
        for word in struct.unpack(f">{len(data) // 4}I", data):
            if word & 3 == 0 and any(lo <= word < hi for lo, hi in text):
                found.add(word)
    return found


def prune_function(text, words):
    head = re.match(r"(?:static )?void (func|loop)_([0-9A-F]{8})", text)
    switch = ENTRY_SWITCH.search(text)
    keep = None  # every label (an outlined loop: its labels are its own branch targets)
    if switch:
        body = text[switch.end():]
        start = int(head[2], 16)
        labels = {int(a, 16) for a, _ in CASE.findall(switch[4])}
        keep = {start} | {int(a, 16) for a in re.findall(r"goto label_([0-9A-F]{8});", body)}
        keep |= labels & words
        previous_leaves = False
        for paragraph in body.split("\n\n"):
            comment = COMMENT.search(paragraph)
            if not comment:
                continue
            address = int(comment[1], 16)
            if previous_leaves:
                keep.add(address)
            rest = FP_CHECK.sub("", paragraph)
            previous_leaves = comment[2] in UNCONDITIONAL or "return" in rest
        keep &= labels
    elif head[1] == "func":
        return text, 0, 0

    out, fp_known = [], False
    for paragraph in text.split("\n\n"):
        label = re.search(r"^label_([0-9A-F]{8}):\n", paragraph, re.M)
        if label:
            if keep is None or int(label[1], 16) in keep or label.start() and switch is None:
                fp_known = False
            else:
                paragraph = paragraph[:label.start()] + paragraph[label.end():]
        comment = COMMENT.search(paragraph)
        if comment:
            if FP_CHECK.search(paragraph):
                if fp_known:
                    paragraph = FP_CHECK.sub("", paragraph)
                fp_known = True
            pc = PC_STORE.search(paragraph)
            if pc:
                paragraph = MEMORY.sub(lambda m: f"mem_{m[1]}{m[2]}_at(ctx, {pc[1]}, ", paragraph)
            rest = PLAIN_HELPERS.sub("", FP_CHECK.sub("", PC_STORE.sub("", paragraph)))
            if pc and not re.search(r"\breturn\b|\bgoto\b|ctx->pc\b|\bppc_|\bfunc_|\bloop_|dolrecomp_call", rest):
                paragraph = PC_STORE.sub("", paragraph)
            if re.search(r"ctx->msr\b|ppc_(?:rfi|fallback)", rest):
                fp_known = False
        out.append(paragraph)
    text = "\n\n".join(out)

    if switch:
        def entries(m):
            kept = "".join(line for line in m[4].splitlines(True)
                           if int(line[11:19], 16) in keep and int(line[11:19], 16) != start)
            pc = (f"(dolrecomp_rel_base[{m[2]}] + 0x{start - int(m[3], 16):X}u)" if m[2]
                  else f"0x{start:08X}u")
            return (f"    if (__builtin_expect(ctx->pc == {pc}, 1)) goto label_{start:08X};\n"
                    f"{m[1]}{kept}    case 0x{start:08X}u: goto label_{start:08X};\n"
                    f"    default: dolrecomp_interpret(ctx); return;\n    }}\n")
        text = ENTRY_SWITCH.sub(entries, text, count=1)
        return text, len(labels), len(keep)
    return text, 0, 0


def prune_file(args):
    source, destination, words = args
    text = Path(source).read_text(encoding="utf-8")
    counts = [0, 0]

    def one(m):
        result, before, after = prune_function(m[0], words)
        counts[0] += before
        counts[1] += after
        return result

    text = FUNCTION.sub(one, text)
    text = DECLARATION.sub(r"void \1(DOLRECOMP_CONTEXT ctx)", text)
    Path(destination).write_text(text, encoding="utf-8", newline="\n")
    return counts


HEADER = """
/* DolphinXR (entries.py): a function's guest state, which nothing else refers to while it runs. */
#define DOLRECOMP_CONTEXT GXRUNTIME_NOESCAPE CPUState* restrict
/* Entered at an instruction that is no entry point: the interpreter runs it. */
static __attribute__((noinline, cold, unused)) void dolrecomp_interpret(DOLRECOMP_CONTEXT ctx) {
    ppc_fallback_instruction(ctx, mem_read32(ctx, ctx->pc), ctx->pc);
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--generated", type=Path, required=True)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--jobs", type=int)
    args = parser.parse_args()
    out = args.out or args.generated
    header = (args.generated / "generated.h").read_text(encoding="utf-8")
    if "DOLRECOMP_CONTEXT" in header:
        print("entries.py: already done")
        return 0
    image = args.generated / "rel_image.dol"
    if not image.exists():
        image = args.generated / "main.dol"
    words = code_words(image.read_bytes())
    (out / "chunks").mkdir(parents=True, exist_ok=True)
    work = [(str(f), str(out / "chunks" / f.name), words) for f in sorted((args.generated / "chunks").glob("*.c"))]
    with ProcessPoolExecutor(args.jobs) as pool:
        counts = list(pool.map(prune_file, work))
    header = header.replace("#include DOLRECOMP_CPU_HEADER\n", "#include DOLRECOMP_CPU_HEADER\n" + HEADER, 1)
    header = DECLARATION.sub(r"void \1(DOLRECOMP_CONTEXT ctx)", header)
    header = header.replace("int dolrecomp_call_indirect(CPUState* ctx,", "int dolrecomp_call_indirect(DOLRECOMP_CONTEXT ctx,")
    (out / "generated.h").write_text(header, encoding="utf-8", newline="\n")
    before, after = (sum(c[i] for c in counts) for i in (0, 1))
    print(f"entries.py: {after} entry points kept of {before}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
