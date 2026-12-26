#!/usr/bin/env python3
"""Writes DolRecomp's functions again, with the guest registers in C local variables.

Usage: Tools/StaticRecomp/locals.py --generated DIR [--generated DIR ...] [--rel FILE] [--exact] [--jobs N]

DolRecomp's C reads and writes CPUState at every guest instruction. The compiler has to respect that
at each point where something else may look at the state (a call, the slow path of a memory access),
so most guest instructions cost a load and a store of the host. Here a function loads the registers
it needs, keeps them in locals, and writes back only what is left to be read:

- the instructions are decoded again from the executable (the common ones; the rest keep DolRecomp's
  C, between a full write-back and a reload);
- a register is written back where control leaves the function, if it was changed and if some code
  can still read it. "Can still read it" is a liveness analysis of the whole program: what each
  function reads before it writes, through its calls, and what the callers of each function read
  after it returns. In practice the arguments and the saved registers stay, CR0 and the scratch
  registers go;
- the condition register is 32 booleans, so a compare and its branch become one compare;
- a function can be entered where the chassis resumes: its start, after a call, at the head of a
  loop, where a jump table goes, and after code nothing falls out of. Elsewhere the interpreter runs
  instructions up to the next of these;
- most functions get a second, *fast* copy, entered at their start only. It accesses the guest's
  memory in one host instruction, like Dolphin's fastmem, without a check. Every call goes through a
  table that Dolphin fills: with the fast copy, with the checked one (when the fast one faults too
  often: hardware registers), or with a way out (the guest's code there is not the disc's any more).
  See GXRuntime's core/cpu_direct.h. compare-copies/ checks that both copies do the same.

With --exact there is one copy, which leaves out the shortcuts STATICRECOMP_LOCKSTEP would report.

The input is entries.py's output (its entry points and call syntax); every tree of the module is
given at once, because the analysis needs all of the code.
"""
import argparse
import bisect
import copy
import functools
import re
import struct
import sys
import time
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

M32 = 0xFFFFFFFF
# Bits of a register set.
F, P, CR, CA, LR, CTR = 32, 64, 96, 128, 129, 130
ALL = (1 << 131) - 1
CR_ALL = 0xFFFFFFFF << CR
CR_SAVED = 0xFFF << (CR + 8)  # cr2 to cr4, which functions keep
SC = 0x44000002  # the system call instruction
PLAIN, COND, JUMP, RET, CALL, ICALL, IJUMP, TAIL, OPAQUE, STOP, INTERPRET = range(11)


def g(n):
    return 1 << n


def fbit(n):
    return 1 << (F + n)


def pbit(n):
    return 1 << (P + n)


def crb(n):
    return 1 << (CR + n)


class Op:
    """A decoded instruction. code: C text ('@' is the instruction's address)."""
    __slots__ = ("kind", "use", "defs", "code", "fp", "single", "copies", "bo", "bi", "target", "link", "word", "stop")

    def __init__(self, kind, use=0, defs=0, code="", fp=False, single=0, copies=()):
        self.kind, self.use, self.defs, self.code, self.fp = kind, use, defs, code, fp
        self.single = single  # float registers (f/p bits) left holding a single
        self.copies = copies  # (destination bit, source bits): single if the sources are
        self.bo = self.bi = self.word = 0
        self.target = None
        self.link = False
        self.stop = ""  # C: whether the guest leaves the function after it


def rotl_mask(mb, me):
    a, b = M32 >> mb, (M32 << (31 - me)) & M32
    return a & b if mb <= me else (a | b) & M32


def cr0(reg):
    return (f" c0 = (s32){reg} < 0; c1 = (s32){reg} > 0; c2 = {reg} == 0; c3 = GXV_SO;",
            crb(0) | crb(1) | crb(2) | crb(3))


def with_rc(w, d, use, defs, code):
    if w & 1:
        text, bits = cr0(f"r{d}")
        return Op(PLAIN, use, defs | bits, "{ " + code + text + " }")
    return Op(PLAIN, use, defs, "{ " + code + " }")


LOADS = {32: ("mem_read32_at(ctx, @, ea)", 0), 33: ("mem_read32_at(ctx, @, ea)", 1),
         34: ("mem_read8_at(ctx, @, ea)", 0), 35: ("mem_read8_at(ctx, @, ea)", 1),
         40: ("mem_read16_at(ctx, @, ea)", 0), 41: ("mem_read16_at(ctx, @, ea)", 1),
         42: ("(u32)(s32)(s16)mem_read16_at(ctx, @, ea)", 0), 43: ("(u32)(s32)(s16)mem_read16_at(ctx, @, ea)", 1)}
STORES = {36: ("mem_write32_at(ctx, @, ea, %s)", 0), 37: ("mem_write32_at(ctx, @, ea, %s)", 1),
          38: ("mem_write8_at(ctx, @, ea, (u8)%s)", 0), 39: ("mem_write8_at(ctx, @, ea, (u8)%s)", 1),
          44: ("mem_write16_at(ctx, @, ea, (u16)%s)", 0), 45: ("mem_write16_at(ctx, @, ea, (u16)%s)", 1)}
X_LOADS = {23: LOADS[32], 55: LOADS[33], 87: LOADS[34], 119: LOADS[35], 279: LOADS[40], 311: LOADS[41],
           343: LOADS[42], 375: LOADS[43], 534: ("bswap32(mem_read32_at(ctx, @, ea))", 0),
           790: ("bswap16(mem_read16_at(ctx, @, ea))", 0)}
X_STORES = {151: STORES[36], 183: STORES[37], 215: STORES[38], 247: STORES[39], 407: STORES[44],
            439: STORES[45], 662: ("mem_write32_at(ctx, @, ea, bswap32(%s))", 0),
            918: ("mem_write16_at(ctx, @, ea, bswap16((u16)%s))", 0)}


def memory_op(w, load, store, fp_kind, indexed, update):
    d, a, b = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31
    use = g(a) if a else 0
    if indexed:
        use |= g(b)
        ea = f"r{a} + r{b}" if a else f"r{b}"
    else:
        disp = w & 0xFFFF
        disp = (disp - 0x10000 if disp & 0x8000 else disp) & M32
        ea = f"r{a} + 0x{disp:X}u" if a else f"0x{disp:X}u"
    defs, single, tail = 0, 0, ""
    if update:
        if a == 0:
            return None
        defs |= g(a)
        tail = f" r{a} = ea;"
    if load:
        defs |= g(d)
        code = f"r{d} = {load};"
    elif store:
        use |= g(d)
        code = store % f"r{d}" + ";"
    elif fp_kind == "lfs":
        defs |= fbit(d) | pbit(d)
        single = fbit(d) | pbit(d)
        code = f"f{d} = p{d} = gxv_from_f32(mem_read32_at(ctx, @, ea));"
    elif fp_kind == "lfd":
        defs |= fbit(d)
        code = f"f{d} = f64_value(mem_read64_at(ctx, @, ea));"
    elif fp_kind == "stfs":
        use |= fbit(d)
        code = f"mem_write32_at(ctx, @, ea, gxv_to_f32(f{d}));"
    elif fp_kind == "stfd":
        use |= fbit(d)
        code = f"mem_write64_at(ctx, @, ea, f64_bits(f{d}));"
    else:
        use |= fbit(d)
        code = f"mem_write32_at(ctx, @, ea, (u32)f64_bits(f{d}));"
    return Op(PLAIN, use, defs, "{ const u32 ea = " + ea + "; " + code + tail + " }", bool(fp_kind), single)


def psq_op(w, store, indexed, update):
    d, a, b = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31
    use = g(a) if a else 0
    if indexed:
        use |= g(b)
        ea, one, i = (f"r{a} + r{b}" if a else f"r{b}"), w >> 10 & 1, w >> 7 & 7
    else:
        disp = w & 0xFFF
        disp = (disp - 0x1000 if disp & 0x800 else disp) & M32
        ea, one, i = (f"r{a} + 0x{disp:X}u" if a else f"0x{disp:X}u"), w >> 15 & 1, w >> 12 & 7
    if update and a == 0:
        return None
    tail = f" r{a} = ea;" if update else ""
    x = "true" if indexed else "false"
    if store:
        use |= fbit(d) | pbit(d)
        second = "" if one else f" mem_write32_at(ctx, @, ea + 4u, gxv_to_f32_ftz(p{d}));"
        code = (f"if (GXV_PSQ_STORE_FLOAT(ctx, {i})) {{ mem_write32_at(ctx, @, ea, gxv_to_f32_ftz(f{d}));{second} }} "
                f"else {{ ctx->fpr[{d}] = f{d}; ctx->ps1[{d}] = p{d}; "
                f"ppc_psq_store(ctx, {d}, ea, {'true' if one else 'false'}, {i}, {x}, @); }}")
        return Op(PLAIN, use, g(a) if update else 0, "{ const u32 ea = " + ea + "; " + code + tail + " }", True)
    second = "1.0" if one else "gxv_from_f32(mem_read32_at(ctx, @, ea + 4u))"
    code = (f"if (GXV_PSQ_LOAD_FLOAT(ctx, {i})) {{ f{d} = gxv_from_f32(mem_read32_at(ctx, @, ea)); p{d} = {second}; }} "
            f"else {{ ppc_psq_load(ctx, {d}, ea, {'true' if one else 'false'}, {i}, {x}, @); "
            f"f{d} = ctx->fpr[{d}]; p{d} = ctx->ps1[{d}]; }}")
    bits = fbit(d) | pbit(d)
    return Op(PLAIN, use, bits | (g(a) if update else 0), "{ const u32 ea = " + ea + "; " + code + tail + " }",
              True, bits)


def compare_fields(field, lt, gt, eq, so):
    n = 4 * field
    return (f"c{n} = {lt}; c{n + 1} = {gt}; c{n + 2} = {eq}; c{n + 3} = {so};", 0xF << (CR + n))


def fcmp(w, x, bit, ordered):
    a, b, field = w >> 16 & 31, w >> 11 & 31, w >> 23 & 7
    text, bits = compare_fields(field, "a < b", "a > b", "a == b", "__builtin_isunordered(a, b)")
    code = (f"{{ const f64 a = {x}{a}, b = {x}{b}; {text} if (GXV_UNLIKELY(c{4 * field + 3})) "
            f"ppc_fcmp(ctx, {field}, a, b, {ordered}); }}")
    return Op(PLAIN, (1 << (bit + a)) | (1 << (bit + b)), bits, code, True)


def both(d):
    return fbit(d) | pbit(d)


def decode(w):
    """The Op of an instruction word, or None for one that keeps DolRecomp's C."""
    op = w >> 26
    d, a, b, c = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31, w >> 6 & 31
    imm = w & 0xFFFF
    simm = (imm - 0x10000 if imm & 0x8000 else imm)
    s = simm & M32
    ra = f"r{a}"
    if op == 14:
        return Op(PLAIN, g(a) if a else 0, g(d), f"r{d} = {ra} + 0x{s:X}u;" if a else f"r{d} = 0x{s:X}u;")
    if op == 15:
        v = (imm << 16) & M32
        return Op(PLAIN, g(a) if a else 0, g(d), f"r{d} = {ra} + 0x{v:X}u;" if a else f"r{d} = 0x{v:X}u;")
    if op in LOADS:
        return memory_op(w, LOADS[op][0], None, None, False, LOADS[op][1])
    if op in STORES:
        return memory_op(w, None, STORES[op][0], None, False, STORES[op][1])
    if op in (48, 49, 50, 51, 52, 53, 54, 55):
        return memory_op(w, None, None, {48: "lfs", 50: "lfd", 52: "stfs", 54: "stfd"}[op & ~1], False, op & 1)
    if op in (56, 57, 60, 61):
        return psq_op(w, op >= 60, False, op & 1)
    if op == 46 or op == 47:
        count = 32 - d
        disp = s
        regs = sum(g(r) for r in range(d, 32))
        base = (f"{ra} + 0x{disp:X}u" if a else f"0x{disp:X}u")
        if op == 46:
            if a >= d:
                return None
            fast = " ".join(f"r{r} = read_be32(p + {4 * (r - d)});" for r in range(d, 32))
            slow = " ".join(f"r{r} = v[{r - d}];" for r in range(d, 32))
            return Op(PLAIN, g(a) if a else 0, regs,
                      f"{{ const u32 ea = {base}; const u8* const p = gxv_block_read(ctx, ea, {4 * count}u); "
                      f"if (GXV_LIKELY(p != NULL)) {{ {fast} }} else {{ u32 v[{count}]; "
                      f"gx_lmw_slow(ctx, @, ea, v, {count}u); {slow} }} }}")
        fast = " ".join(f"write_be32(p + {4 * (r - d)}, r{r});" for r in range(d, 32))
        slow = ", ".join(f"r{r}" for r in range(d, 32))
        return Op(PLAIN, (g(a) if a else 0) | regs, 0,
                  f"{{ const u32 ea = {base}; u8* const p = gxv_block_write(ctx, ea, {4 * count}u); "
                  f"if (GXV_LIKELY(p != NULL)) {{ {fast} }} else {{ const u32 v[{count}] = {{{slow}}}; "
                  f"gx_stmw_slow(ctx, @, ea, v, {count}u); }} }}")
    if op == 10 or op == 11:
        kind = "u32" if op == 10 else "s32"
        value = f"0x{imm:X}u" if op == 10 else f"({simm})"
        text, bits = compare_fields(w >> 23 & 7, f"({kind}){ra} < {value}", f"({kind}){ra} > {value}",
                                    f"({kind}){ra} == {value}", "GXV_SO")
        return Op(PLAIN, g(a), bits, text)
    if op == 7:
        return Op(PLAIN, g(a), g(d), f"r{d} = {ra} * 0x{s:X}u;")
    if op == 8:
        return Op(PLAIN, g(a), g(d) | 1 << CA, f"{{ const u32 a = {ra}; r{d} = 0x{s:X}u - a; ca = 0x{s:X}u >= a; }}")
    if op == 12 or op == 13:
        text, bits = cr0(f"r{d}") if op == 13 else ("", 0)
        return Op(PLAIN, g(a), g(d) | 1 << CA | bits,
                  f"{{ const u32 a = {ra}; r{d} = a + 0x{s:X}u; ca = r{d} < a;{text} }}")
    if op in (24, 25, 26, 27):
        v = imm << (16 if op & 1 else 0)
        if w == 0x60000000:
            return Op(PLAIN, 0, 0, "")
        return Op(PLAIN, g(d), g(a), f"{ra} = r{d} {'|' if op < 26 else '^'} 0x{v:X}u;")
    if op in (28, 29):
        text, bits = cr0(ra)
        return Op(PLAIN, g(d), g(a) | bits, f"{{ {ra} = r{d} & 0x{imm << (16 if op & 1 else 0):X}u;{text} }}")
    if op in (20, 21, 23):
        mask = rotl_mask(c, w >> 1 & 31)
        if op == 23:
            return with_rc(w, a, g(d) | g(b), g(a), f"{ra} = dolrecomp_rotl32(r{d}, r{b}) & 0x{mask:X}u;")
        rot = f"dolrecomp_rotl32(r{d}, {b}u)" if b else f"r{d}"
        if op == 21:
            return with_rc(w, a, g(d), g(a), f"{ra} = {rot} & 0x{mask:X}u;")
        return with_rc(w, a, g(d) | g(a), g(a), f"{ra} = ({ra} & 0x{~mask & M32:X}u) | ({rot} & 0x{mask:X}u);")
    if op == 19:
        return decode19(w)
    if op == 31:
        return decode31(w)
    if op == 4:
        return decode4(w)
    if op == 59 or op == 63:
        return decode_float(w, op)
    return None


def decode19(w):
    x = w >> 1 & 0x3FF
    d, a, b = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31
    ops = {257: "c{a} & c{b}", 449: "c{a} | c{b}", 193: "c{a} ^ c{b}", 225: "!(c{a} & c{b})", 33: "!(c{a} | c{b})",
           289: "!(c{a} ^ c{b})", 129: "c{a} & !c{b}", 417: "c{a} | !c{b}"}
    if x in ops:
        if a == b and x in (193, 289):
            return Op(PLAIN, 0, crb(d), f"c{d} = {'false' if x == 193 else 'true'};")
        return Op(PLAIN, crb(a) | crb(b), crb(d), f"c{d} = {ops[x].format(a=a, b=b)};")
    if x == 0:
        to, of = d & 0x1C, a & 0x1C
        if to == of:
            return Op(PLAIN, 0, 0, "")
        return Op(PLAIN, 0xF << (CR + of), 0xF << (CR + to), " ".join(f"c{to + i} = c{of + i};" for i in range(4)))
    if x == 150:
        return Op(PLAIN, 0, 0, "ppc_memory_fence();")
    return None


def decode31(w):
    x = w >> 1 & 0x3FF
    d, a, b = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31
    if x in X_LOADS:
        return memory_op(w, X_LOADS[x][0], None, None, True, X_LOADS[x][1])
    if x in X_STORES:
        return memory_op(w, None, X_STORES[x][0], None, True, X_STORES[x][1])
    fp = {535: ("lfs", 0), 567: ("lfs", 1), 599: ("lfd", 0), 631: ("lfd", 1), 663: ("stfs", 0), 695: ("stfs", 1),
          727: ("stfd", 0), 759: ("stfd", 1), 983: ("stfiw", 0)}.get(x)
    if fp:
        return memory_op(w, None, None, fp[0], True, fp[1])
    if x == 0 or x == 32:
        kind = "s32" if x == 0 else "u32"
        text, bits = compare_fields(w >> 23 & 7, f"({kind})r{a} < ({kind})r{b}", f"({kind})r{a} > ({kind})r{b}",
                                    f"r{a} == r{b}", "GXV_SO")
        return Op(PLAIN, g(a) | g(b), bits, text)
    # rA = rS op rB
    logic = {28: "r{s} & r{b}", 60: "r{s} & ~r{b}", 124: "~(r{s} | r{b})", 284: "~(r{s} ^ r{b})", 316: "r{s} ^ r{b}",
             412: "r{s} | ~r{b}", 444: "r{s} | r{b}", 476: "~(r{s} & r{b})",
             24: "(r{b} & 32u) ? 0u : r{s} << (r{b} & 31u)", 536: "(r{b} & 32u) ? 0u : r{s} >> (r{b} & 31u)"}
    if x in logic:
        if x == 444 and d == b:
            return with_rc(w, a, g(d), g(a), f"r{a} = r{d};")
        return with_rc(w, a, g(d) | g(b), g(a), f"r{a} = {logic[x].format(s=d, b=b)};")
    unary = {26: "dolrecomp_cntlz32(r{s})", 954: "(u32)(s32)(s8)r{s}", 922: "(u32)(s32)(s16)r{s}"}
    if x in unary:
        return with_rc(w, a, g(d), g(a), f"r{a} = {unary[x].format(s=d)};")
    if x == 824:
        carry = f"(s32)v < 0 && (v << {32 - b}) != 0u" if b else "false"
        return with_rc(w, a, g(d), g(a) | 1 << CA, f"const u32 v = r{d}; r{a} = (u32)((s32)v >> {b}); ca = {carry};")
    if x == 792:
        return with_rc(w, a, g(d) | g(b), g(a) | 1 << CA,
                       f"const u32 v = r{d}, n = r{b} & 63u; if (n > 31u) {{ r{a} = (u32)((s32)v >> 31); ca = (s32)v < 0; }} "
                       f"else {{ r{a} = (u32)((s32)v >> n); ca = (s32)v < 0 && n != 0u && (v << (32u - n)) != 0u; }}")
    # rD = rA op rB, without the overflow forms
    arithmetic = {266: "r{a} + r{b}", 40: "r{b} - r{a}", 235: "r{a} * r{b}",
                  75: "(u32)(((s64)(s32)r{a} * (s64)(s32)r{b}) >> 32)", 11: "(u32)(((u64)r{a} * r{b}) >> 32)",
                  459: "r{b} == 0u ? 0u : r{a} / r{b}",
                  491: "(r{b} == 0u || (r{a} == 0x80000000u && r{b} == 0xFFFFFFFFu)) ? "
                       "((s32)r{a} < 0 ? 0xFFFFFFFFu : 0u) : (u32)((s32)r{a} / (s32)r{b})"}
    if x in arithmetic:
        return with_rc(w, d, g(a) | g(b), g(d), f"r{d} = {arithmetic[x].format(a=a, b=b)};")
    if x == 104:
        return with_rc(w, d, g(a), g(d), f"r{d} = 0u - r{a};")
    carry = 1 << CA
    if x == 10:
        return with_rc(w, d, g(a) | g(b), g(d) | carry, f"const u32 a = r{a}, t = a + r{b}; r{d} = t; ca = t < a;")
    if x == 8:
        return with_rc(w, d, g(a) | g(b), g(d) | carry,
                       f"const u32 a = r{a}, b = r{b}; r{d} = b - a; ca = b >= a;")
    wide = {138: ("r{a}", "r{b}"), 136: ("~r{a}", "r{b}"), 202: ("r{a}", "0u"), 200: ("~r{a}", "0u"),
            234: ("r{a}", "0xFFFFFFFFu"), 232: ("~r{a}", "0xFFFFFFFFu")}
    if x in wide:
        p, q = (t.format(a=a, b=b) for t in wide[x])
        use = g(a) | carry | (g(b) if x in (138, 136) else 0)
        return with_rc(w, d, use, g(d) | carry,
                       f"const u64 t = (u64)(u32)({p}) + (u32)({q}) + ca; r{d} = (u32)t; ca = (t >> 32) != 0u;")
    if x == 19:
        # Reads what the function itself set; the other bits come from ctx (see Function.mfcr).
        return Op(PLAIN, CR_SAVED, g(d), f"r{d} = GXV_MFCR;")
    if x == 144:
        use, defs, text = g(d), 0, []
        for field in range(8):
            if w >> 12 & 0x80 >> field:
                for i in range(4 * field, 4 * field + 4):
                    defs |= crb(i)
                    text.append(f"c{i} = (r{d} >> {31 - i}) & 1u;")
        return Op(PLAIN, use, defs, " ".join(text))
    if x == 339 or x == 467:
        spr = (w >> 16 & 31) | (w >> 6 & 0x3E0)
        name = {8: ("lr", 1 << LR), 9: ("ctr", 1 << CTR)}.get(spr)
        if not name:
            return None
        if x == 339:
            return Op(PLAIN, name[1], g(d), f"r{d} = {name[0]};")
        return Op(PLAIN, g(d), name[1], f"{name[0]} = r{d};")
    if x in (278, 246):
        return Op(PLAIN, 0, 0, "")
    if x in (598, 854):
        return Op(PLAIN, 0, 0, "ppc_memory_fence();")
    return None


def decode4(w):
    x10, x5, x6 = w >> 1 & 0x3FF, w >> 1 & 31, w >> 1 & 63
    d, a, b, c = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31, w >> 6 & 31
    if x6 in (6, 7, 38, 39):
        return psq_op(w, x6 & 1, True, x6 & 32)
    if x10 in (0, 32, 64, 96):
        return fcmp(w, "p" if x10 & 64 else "f", P if x10 & 64 else F, "true" if x10 & 32 else "false")
    if w & 1:
        return None
    unary = {40: "gxv_neg", 72: "", 136: "gxv_nabs", 264: "gxv_abs"}
    if x10 in unary:
        n = unary[x10]
        return Op(PLAIN, both(b), both(d), f"f{d} = {n}(f{b}); p{d} = {n}(p{b});", True, 0,
                  ((fbit(d), fbit(b)), (pbit(d), pbit(b))))
    merge = {528: ("f", "f"), 560: ("f", "p"), 592: ("p", "f"), 624: ("p", "p")}
    if x10 in merge:
        i, j = merge[x10]
        si, sj = (fbit(a) if i == "f" else pbit(a)), (fbit(b) if j == "f" else pbit(b))
        return Op(PLAIN, si | sj, both(d), f"{{ const f64 x = {i}{a}, y = {j}{b}; f{d} = x; p{d} = y; }}", True, 0,
                  ((fbit(d), si), (pbit(d), sj)))

    def pair(use, x, y):
        return Op(PLAIN, use, both(d), f"{{ const f64 x = {x}, y = {y}; f{d} = x; p{d} = y; }}", True, both(d))
    if x5 in (18, 20, 21):
        n = {18: "gxv_divs", 20: "gxv_subs", 21: "gxv_adds"}[x5]
        return pair(both(a) | both(b), f"{n}(ctx, f{a}, f{b})", f"{n}(ctx, p{a}, p{b})")
    if x5 == 25:
        return pair(both(a) | both(c), f"gxv_muls(ctx, f{a}, C25(f{c}))", f"gxv_muls(ctx, p{a}, C25(p{c}))")
    if x5 in (12, 13):
        k = f"C25({'p' if x5 == 13 else 'f'}{c})"
        return pair(both(a) | (pbit(c) if x5 == 13 else fbit(c)), f"gxv_muls(ctx, f{a}, {k})", f"gxv_muls(ctx, p{a}, {k})")
    if x5 in (14, 15):
        k = f"C25({'p' if x5 == 15 else 'f'}{c})"
        return pair(both(a) | both(b) | (pbit(c) if x5 == 15 else fbit(c)),
                    f"gxv_madds(ctx, f{a}, {k}, f{b}, false, false)", f"gxv_madds(ctx, p{a}, {k}, p{b}, false, false)")
    if x5 in (28, 29, 30, 31):
        flags = {28: "true, false", 29: "false, false", 30: "true, true", 31: "false, true"}[x5]
        return pair(both(a) | both(b) | both(c), f"gxv_madds(ctx, f{a}, C25(f{c}), f{b}, {flags})",
                    f"gxv_madds(ctx, p{a}, C25(p{c}), p{b}, {flags})")
    if x5 == 10:
        return pair(fbit(a) | pbit(b) | pbit(c), f"gxv_adds(ctx, f{a}, p{b})", f"ROUND(p{c})")
    if x5 == 11:
        return pair(fbit(a) | pbit(b) | fbit(c), f"ROUND(f{c})", f"gxv_adds(ctx, f{a}, p{b})")
    return None


def decode_float(w, op):
    x10, x5 = w >> 1 & 0x3FF, w >> 1 & 31
    d, a, b, c = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31, w >> 6 & 31
    if op == 63 and x10 in (0, 32):
        return fcmp(w, "f", F, "true" if x10 == 32 else "false")
    if w & 1:
        return None
    if op == 63 and x10 in (40, 72, 136, 264):
        n = {40: "gxv_neg", 72: "", 136: "gxv_nabs", 264: "gxv_abs"}[x10]
        return Op(PLAIN, fbit(b), fbit(d), f"f{d} = {n}(f{b});", True, 0, ((fbit(d), fbit(b)),))
    if op == 63 and x10 == 12:
        return Op(PLAIN, fbit(b), both(d), f"f{d} = p{d} = gxv_frsp(ctx, f{b});", True, both(d))
    if op == 63 and x10 == 15:
        return Op(PLAIN, fbit(b), fbit(d), f"f{d} = gxv_fctiwz(ctx, f{b});", True)
    if op == 63 and x10 == 14:
        return Op(PLAIN, fbit(b), fbit(d), f"f{d} = gx_fctiw_slow(ctx, f{b}, false);", True)
    if op == 59:
        def single(use, x):
            return Op(PLAIN, use, both(d), f"f{d} = p{d} = {x};", True, both(d))
        if x5 in (18, 20, 21):
            return single(fbit(a) | fbit(b), f"{ {18: 'gxv_divs', 20: 'gxv_subs', 21: 'gxv_adds'}[x5]}(ctx, f{a}, f{b})")
        if x5 == 25:
            return single(fbit(a) | fbit(c), f"gxv_muls(ctx, f{a}, C25(f{c}))")
        if x5 in (28, 29, 30, 31):
            flags = {28: "true, false", 29: "false, false", 30: "true, true", 31: "false, true"}[x5]
            return single(fbit(a) | fbit(b) | fbit(c), f"gxv_madds(ctx, f{a}, C25(f{c}), f{b}, {flags})")
        if x5 == 24:
            return single(fbit(b), f"gx_fres_value(ctx, f{b})")
        return None

    def double(use, x):
        return Op(PLAIN, use, fbit(d), f"f{d} = {x};", True)
    if x5 in (18, 20, 21):
        return double(fbit(a) | fbit(b), f"{ {18: 'gxv_div', 20: 'gxv_sub', 21: 'gxv_add'}[x5]}(ctx, f{a}, f{b})")
    if x5 == 25:
        return double(fbit(a) | fbit(c), f"gxv_mul(ctx, f{a}, f{c})")
    if x5 in (28, 29, 30, 31):
        flags = {28: "true, false", 29: "false, false", 30: "true, true", 31: "false, true"}[x5]
        return double(fbit(a) | fbit(b) | fbit(c), f"gxv_madd(ctx, f{a}, f{c}, f{b}, {flags})")
    if x5 == 23:
        return Op(PLAIN, fbit(a) | fbit(b) | fbit(c), fbit(d), f"f{d} = f{a} >= -0.0 ? f{c} : f{b};", True, 0,
                  ((fbit(d), fbit(b) | fbit(c)),))
    if x5 == 26:
        return double(fbit(b), f"gx_frsqrte_value(ctx, f{b})")
    return None


DECODED = {}


def decode_cached(w):
    if w not in DECODED:
        DECODED[w] = decode(w)
        if DECODED[w]:
            DECODED[w].word = w
    return DECODED[w]


# --- Reading entries.py's output ------------------------------------------------------------------

FUNCTION = re.compile(r"^(?:static )?void (func|loop)_([0-9A-F]{8})\w*\(DOLRECOMP_CONTEXT ctx\) \{\n(.*?)^\}\n", re.M | re.S)
CASE = re.compile(r"^    case 0x([0-9A-F]{8})u: goto label_\1;\n", re.M)
COMMENT = re.compile(r"^    // ([0-9A-F]{8}): (\S+)([^\n]*)\n", re.M)
CHARGE = re.compile(r"^    ctx->downcount -= (\d+);\n", re.M)
BUDGET = "-(s64)DOLRECOMP_C_LOOP_CYCLE_BUDGET"


class Image:
    """The words of a DOL's text sections."""

    def __init__(self, path):
        data = path.read_bytes()
        header = struct.unpack(">57I", data[:0xE4])
        self.sections = [(header[18 + i], header[36 + i], data[header[i]:header[i] + header[36 + i]])
                         for i in range(18) if header[36 + i]]

    def word(self, address):
        for start, size, data in self.sections:
            if start <= address < start + size:
                return struct.unpack_from(">I", data, address - start)[0]
        return None


@functools.lru_cache(maxsize=None)
def image_at(path):
    return Image(Path(path))


class Function:
    """A guest function: its instructions, then the analyses, then its C."""
    exact = False

    def __init__(self, start, body, loops, image, words):
        self.start = start
        texts, charges = {}, {}
        for text in loops + [body]:
            for paragraph in text.split("\n\n"):
                comment = COMMENT.search(paragraph)
                if not comment:
                    continue
                address = int(comment[1], 16)
                charge = CHARGE.search(paragraph)
                if charge:
                    charges[address] = int(charge[1])
                if "loop_" not in paragraph:
                    texts[address] = (comment[2], paragraph[comment.end():])
        self.end = max(texts) + 4
        self.charges = charges
        self.kept = {int(a, 16) for a in CASE.findall(body)}
        self.pointed = set(words[bisect.bisect_left(words, start):bisect.bisect_left(words, self.end)])
        self.ops = {}
        self.texts = texts
        for address in range(start, self.end, 4):
            word = image.word(address)
            name = texts.get(address, ("", ""))[0]
            if word is None or name == ".long":
                self.ops[address] = Op(INTERPRET)
                continue
            self.ops[address] = self.instruction(address, word)
        self.shape()

    def instruction(self, address, w):
        op = w >> 26
        if op == 16 or op == 18:
            r = Op(COND if op == 16 else JUMP)
            if op == 16:
                disp = w & 0xFFFC
                disp = disp - 0x10000 if disp & 0x8000 else disp
                r.bo, r.bi = w >> 21 & 31, w >> 16 & 31
            else:
                disp = w & 0x3FFFFFC
                disp = disp - 0x4000000 if disp & 0x2000000 else disp
                r.bo = 20
            r.target = (disp if w & 2 else address + disp) & M32
            r.link = bool(w & 1)
            if r.link:
                if op == 16:
                    return Op(INTERPRET)
                r.kind = CALL
                r.defs = 1 << LR
            elif r.bo & 20 == 20:
                r.kind = JUMP
            self.condition(r)
            return r
        if op == 19 and w >> 1 & 0x3FF in (16, 528):
            to_ctr = w >> 1 & 0x3FF == 528
            r = Op((ICALL if to_ctr or not self.exact else INTERPRET) if w & 1 else (IJUMP if to_ctr else RET))
            r.bo, r.bi, r.link = w >> 21 & 31, w >> 16 & 31, bool(w & 1)
            if r.kind == INTERPRET or r.kind in (ICALL, IJUMP) and r.bo & 20 != 20:
                return Op(INTERPRET)
            r.use = 1 << (CTR if to_ctr else LR)
            if r.link:
                r.defs = 1 << LR
            self.condition(r)
            return r
        r = decode_cached(w)
        if r is not None:
            return r
        text = self.texts.get(address)
        if not text or "goto" in text[1] or "label_" in text[1]:
            return Op(INTERPRET)
        body = text[1]
        simple = (None if self.exact else self.system(w)) or self.simple(address, w, " ".join(body.split()))
        if simple:
            simple.word = w
            if "ctx->msr =" in simple.code and not self.exact:
                simple.stop = "GXV_PENDING(ctx)"
            return simple
        # An unconditional return at the outer level: the host goes on from the next instruction, or,
        # after an rfi, anywhere.
        ends = re.search(r"^    return;\s*(?:\}\s*)?\Z", body.rstrip() + "\n", re.M) is not None
        r = Op(STOP if ends else OPAQUE, ALL, 0 if ends else ALL, body.rstrip("\n"))
        r.word = w
        fields = {w >> 21 & 31, w >> 16 & 31, w >> 11 & 31}
        if not self.exact and op == 31 and w >> 1 & 0x3FF in (339, 467, 595, 210):  # special registers
            r.use = sum(g(n) for n in fields)
        return r

    def inside(self, address):
        return self.start <= address < self.end

    @staticmethod
    def system(w):
        """The cache instructions and the system call: the host does them, and the function goes on."""
        if w == SC:
            return Op(PLAIN, 0, g(9) | g(10))
        operation = {54: "DCBST", 86: "DCBF", 470: "DCBI", 982: "ICBI"}.get(w >> 1 & 0x3FF)
        if w >> 26 != 31 or not operation:
            return None
        a, b = w >> 16 & 31, w >> 11 & 31
        r = Op(PLAIN, g(b) | (g(a) if a else 0))
        r.stop = f"gxv_cache(ctx, {f'r{a} + r{b}' if a else f'r{b}'}, PPC_CACHE_{operation}, @)"
        return r

    @staticmethod
    def simple(address, w, text):
        """The Op of a system instruction that only moves a register, from DolRecomp's C, or None."""
        if re.fullmatch(r"ctx->(?:msr|srr[01]|gqr\[\d\]) = ctx->gpr\[(\d+)\];", text) or \
                re.fullmatch(r"ctx->gpr\[(\d+)\] = ctx->(?:msr|srr[01]|hid2|gqr\[\d\]);", text):
            n = int(re.search(r"gpr\[(\d+)\]", text)[1])
            write = text.startswith("ctx->gpr")
            return Op(PLAIN, 0 if write else g(n), g(n) if write else 0, re.sub(r"ctx->gpr\[(\d+)\]", r"r\1", text))
        m = re.fullmatch(r"ctx->gpr\[(\d+)\] = ctx->xer;", text)
        if m:
            return Op(PLAIN, 1 << CA, g(int(m[1])), f"r{m[1]} = (ctx->xer & 0xDFFFFFFFu) | ((u32)ca << 29);")
        m = re.fullmatch(r"ctx->xer = ctx->gpr\[(\d+)\];", text)
        if m:
            return Op(PLAIN, g(int(m[1])), 1 << CA, f"ctx->xer = r{m[1]}; ca = (r{m[1]} >> 29) & 1u;")
        m = re.fullmatch(r"ctx->gpr\[(\d+)\] = ppc_mftb\(ctx, (26[89])u, 0x[0-9A-F]{8}u\); if \(ctx->exception\) return;", text)
        if m:  # the time base's registers raise no exception
            return Op(PLAIN, 0, g(int(m[1])), f"r{m[1]} = ppc_mftb(ctx, {m[2]}u, @);")
        if w >> 26 == 31 and w >> 1 & 0x3FF == 1014 and "ea &= ~31u" in text:  # dcbz
            a, b = w >> 16 & 31, w >> 11 & 31
            ea = f"r{a} + r{b}" if a else f"r{b}"
            return Op(PLAIN, g(b) | (g(a) if a else 0), 0,
                      f"{{ const u32 ea = ({ea}) & ~31u; u8* const p = gxv_block_write(ctx, ea, 32u); "
                      f"if (GXV_LIKELY(p != NULL)) memset(p, 0, 32); "
                      f"else for (u32 i = 0; i < 32u; i += 4u) mem_write32_at(ctx, @, ea + i, 0); }}")
        return None

    @staticmethod
    def condition(r):
        if not r.bo & 4:
            r.use |= 1 << CTR
            r.defs |= 1 << CTR
        if not r.bo & 16:
            r.use |= crb(r.bi)

    def shape(self):
        """Successors, entry points, reachable code and basic blocks."""
        ops, start, end = self.ops, self.start, self.end
        inside = lambda t: start <= t < end  # noqa: E731
        self.local_returns = sorted(a + 4 for a, o in ops.items() if o.kind == CALL and inside(o.target) and inside(a + 4))
        targets, loops, returns, leaves = set(), set(), set(), set()
        for a, o in ops.items():
            if o.kind in (COND, JUMP, CALL) and inside(o.target):
                targets.add(o.target)
                if o.target <= a:
                    loops.add(o.target)
            if o.kind in (CALL, ICALL):
                returns.add(a + 4)
            elif o.kind in (JUMP, RET, IJUMP, STOP, INTERPRET, OPAQUE) and (o.kind != RET or o.bo & 20 == 20):
                if o.kind != OPAQUE or "return" in o.code:
                    leaves.add(a + 4)
        jumps = any(o.kind == IJUMP for o in ops.values())
        self.jump_table = sorted(self.pointed) if jumps else []
        # entries.py kept every branch target and every word of the data that points here; the forward
        # branch targets are only reached by their branches.
        entries = {a for a in self.kept if a not in targets or a in loops or a in returns}
        entries |= {a for a in returns | loops if inside(a)}
        entries |= self.pointed | {start}
        # Padding, and what only the interpreter can run: it does so from there as well without an entry.
        entries = {a for a in entries if a == start or self.ops[a].kind != INTERPRET}
        self.flow(entries)

    def flow(self, entries):
        """The code reached from the entry points, and its basic blocks."""
        ops, inside = self.ops, lambda t: self.start <= t < self.end
        self.entries = sorted(entries)
        seen, work = set(), list(entries)
        self.next = {}
        while work:
            a = work.pop()
            if a in seen:
                continue
            seen.add(a)
            self.next[a] = [s for s in self.successors(a) if inside(s)]
            work.extend(self.next[a])
        self.order = sorted(seen)
        predecessors = {}
        for a in self.order:
            for s in self.next[a]:
                predecessors.setdefault(s, []).append(a)
        self.labels = set(entries) | {s for s, p in predecessors.items() if p != [s - 4]}
        for a in self.order:  # falls into the next instruction across a branch: a new block, no label
            if len(self.next[a]) != 1 or self.next[a] != [a + 4]:
                self.labels |= set(self.next[a]) - {a + 4}
        self.blocks = []
        for a in self.order:
            if a in self.labels or not self.blocks or self.blocks[-1][-1] != a - 4 or \
                    self.ops[a - 4].kind not in (PLAIN, OPAQUE):
                self.blocks.append([])
            self.blocks[-1].append(a)
        self.defined_cr = 0
        for a in self.order:
            if ops[a].kind != OPAQUE:
                self.defined_cr |= ops[a].defs & CR_ALL
        # mfcr whose next instruction keeps one bit of it reads that bit only.
        self.uses = {}
        for a in self.order:
            o = ops[a]
            if o.kind == PLAIN and "GXV_MFCR" in o.code:
                bit = self.one_bit(a)
                self.uses[a] = o.use | (self.defined_cr if bit is None else crb(bit)) if bit is None else crb(bit)

    def one_bit(self, a):
        o, n = self.ops[a], self.ops.get(a + 4)
        if not n or a + 4 in self.labels or n.kind != PLAIN:
            return None
        d = re.match(r"r(\d+) = ", o.code)[1]
        m = re.match(r"\{ r(\d+) = dolrecomp_rotl32\(r(\d+), (\d+)u\) & 0x1u;", n.code)
        return (int(m[3]) - 1) & 31 if m and m[1] == m[2] == d else None

    def idle(self, a):
        """Whether the backward branch at `a` closes a loop that only waits for memory to change
        (PPCAnalyzer::IsBusyWaitLoop): it returns to the host at once, which skips the wait."""
        o = self.ops[a]
        if o.kind not in (COND, JUMP) or not o.bo & 4 or a - o.target > 64:
            return False
        written = kept = 0
        for i in range(o.target, a, 4):
            p = self.ops[i]
            kind = memory_kind(p.word)
            if p.kind != PLAIN or p.fp or "ctx" in p.code and not kind or kind and not kind[0].startswith("r") or \
                    kind and kind[1]:
                return False
            kept |= p.use & ~written & M32
            if p.defs & kept & M32:
                return False
            written |= p.defs & M32
        return True

    def falls_out(self):
        last = self.end - 4
        return last in self.next and self.ops[last].kind in (PLAIN, OPAQUE, COND)

    def use(self, a):
        return self.uses.get(a, self.ops[a].use)

    def successors(self, a):
        o = self.ops[a]
        if o.kind in (PLAIN, OPAQUE) or o.kind == STOP and o.use != ALL:
            return [a + 4]
        if o.kind == COND:
            return [a + 4, o.target]
        if o.kind == JUMP:
            return [o.target]
        if o.kind == CALL:
            return [o.target] if self.start <= o.target < self.end else [a + 4]
        if o.kind == ICALL:
            return [a + 4]
        if o.kind == RET:
            return ([a + 4] if o.bo & 20 != 20 else []) + self.local_returns
        if o.kind == IJUMP:
            return self.jump_table
        return []

    # Liveness. Each block is summed up as (gen, kill, exits, successors): `exits` are the functions
    # whose needs join in at the block's end ("ret" for the function's own callers).
    def summary(self):
        index = {b[0]: i for i, b in enumerate(self.blocks)}
        out = []
        for b in self.blocks:
            gen = kill = 0
            for a in reversed(b):
                o = self.ops[a]
                if a == b[-1] and o.kind not in (PLAIN, OPAQUE):
                    # The call, jump or return is at the end; what it needs of others is added there.
                    gen, kill = self.use(a), o.defs
                    continue
                gen = (gen & ~o.defs) | self.use(a)
                kill |= o.defs
            last = b[-1]
            out.append((gen, kill & ~gen, tuple(self.outside(last)), tuple(index[s] for s in self.next[last])))
        return out

    def outside(self, a):
        """What else reads the registers after the instruction: other functions, by their start."""
        o = self.ops[a]
        inside = lambda t: self.start <= t < self.end  # noqa: E731
        if o.kind == RET:
            yield "ret"
        elif o.kind == ICALL:
            yield "any"
        elif o.kind == IJUMP:
            yield "any"
            yield "ret"
        elif o.kind in (CALL, JUMP, COND) and not inside(o.target):
            yield o.target
            if o.kind != CALL:
                yield "ret"
        elif o.kind == INTERPRET:
            yield "all"
        if o.kind in (PLAIN, OPAQUE, COND) and not inside(a + 4):
            yield a + 4
            yield "ret"


def read_file(args):
    path, image, words = args
    text = Path(path).read_text(encoding="utf-8")
    functions, loops = [], []
    for m in FUNCTION.finditer(text):
        if m[1] == "loop":  # an outlined loop comes before its function
            loops.append(m[3])
        elif f"func_{m[2]}_exact(ctx);" not in m[3]:  # psfast.py's wrapper: func_X_exact is the function
            functions.append(Function(int(m[2], 16), m[3], loops, image_at(image), words))
            loops = []
    return functions


def image_words(data):
    """The aligned words of a DOL's data sections, code addresses among them (jump tables)."""
    header = struct.unpack(">57I", data[:0xE4])
    found = set()
    for i in range(7, 18):
        part = data[header[i]:header[i] + (header[36 + i] & ~3)]
        found.update(struct.unpack(f">{len(part) // 4}I", part))
    return found


def rel_words(data, layout):
    """The words of a REL's sections that the game will link to an address, and those addresses."""
    base = {int(m[1]): int(m[2], 16) for m in re.finditer(r"^section (\d+) (0x[0-9A-Fa-f]+)", layout, re.M)}
    own = struct.unpack_from(">I", data, 0)[0]
    table, size = struct.unpack_from(">II", data, 0x28)
    found = set()
    for i in range(table, table + size, 8):
        module, at = struct.unpack_from(">II", data, i)
        while True:
            _, kind, section, addend = struct.unpack_from(">HBBI", data, at)
            at += 8
            if kind == 203:
                break
            if kind == 1:  # R_PPC_ADDR32
                found.add(addend if module != own else base.get(section, 0) + addend)
    return found


def summarize(args):
    out = []
    for f in read_file(args):
        out.append((f.start, f.end, f.summary(), [f.blocks[i][0] for i in range(len(f.blocks))],
                    tuple(f.entries),
                    tuple((a, f.ops[a].target if f.ops[a].kind == CALL else None) for a in f.order
                          if f.ops[a].kind in (CALL, ICALL) and not (f.ops[a].kind == CALL and
                                                                     f.start <= f.ops[a].target < f.end)),
                    tuple(sorted({f.ops[a].target for a in f.order if f.ops[a].kind in (JUMP, COND) and
                                  not f.start <= f.ops[a].target < f.end} |
                                 ({f.end} if f.falls_out() else set())))))
    return out


# Calls the analysis cannot follow (function pointers, virtual functions, the interpreter) keep to the
# calling convention: what the callee may read, and what its caller may read after it returns.
KEPT = (sum(g(n) for n in [1, 2] + list(range(13, 32))) | CR_SAVED | sum(both(n) for n in range(14, 32)))
ANY_IN = KEPT | sum(g(n) for n in range(3, 11)) | sum(both(n) for n in range(1, 9)) | crb(6) | 1 << LR
ANY_OUT = KEPT | g(3) | g(4) | both(1)


# What no call passes to the function it goes to: a function that reads one of these without setting it
# (on a path that is never taken, most often) does not make it a need of the functions that call it.
NO_ARGUMENT = ALL & ~(ANY_IN | ANY_OUT)
# What a function may leave to the next one that its caller calls: its results.
RESULTS = ANY_OUT | 1 << LR


def solve(functions, exact):
    """live_in: per function start, the registers it (and what it calls) reads before writing them.
    live_out: per function start, those its callers read after it returns.

    A register that a function leaves alone and its caller reads after it is no need of the function's
    (its caller sees both). So each block has two sets: `own`, what the function reads from there on,
    and `full`, that with what its callers read after it."""
    if exact:
        return {f[0]: ALL for f in functions}, {f[0]: ALL for f in functions}
    starts = {f[0]: f for f in functions}
    live_in, live_out = {s: 0 for s in starts}, {s: ANY_OUT for s in starts}
    state = {s: ([0] * len(f[2]), [0] * len(f[2])) for s, f in starts.items()}
    users = {}  # target -> functions to look at again when its live_in changes
    for s, f in starts.items():
        for _, _, exits, _ in f[2]:
            for e in exits:
                users.setdefault(e, set()).add(s)
    work, queued = list(starts), set(starts)
    while work:
        s = work.pop()
        queued.discard(s)
        _, _, blocks, first, _, calls, tails = starts[s]
        own, full = state[s]
        out = live_out[s]
        changed = True
        while changed:
            changed = False
            for i in range(len(blocks) - 1, -1, -1):
                gen, kill, exits, successors = blocks[i]
                x = y = 0
                for n in successors:
                    x |= own[n]
                    y |= full[n]
                for e in exits:
                    if e == "ret":
                        y |= out
                        continue
                    need = ANY_IN if e == "any" else ALL if e == "all" else live_in.get(e, ANY_IN)
                    x |= need if "ret" in exits else need & ~NO_ARGUMENT
                    y |= need & RESULTS
                x, y = (x & ~kill) | gen, (y & ~kill) | gen
                if x != own[i] or y != full[i]:
                    own[i], full[i] = x, y
                    changed = True
        again = set()
        at = dict(zip(first, own))
        if at[s] | live_in[s] != live_in[s]:
            live_in[s] |= at[s]
            again |= users.get(s, set())
        at = dict(zip(first, full))
        for a, target in calls:
            after = at.get(a + 4, ANY_OUT)
            if target in live_out and after | live_out[target] != live_out[target]:
                live_out[target] |= after
                again.add(target)
        for target in tails:
            if target in live_out and out | live_out[target] != live_out[target]:
                live_out[target] |= out
                again.add(target)
        for t in again:
            if t not in queued:
                queued.add(t)
                work.append(t)
    return live_in, live_out


def cycles(functions):
    """The functions in a cycle of direct calls: their calls check the host stack (indirect calls
    always do). Returns {start: component} for components with a cycle."""
    edges = {f[0]: {t for _, t in f[5] if t is not None} | set(f[6]) for f in functions}
    index, low, stack, on, out, counter = {}, {}, [], set(), {}, 0
    for root in edges:
        if root in index:
            continue
        work = [(root, iter(edges[root]))]
        index[root] = low[root] = counter = counter + 1
        stack.append(root)
        on.add(root)
        while work:
            v, it = work[-1]
            for t in it:
                if t not in edges:
                    continue
                if t not in index:
                    index[t] = low[t] = counter = counter + 1
                    stack.append(t)
                    on.add(t)
                    work.append((t, iter(edges[t])))
                    break
                if t in on:
                    low[v] = min(low[v], index[t])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[v])
                if low[v] == index[v]:
                    component = []
                    while True:
                        t = stack.pop()
                        on.discard(t)
                        component.append(t)
                        if t == v:
                            break
                    if len(component) > 1 or v in edges[v]:
                        for t in component:
                            out[t] = v
    return out


# --- C --------------------------------------------------------------------------------------------

def bits_of(mask):
    while mask:
        low = mask & -mask
        yield low.bit_length() - 1
        mask ^= low


def name(bit):
    if bit < 32:
        return f"r{bit}"
    if bit < 64:
        return f"f{bit - 32}"
    if bit < 96:
        return f"p{bit - 64}"
    if bit < 128:
        return f"c{bit - 96}"
    return {CA: "ca", LR: "lr", CTR: "ctr"}[bit]


def place(bit):
    if bit < 32:
        return f"ctx->gpr[{bit}]"
    if bit < 64:
        return f"ctx->fpr[{bit - 32}]"
    if bit < 96:
        return f"ctx->ps1[{bit - 64}]"
    if bit < 128:
        return f"(ctx->cr >> {31 - (bit - 96)}) & 1u"
    return {CA: "(ctx->xer >> 29) & 1u", LR: "ctx->lr", CTR: "ctx->ctr"}[bit]


def load(mask):
    return " ".join(f"{name(b)} = {place(b)};" for b in bits_of(mask))


def store(mask):
    parts = [f"{place(b)} = {name(b)};" for b in bits_of(mask & ~CR_ALL & ~(1 << CA))]
    cr = mask >> CR & M32
    if cr:
        keep = 0
        terms = []
        for i in bits_of(cr):
            keep |= 0x80000000 >> i
            terms.append(f"((u32)c{i} << {31 - i})")
        parts.append(f"ctx->cr = (ctx->cr & 0x{~keep & M32:X}u) | {' | '.join(terms)};")
    if mask >> CA & 1:
        parts.append("ctx->xer = (ctx->xer & 0xDFFFFFFFu) | ((u32)ca << 29);")
    return " ".join(parts)


class Writer:
    def __init__(self, live_in, live_out, any_in, ready, cycle):
        self.live_in, self.live_out, self.any_in = live_in, live_out, any_in
        self.ready, self.cycle = ready, cycle
        self.exact = any_in == ALL
        # Loops run until the host's time slice ends; for lockstep, a few cycles.
        self.budget = BUDGET if self.exact else "0"

    def needs(self, f, e):
        if e == "ret":
            return self.live_out[f.start]
        if e == "any":
            return self.any_in
        if e == "all":
            return ALL
        return self.live_in.get(e, ANY_IN)

    def write(self, f):
        ops, blocks, order = f.ops, f.blocks, f.order
        index = {b[0]: i for i, b in enumerate(blocks)}
        succ = [[index[s] for s in f.next[b[-1]]] for b in blocks]
        # Program liveness after each block's last instruction, and before each block.
        beyond = [0] * len(blocks)
        for i, b in enumerate(blocks):
            for e in f.outside(b[-1]):
                beyond[i] |= self.needs(f, e)
        before = [0] * len(blocks)
        changed = True
        while changed:
            changed = False
            for i in range(len(blocks) - 1, -1, -1):
                x = beyond[i]
                for n in succ[i]:
                    x |= before[n]
                for a in reversed(blocks[i]):
                    x = (x & ~ops[a].defs) | f.use(a)
                if x != before[i]:
                    before[i] = x
                    changed = True
        if self.any_in == ALL:  # --exact
            before = [ALL] * len(blocks)
        # Changed registers (may) and single-precision floats (must) before each block.
        SINGLES = (1 << 96) - (1 << 32)
        entry_blocks = {index[a] for a in f.entries}
        dirty = [0] * len(blocks)
        single = [0 if i in entry_blocks else SINGLES for i in range(len(blocks))]
        checked = [i not in entry_blocks for i in range(len(blocks))]
        work = list(range(len(blocks)))
        flushes = (CALL, ICALL)
        visited = set()

        def step(o, a, d, s, k):
            if o.kind == OPAQUE:
                return 0, 0, False
            if o.kind in flushes and not (o.kind == CALL and f.start <= o.target < f.end):
                return 0 if self.exact else 1 << LR, 0, False
            d |= o.defs
            if o.kind == PLAIN:
                new = o.single
                for to, of in o.copies:
                    if of & s == of:
                        new |= to
                s = (s & ~o.defs) | new
                k = (k or o.fp) and "ctx->msr =" not in o.code
            return d, s, k
        while work:
            i = work.pop()
            visited.add(i)
            d, s, k = dirty[i], single[i], checked[i]
            for a in blocks[i]:
                d, s, k = step(ops[a], a, d, s, k)
            for n in succ[i]:
                nd, ns, nk = dirty[n] | d, single[n] & s, checked[n] and k
                if (nd, ns, nk) != (dirty[n], single[n], checked[n]):
                    dirty[n], single[n], checked[n] = nd, ns, nk
                    if n not in work:
                        work.append(n)
        # What each instruction writes back, then which locals it needs (`wanted`): the registers the
        # function itself reads, or may write back later.
        flush = {}
        for i, b in enumerate(blocks):
            x = beyond[i]
            for n in succ[i]:
                x |= before[n]
            after = {}
            for a in reversed(b):
                after[a] = x
                x = ALL if self.any_in == ALL else (x & ~ops[a].defs) | f.use(a)
                after[-a] = x
            d, s, k = dirty[i], single[i], checked[i]
            for a in b:
                o = ops[a]
                # What a branch itself writes (CTR, LR for a call inside the function) is done by then.
                own = d | (o.defs if o.kind in (COND, RET, JUMP) or
                           o.kind == CALL and f.start <= o.target < f.end else 0)
                flush[a] = (self.flushed(f, a, o, own, after[a], after[-a]), s, k, own)
                d, s, k = step(o, a, d, s, k)
        wanted = [0] * len(blocks)
        changed = True
        while changed:
            changed = False
            for i in range(len(blocks) - 1, -1, -1):
                x = 0
                for n in succ[i]:
                    x |= wanted[n]
                for a in reversed(blocks[i]):
                    x = self.wanted(f, a, x, flush[a][0])
                if x != wanted[i]:
                    wanted[i] = x
                    changed = True
        return self.text(f, blocks, succ, index, before, wanted, flush)

    def flushed(self, f, a, o, dirty, after, before):
        """Registers written back when control leaves at `a`: (main exit, check of MSR[FP])."""
        inside = lambda t: f.start <= t < f.end  # noqa: E731
        check = dirty & before if o.fp else 0
        if o.kind == PLAIN:
            leaves = not inside(a + 4) or o.stop or o.word == SC
            return (dirty | o.defs) & after if leaves else 0, check
        if o.kind in (OPAQUE, STOP, INTERPRET, IJUMP):  # a jump may land anywhere in the function
            return dirty, check
        if o.kind == CALL:
            return dirty & (after if inside(o.target) else after | self.live_in.get(o.target, ALL)) & ~(1 << LR), check
        if o.kind == ICALL:
            return dirty & (after | self.any_in) & ~(1 << LR), check
        return dirty & after, check

    def wanted(self, f, a, x, flush):
        o = f.ops[a]
        main, check = flush
        if o.kind == OPAQUE or o.kind in (CALL, ICALL) and not (o.kind == CALL and f.start <= o.target < f.end):
            # Reloaded after it.
            return main | check | (o.use if o.kind != OPAQUE else 0)
        if o.kind in (STOP, INTERPRET):
            return main | check
        if o.kind == PLAIN:
            return ((x | main) & ~o.defs) | f.use(a) | check
        return ((x | main) & ~o.defs) | f.use(a) | check

    def leave(self, mask, pc):
        return f"{store(mask)} ctx->pc = {pc}; ctx->downcount += dc; return;"

    def stop(self, o, a, main):
        """After an instruction the host may take the hand at."""
        if o.word == SC and not self.exact:  # leaves before it, for the interpreter to run it
            return (f" if (GXV_UNLIKELY(!gxv_host.system_call(ctx, 0x{a:08X}u))) "
                    f"{{ {self.leave(main & ~o.defs, f'0x{a:08X}u')} }} r9 = ctx->gpr[9]; r10 = ctx->gpr[10];")
        if o.stop:
            return f" if ({o.stop.replace('@', f'0x{a:08X}u')}) {{ {self.leave(main, f'0x{a + 4:08X}u')} }}"
        return ""

    @staticmethod
    def timebase(code):
        """The time base counts the cycles since the host last set it."""
        return re.sub(r"ppc_mftb\(ctx, (26[89])u, \w+\)",
                      lambda m: f"(u32)(gxv_timebase(ctx, dc){' >> 32' if m[1] == '269' else ''})", code)

    @staticmethod
    def reload(mask, returned):
        return load(mask & ~(1 << LR)) + (f" lr = 0x{returned:08X}u;" if mask >> LR & 1 else "")

    def condition(self, o):
        terms, pre = [], ""
        if not o.bo & 4:
            pre = "--ctr; "
            terms.append(f"ctr {'==' if o.bo & 2 else '!='} 0u")
        if not o.bo & 16:
            terms.append(f"{'' if o.bo & 8 else '!'}c{o.bi}")
        return pre, " && ".join(terms) or "true"

    def tail(self, f, target, mask):
        """Leave for `target`, another function's start, or anywhere else through the chassis."""
        i = self.ready.get(target)
        if i is None:
            return self.leave(mask, f"0x{target:08X}u")
        stack = " && dolrecomp_call_enter()" if self.cycle.get(f.start, -1) == self.cycle.get(target, -2) else ""
        if not self.exact:
            return (f"{store(mask)} ctx->downcount += dc; ctx->pc = ctx->downcount > {self.budget}{stack} ? "
                    f"gxv_table[{i}](ctx, ctx->lr) : 0x{target:08X}u; return;")
        self.called.add(target)
        return (f"{store(mask)} ctx->pc = 0x{target:08X}u; ctx->downcount += dc; "
                f"if (ctx->downcount > {self.budget} && GXV_READY({i}u){stack}) func_{target:08X}(ctx); return;")

    def text(self, f, blocks, succ, index, before, wanted, flush):
        ops = f.ops
        inside = lambda t: f.start <= t < f.end  # noqa: E731
        self.called = set()
        entry_text, body = [], []
        used = set()

        def live(a):
            return wanted[index[a]]

        def goto(a):
            used.add(a)
            return f"goto L_{a:08X};"

        def jump(a, target, mask):
            """A taken branch: a backward one may give the hand back to the chassis."""
            if not inside(target):
                return self.tail(f, target, mask)
            if target > a:
                return goto(target)
            back = flush[a][3] & before[index[target]]
            if not self.exact and f.idle(a):
                return self.leave(back, f"0x{target:08X}u")
            return (f"if (GXV_UNLIKELY(ctx->downcount + dc <= {self.budget})) {{ {self.leave(back, f'0x{target:08X}u')} }} "
                    f"{goto(target)}")
        for i, b in enumerate(blocks):
            body.append((b[0], None))
            for a in b:
                o = ops[a]
                (main, check), single, checked, _ = flush[a]
                line = ""
                charge = f.charges.get(a)
                if charge:
                    line += f"dc -= {charge}; "
                if o.fp and not checked:
                    line += (f"if (GXV_UNLIKELY(!GXV_FP(ctx))) {{ {store(check)} ctx->downcount += dc; "
                             f"ppc_fp_raise_unavailable(ctx, 0x{a:08X}u); return; }} ")
                if o.kind == PLAIN:
                    code = o.code.replace("@", f"0x{a:08X}u")
                    if "C25(" in code or "ROUND(" in code:
                        def plain(m):
                            bit = (F if m[2] == "f" else P) + int(m[3])
                            if single >> bit & 1:
                                return f"{m[2]}{m[3]}"
                            return (f"gxfp_c25({m[2]}{m[3]})" if m[1] == "C25" else f"gxv_round(ctx, {m[2]}{m[3]})")
                        code = re.sub(r"\b(C25|ROUND)\(([fp])(\d+)\)", plain, code)
                    if "GXV_MFCR" in code:
                        code = code.replace("GXV_MFCR", self.mfcr(f))
                    line += code if self.exact else self.timebase(code)
                    line += self.stop(o, a, main)
                    if not inside(a + 4):
                        line += " " + self.tail(f, a + 4, main)
                elif o.kind == OPAQUE or o.kind == STOP:
                    line += f"{store(main)} ctx->pc = 0x{a:08X}u; ctx->downcount += dc; dc = 0;\n{o.code}"
                    if o.kind == OPAQUE:
                        n = a + 4
                        if inside(n):
                            line += "\n    " + load(self.after_wanted(f, a, index, wanted, flush))
                        else:
                            line += "\n    " + self.tail(f, n, 0)
                elif o.kind == INTERPRET:
                    line += f"{store(main)} ctx->pc = 0x{a:08X}u; ctx->downcount += dc; dolrecomp_interpret(ctx); return;"
                elif o.kind == JUMP:
                    line += jump(a, o.target, main)
                elif o.kind == COND:
                    pre, c = self.condition(o)
                    line += f"{pre}if ({c}) {{ {jump(a, o.target, main)} }}"
                    if not inside(a + 4):
                        line += " " + self.tail(f, a + 4, main)
                elif o.kind == RET:
                    pre, c = self.condition(o)
                    out = ""
                    if f.local_returns:
                        cases = " ".join(f"case 0x{t:08X}u: {goto(t)}" for t in f.local_returns)
                        out = f"if (ctx->downcount + dc > {self.budget}) switch (lr & ~3u) {{ {cases} default: break; }} "
                    out += self.leave(main, "lr & ~3u")
                    line += f"{pre}{out}" if c == "true" else f"{pre}if ({c}) {{ {out} }}"
                elif o.kind == CALL and inside(o.target):
                    line += f"lr = 0x{a + 4:08X}u; {jump(a, o.target, main)}"
                elif o.kind == CALL and not self.exact:
                    ready = self.ready.get(o.target)
                    line += f"{store(main)} ctx->downcount += dc; dc = 0; "
                    if ready is None:
                        line += f"ctx->lr = 0x{a + 4:08X}u; ctx->pc = 0x{o.target:08X}u; return;"
                    else:
                        stack = "dolrecomp_call_enter() ? " if self.cycle.get(f.start, -1) == self.cycle.get(o.target, -2) else ""
                        other = f" : (ctx->lr = 0x{a + 4:08X}u, 0x{o.target:08X}u)" if stack else ""
                        line += (f"{{ const u32 pc = {stack}gxv_table[{ready}](ctx, 0x{a + 4:08X}u){other}; "
                                 f"if (GXV_UNLIKELY(pc != 0x{a + 4:08X}u)) {{ ctx->pc = pc; return; }} }} ")
                        line += self.reload(live(a + 4), a + 4) if inside(a + 4) else \
                            f"lr = 0x{a + 4:08X}u; " + self.tail(f, a + 4, 1 << LR)
                elif o.kind == CALL:
                    ready = self.ready.get(o.target)
                    line += (f"{store(main)} ctx->lr = 0x{a + 4:08X}u; ctx->pc = 0x{o.target:08X}u; "
                             f"ctx->downcount += dc; dc = 0; ")
                    if ready is None:
                        line += "return;"
                    else:
                        self.called.add(o.target)
                        stack = " || !dolrecomp_call_enter()" \
                            if self.cycle.get(f.start, -1) == self.cycle.get(o.target, -2) else ""
                        line += (f"if (GXV_UNLIKELY(!GXV_READY({ready}u){stack})) return; func_{o.target:08X}(ctx); "
                                 f"if (GXV_UNLIKELY(ctx->pc != 0x{a + 4:08X}u)) return; ")
                        line += load(live(a + 4)) if inside(a + 4) else self.tail(f, a + 4, 0)
                elif o.kind == ICALL:
                    line += (f"{store(main)} {{ const u32 target = {'lr' if o.use >> LR & 1 else 'ctr'} & ~3u; ctx->lr = 0x{a + 4:08X}u; ctx->pc = target; "
                             f"ctx->downcount += dc; dc = 0; if (GXV_UNLIKELY(!dolrecomp_call_indirect(ctx, target) || "
                             f"ctx->pc != 0x{a + 4:08X}u)) return; }} ")
                    if self.exact:
                        line += load(live(a + 4)) if inside(a + 4) else self.tail(f, a + 4, 0)
                    else:
                        line += self.reload(live(a + 4), a + 4) if inside(a + 4) else \
                            f"lr = 0x{a + 4:08X}u; " + self.tail(f, a + 4, 1 << LR)
                elif o.kind == IJUMP:
                    cases = " ".join(f"case 0x{t:08X}u: {goto(t)}" for t in f.jump_table)
                    if f.jump_table:
                        line += f"if (ctx->downcount + dc > {self.budget}) switch (ctr & ~3u) {{ {cases} default: break; }} "
                    line += (f"{store(main)} {{ const u32 target = ctr & ~3u; ctx->pc = target; ctx->downcount += dc; "
                             f"if (ctx->downcount > {self.budget} && target - 0x{f.start:08X}u >= 0x{f.end - f.start:X}u) "
                             f"dolrecomp_call_indirect(ctx, target); return; }}")
                body.append((None, line))
        start = f.start
        resume = 0
        others = [a for a in f.entries if a != start]
        for a in others:
            resume |= live(a)
        lines = [f"{'' if self.exact else 'GXV_COLD '}void func_{start:08X}(DOLRECOMP_CONTEXT ctx) {{"]
        entry = f"    if (GXV_LIKELY(ctx->pc == 0x{start:08X}u)) {{ {load(live(start))} {goto(start)} }}\n"
        entry += f"    {load(resume)}\n    switch (ctx->pc) {{\n"
        for a in others:
            entry += f"    case 0x{a:08X}u: {goto(a)}\n"
        entry += "    default: dolrecomp_interpret(ctx); return;\n    }\n"
        code = "".join((f"L_{a:08X}:;\n" if a in used else "") if a is not None else f"    {t}\n" for a, t in body)
        whole = entry + code
        names = set(re.findall(r"\b(?:[rfpc]\d+|ca|lr|ctr)\b", re.sub(r"ctx->\w+", "", whole)))
        groups = {"u32": [], "f64": [], "bool": []}
        for n in sorted(names, key=lambda n: (n[0], len(n), n)):
            t = "bool" if n == "ca" or n[0] == "c" and n[1:].isdigit() else "f64" if n[0] in "fp" else "u32"
            if n[0] in "rfpc" and n[1:].isdigit() and int(n[1:]) > 31:
                continue
            groups[t].append(n)
        zero = {"u32": "0", "f64": "0.0", "bool": "false"}
        for t, l in groups.items():
            if l:
                lines.append(f"    {t} " + ", ".join(f"{n} = {zero[t]}" for n in l) + ";")
        lines.append("    s64 dc = 0;")
        return "\n".join(lines) + "\n" + whole + "}\n\n"

    def after_wanted(self, f, a, index, wanted, flush):
        """The locals needed after an opaque instruction, which may be inside a block."""
        i = next(i for i, b in enumerate(f.blocks) if b[0] <= a <= b[-1] and a in b)
        b = f.blocks[i]
        x = 0
        for s in f.next[b[-1]]:
            x |= wanted[index[s]]
        for n in reversed(b):
            if n == a:
                return x
            x = self.wanted(f, n, x, flush[n][0])
        return x

    def mfcr(self, f):
        cr = f.defined_cr >> CR
        if not cr:
            return "ctx->cr"
        keep = 0
        terms = []
        for i in bits_of(cr):
            keep |= 0x80000000 >> i
            terms.append(f"((u32)c{i} << {31 - i})")
        return f"((ctx->cr & 0x{~keep & M32:X}u) | {' | '.join(terms)})"


# --- The fast copies ------------------------------------------------------------------------------

FIFO = 0xCC008000  # the page of the write-gather pipe
HARDWARE = (0xC8, 0xCC, 0xCD)  # the top byte of the EFB's and the hardware registers' addresses
KEPT_FLOATS = sum(both(n) for n in range(14, 32))
MEM = {32: ("r32", 0), 33: ("r32", 1), 34: ("r8", 0), 35: ("r8", 1), 40: ("r16", 0), 41: ("r16", 1),
       42: ("r16s", 0), 43: ("r16s", 1), 36: ("w32", 0), 37: ("w32", 1), 38: ("w8", 0), 39: ("w8", 1),
       44: ("w16", 0), 45: ("w16", 1), 48: ("lfs", 0), 49: ("lfs", 1), 50: ("lfd", 0), 51: ("lfd", 1),
       52: ("stfs", 0), 53: ("stfs", 1), 54: ("stfd", 0), 55: ("stfd", 1), 46: ("lmw", 0), 47: ("stmw", 0)}
MEM_X = {23: MEM[32], 55: MEM[33], 87: MEM[34], 119: MEM[35], 279: MEM[40], 311: MEM[41], 343: MEM[42],
         375: MEM[43], 534: ("r32b", 0), 790: ("r16b", 0), 151: MEM[36], 183: MEM[37], 215: MEM[38],
         247: MEM[39], 407: MEM[44], 439: MEM[45], 662: ("w32b", 0), 918: ("w16b", 0), 535: MEM[48],
         567: MEM[49], 599: MEM[50], 631: MEM[51], 663: MEM[52], 695: MEM[53], 727: MEM[54], 759: MEM[55],
         983: ("stfiw", 0), 1014: ("dcbz", 0)}


def memory_kind(w):
    """(kind, update, indexed) of a memory instruction the fast copies access directly, or None."""
    op = w >> 26
    if op in MEM:
        return MEM[op] + (0,)
    if op == 31 and w >> 1 & 0x3FF in MEM_X:
        return MEM_X[w >> 1 & 0x3FF] + (1,)
    return None


class Fast(Writer):
    """The copy of a function that runs from its start: u32 fast_X(ctx, lr).

    It differs from the checked copy in what it leaves out: entry points in the middle, checks of
    each memory access (the host handles the ones that fault), and what FPSCR would tell. A function
    it cannot do (system instructions) has only the checked copy."""

    def write(self, f):
        v = copy.copy(f)
        v.flow([f.start])
        ops = v.ops
        kinds = {ops[a].kind for a in v.order}
        self.floats = any(ops[a].fp for a in v.order)
        if OPAQUE in kinds or STOP in kinds or v.order == [f.start] and INTERPRET in kinds or \
                self.floats and any("ctx->msr =" in ops[a].code for a in v.order):
            return None
        self.quantizer0 = any(self.psq(ops[a].word) == 0 for a in v.order if ops[a].kind == PLAIN)
        blocks = v.blocks
        index = {b[0]: i for i, b in enumerate(blocks)}
        succ = [[index[s] for s in v.next[b[-1]]] for b in blocks]
        beyond, before = [0] * len(blocks), [0] * len(blocks)
        for i, b in enumerate(blocks):
            for e in v.outside(b[-1]):
                beyond[i] |= self.needs(v, e)
        changed = True
        while changed:
            changed = False
            for i in range(len(blocks) - 1, -1, -1):
                x = beyond[i]
                for n in succ[i]:
                    x |= before[n]
                for a in reversed(blocks[i]):
                    x = (x & ~ops[a].defs) | v.use(a)
                if x != before[i]:
                    before[i] = x
                    changed = True
        # Changed registers (may), floats known to be singles (must).
        dirty, single = [0] * len(blocks), [0 if i == 0 else ALL for i in range(len(blocks))]
        dirty[index[f.start]] = 1 << LR
        single = [0 if b[0] == f.start else ALL for b in blocks]
        work = list(range(len(blocks)))
        while work:
            i = work.pop()
            d, s = dirty[i], single[i]
            for a in blocks[i]:
                d, s = self.step(v, ops[a], d, s)
            for n in succ[i]:
                nd, ns = dirty[n] | d, single[n] & s
                if (nd, ns) != (dirty[n], single[n]):
                    dirty[n], single[n] = nd, ns
                    if n not in work:
                        work.append(n)
        flush, known = {}, {}
        for i, b in enumerate(blocks):
            x = beyond[i]
            for n in succ[i]:
                x |= before[n]
            after = {}
            for a in reversed(b):
                after[a] = x
                x = (x & ~ops[a].defs) | v.use(a)
                after[-a] = x
            d, s = dirty[i], single[i]
            for a in b:
                o = ops[a]
                own = d | (o.defs if o.kind in (COND, RET, JUMP) or o.kind == CALL and v.inside(o.target) else 0)
                flush[a] = (self.flushed(v, a, o, own, after[a], 0)[0], 0, 0, own)
                known[a] = s
                d, s = self.step(v, o, d, s)
        wanted = [0] * len(blocks)
        changed = True
        while changed:
            changed = False
            for i in range(len(blocks) - 1, -1, -1):
                x = 0
                for n in succ[i]:
                    x |= wanted[n]
                for a in reversed(blocks[i]):
                    x = self.wanted(v, a, x, flush[a])
                if x != wanted[i]:
                    wanted[i] = x
                    changed = True
        # A register is read from ctx where it is first needed, so that few are held at a time. Where
        # paths join, one that some path holds already is held by all: the others read it at their end.
        held, fills, edges = [0] * len(blocks), {}, {}
        held[index[f.start]] = 1 << LR
        work = list(range(len(blocks)))
        while work:
            i = work.pop()
            h = held[i]
            for a in blocks[i]:
                fills[a] = v.use(a) & ~h
                h = 1 << LR if self.leaves(v, ops[a]) else h | v.use(a) | ops[a].defs
            edges[i] = h
            for n in succ[i]:
                nh = held[n] | h & wanted[n]
                if nh != held[n]:
                    held[n] = nh
                    if n not in work:
                        work.append(n)
        for i in range(len(blocks)):
            missing = 0
            for n in succ[i]:
                missing |= held[n] & wanted[n] & ~edges[i]
            edges[i] = missing
        start = index[f.start]  # A loop back to the function's start: entering it reads them as well.
        edges[None] = held[start] & wanted[start] & ~(1 << LR)
        return self.body(v, index, before, flush, known, self.hardware(v, index, succ), fills, edges)

    @staticmethod
    def leaves(f, o):
        """A call out of the function: the registers are in ctx after it."""
        return o.kind == ICALL or o.kind == CALL and not f.inside(o.target)

    @staticmethod
    def fill(mask, single):
        text = load(mask)
        for b in bits_of(mask & single):
            text += f" {'x' if b < P else 'y'}{b & 31} = (f32){name(b)};"
        return text + " " if text else ""

    @staticmethod
    def psq(w):
        """The GQR of a paired-single load or store, or None."""
        op = w >> 26
        if op in (56, 57, 60, 61):
            return w >> 12 & 7
        if op == 4 and w >> 1 & 63 in (6, 7, 38, 39):
            return w >> 7 & 7
        return None

    @staticmethod
    def step(f, o, d, s):
        if Fast.leaves(f, o):
            return 1 << LR, s & KEPT_FLOATS
        d |= o.defs
        if o.kind == PLAIN:
            new = o.single
            for to, of in o.copies:
                if of & s == of:
                    new |= to
            s = (s & ~o.defs) | new
        return d, s

    def wanted(self, f, a, x, flush):
        o, main = f.ops[a], flush[0]
        out = 1 << LR if o.kind in (IJUMP, INTERPRET) or o.kind in (JUMP, COND) and not f.inside(o.target) or \
            o.kind in (PLAIN, COND) and not f.inside(a + 4) else 0
        if self.leaves(f, o):
            return main | o.use
        if o.kind == INTERPRET:
            return main | out
        return ((x | main | out) & ~o.defs) | f.use(a) | (out if o.kind != PLAIN else 0)

    def hardware(self, f, index, succ):
        """The memory accesses whose base register is known to hold a hardware register's address: where
        each goes, or None."""
        def constant(w, v):
            return w >> 26 == 15 and not w >> 16 & 31 and (w >> 8 & 0xFF) in HARDWARE
        if not any(constant(f.ops[a].word, 0) for a in f.order):
            return {}

        def step(o, env):
            w = o.word
            if o.kind in (CALL, ICALL):
                return {r: v for r, v in env.items() if r > 13}
            d, a, b, imm = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31, w & 0xFFFF
            new = None
            if o.kind == PLAIN:
                if constant(w, 0):
                    new = (d, imm << 16)
                elif w >> 26 == 14 and a in env:
                    new = (d, env[a] + imm - (0x10000 if imm & 0x8000 else 0) & M32)
                elif w >> 26 == 24 and d in env:
                    new = (a, env[d] | imm)
                elif w >> 26 == 31 and w >> 1 & 0x3FF == 444 and d == b and d in env:
                    new = (a, env[d])
            kill = o.defs & M32
            if kill and env:
                env = {r: v for r, v in env.items() if not kill >> r & 1}
            if new:
                env = dict(env)
                env[new[0]] = new[1]
            return env
        state = [None] * len(f.blocks)
        state[index[f.start]] = {}
        work = [index[f.start]]
        while work:
            i = work.pop()
            env = state[i]
            for a in f.blocks[i]:
                env = step(f.ops[a], env)
            for n in succ[i]:
                new = env if state[n] is None else {r: v for r, v in state[n].items() if env.get(r) == v}
                if new != state[n]:
                    state[n] = new
                    work.append(n)
        found = {}
        for i, b in enumerate(f.blocks):
            env = state[i] or {}
            for a in b:
                o = f.ops[a]
                if o.kind == PLAIN and env:
                    paired = self.psq(o.word) is not None
                    m = memory_kind(o.word)
                    indexed = o.word >> 26 == 4 if paired else m and m[2]
                    base, other = o.word >> 16 & 31, o.word >> 11 & 31
                    if (m or paired) and (base in env or indexed and other in env):
                        sign = 0x800 if paired else 0x8000
                        found[a] = None if indexed else \
                            env[base] + (o.word & 2 * sign - 1) - (o.word & sign) * 2 & M32
                env = step(o, env)
        return found

    # The C of the instructions.

    def memory(self, w, s, hw):
        kind, update, indexed = memory_kind(w)
        d, a, b = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31
        disp = w & 0xFFFF
        disp -= 0x10000 if disp & 0x8000 else 0
        return self.access(kind, d, a, b if indexed else None, disp, update, s, hw)

    def access(self, kind, d, a, b, disp, update, s, hw, one=False):
        if b is not None:
            ea = f"(u32)(r{a} + r{b})" if a else f"r{b}"
            move = f"r{a} += r{b};"
        else:
            ea = f"r{a} + 0x{disp & M32:X}u" if a else f"0x{disp & M32:X}u"
            move = f"r{a} += 0x{disp & M32:X}u;"
        # The value stored is read before the base register changes.
        pre, post = "", ""
        if update:
            if kind.startswith("w") and d == a:
                pre = f"const u32 v = r{d}; "
            pre += move + " "
            ea = f"r{a}"
        if hw and hw & 0xFFFFF000 == FIFO and kind.startswith(("w", "st")):
            def at(op, value=None, offset=0):
                return f"gxm_fifo_{op}(ctx, {value})"
        elif hw is not False:
            def at(op, value=None, offset=0):
                where = f"{ea} + {offset}u" if offset else ea
                return f"gxm_hw_{op}(ctx, {where}" + (f", {value})" if value is not None else ")")
        else:
            if b is None and not update and a:
                ea = f"r{a} {'-' if disp < 0 else '+'} {abs(disp)}" if disp else f"r{a}"

            def at(op, value=None, offset=0):
                where = f"gxv_memory + {ea}" + (f" + {offset}" if offset else "")
                return f"gxm_{op}({where}" + (f", {value})" if value is not None else ")")
        value = "v" if pre.startswith("const") else f"r{d}"
        fd, pd = s >> (F + d) & 1, s >> (P + d) & 1
        plain = hw is False
        if kind in ("r8", "r16", "r16s", "r32"):
            code = f"r{d} = {at(kind)};"
        elif kind == "r32b":
            code = f"r{d} = bswap32({at('r32')});"
        elif kind == "r16b":
            code = f"r{d} = bswap32({at('r16')}) >> 16;"
        elif kind in ("w8", "w16", "w32"):
            code = at(kind, value) + ";"
        elif kind == "w32b":
            code = at("w32", f"bswap32({value})") + ";"
        elif kind == "w16b":
            code = at("w16", f"bswap32({value}) >> 16") + ";"
        elif kind == "lfs":
            single = at("rf32") if plain else f"f32_value({at('r32')})"
            code = f"x{d} = y{d} = {single}; f{d} = p{d} = (f64)x{d};"
        elif kind == "lfd":
            code = f"f{d} = {at('rf64')};" if plain else f"f{d} = f64_value({at('r64')});"
        elif kind == "stfs":
            code = (at("wf32", f"x{d}") if fd and plain else
                    at("w32", f"gxfp_f32_bits(x{d})" if fd else f"gxv_to_f32(f{d})")) + ";"
        elif kind == "stfd":
            code = (at("wf64", f"f{d}") if plain else at("w64", f"f64_bits(f{d})")) + ";"
        elif kind == "stfiw":
            code = at("w32", f"(u32)f64_bits(f{d})") + ";"
        elif kind == "lmw":
            code = " ".join(f"const u32 v{r} = {at('r32', None, 4 * (r - d))};" for r in range(d, 32)) + " " + \
                " ".join(f"r{r} = v{r};" for r in range(d, 32))
        elif kind == "stmw":
            code = " ".join(at("w32", f"r{r}", 4 * (r - d)) + ";" for r in range(d, 32))
        elif kind == "dcbz":
            if hw is not False:
                return None
            code = f"u8* const m = gxv_memory + (({ea}) & ~31u); " + \
                " ".join(f"gxm_w64(m + {8 * i}, 0u);" for i in range(4))
        elif kind == "psq_l":
            if one:
                single = at("rf32") if plain else f"f32_value({at('r32')})"
                code = f"x{d} = {single}; y{d} = 1.0f; f{d} = (f64)x{d}; p{d} = 1.0;"
            elif plain:
                code = (f"const GXVPair v = {at('rps')}; x{d} = v.first; y{d} = v.second; "
                        f"f{d} = (f64)x{d}; p{d} = (f64)y{d};")
            else:
                code = (f"const u64 v = {at('r64')}; x{d} = f32_value((u32)(v >> 32)); y{d} = f32_value((u32)v); "
                        f"f{d} = (f64)x{d}; p{d} = (f64)y{d};")
        elif kind == "psq_st":
            x, y = f"x{d}" if fd else f"(f32)f{d}", f"y{d}" if pd else f"(f32)p{d}"
            code = (at("w32", f"gxm_flushed({x})") if one else at("wps", f"{x}, {y}") if plain else
                    at("w64", f"gxm_flushed2({x}, {y})")) + ";"
        return "{ " + pre + code + post + " }"

    def paired(self, w, a, s, hw):
        """psq_l and psq_st: floats directly, the quantized formats through the runtime."""
        d, ra, rb, i = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31, self.psq(w)
        if w >> 26 == 4:
            indexed, store_, update, one = True, w >> 1 & 1, w >> 6 & 1, bool(w >> 10 & 1)
            disp = 0
        else:
            indexed, store_, update, one = False, w >> 26 >= 60, w >> 26 & 1, bool(w >> 15 & 1)
            disp = w & 0xFFF
            disp -= 0x1000 if disp & 0x800 else 0
        direct = self.access("psq_st" if store_ else "psq_l", d, ra, rb if indexed else None, disp, update, s, hw, one)
        if i == 0:
            return direct
        ea = (f"r{ra} + r{rb}" if ra else f"r{rb}") if indexed else \
            (f"r{ra} + 0x{disp & M32:X}u" if ra else f"0x{disp & M32:X}u")
        flags = f"{'true' if one else 'false'}, {i}, {'true' if indexed else 'false'}, 0x{a:08X}u"
        if store_:
            slow = f"ctx->fpr[{d}] = f{d}; ctx->ps1[{d}] = p{d}; ppc_psq_store(ctx, {d}, ea, {flags});"
        else:
            slow = (f"ppc_psq_load(ctx, {d}, ea, {flags}); f{d} = ctx->fpr[{d}]; p{d} = ctx->ps1[{d}]; "
                    f"x{d} = (f32)f{d}; y{d} = (f32)p{d};")
        slow = f"{{ const u32 ea = {ea}; {slow}{f' r{ra} = ea;' if update else ''} }}"
        return f"if (GXV_PSQ_{'STORE' if store_ else 'LOAD'}_FLOAT(ctx, {i})) {direct} else {slow}"

    def floating(self, w, s):
        """An instruction on floats: singles are computed as such when their operands are known to be."""
        d, a, b, c = w >> 21 & 31, w >> 16 & 31, w >> 11 & 31, w >> 6 & 31
        x10, x5, op = w >> 1 & 0x3FF, w >> 1 & 31, w >> 26

        def known(*names):
            return all(s >> ((F if n[0] == "f" else P) + int(n[1:])) & 1 for n in names)

        def small(n):
            return ("x" if n[0] == "f" else "y") + n[1:]

        def two(sign, m, n):
            if known(m, n):
                return f"{small(m)} {sign} {small(n)}"
            return f"(f32)({m} {sign} {n})"

        def factor(n):
            return n if known(n) else f"gxfp_c25({n})"

        def mul(m, n):
            return f"{small(m)} * {small(n)}" if known(m, n) else f"(f32)({m} * {factor(n)})"

        def term(k, subtract):
            return (f"-gxm_sum({k})" if k[0] in "fp" else f"-gxm_sumf({k})") if subtract else k

        def fused(m, n, k, subtract, negative):
            r = f"__builtin_fmaf({small(m)}, {small(n)}, {term(small(k), subtract)})" if known(m, n, k) else \
                f"(f32)gxm_madds({m}, {factor(n)}, {term(k, subtract)})"
            return f"gxm_minusf({r})" if negative else r

        def rounded(n):
            return small(n) if known(n) else f"(f32){n}"

        def scalar(value):
            return f"x{d} = y{d} = {value}; f{d} = p{d} = (f64)x{d};"

        def pair(m, n):
            return f"{{ const f32 u = {m}, v = {n}; x{d} = u; y{d} = v; f{d} = (f64)u; p{d} = (f64)v; }}"
        fa, fb, fc, pa, pb, pc = f"f{a}", f"f{b}", f"f{c}", f"p{a}", f"p{b}", f"p{c}"
        MADDS = {28: (True, False), 29: (False, False), 30: (True, True), 31: (False, True)}
        if op == 4:
            if x10 in (0, 32, 64, 96):
                return self.compare(w, pa if x10 & 64 else fa, pb if x10 & 64 else fb, known, small)
            unary = {40: ("gxm_minus", "gxm_minusf"), 72: ("", ""), 136: ("gxv_nabs", "-__builtin_fabsf"),
                     264: ("gxv_abs", "__builtin_fabsf")}
            if x10 in unary:
                m, n = unary[x10]
                return (f"f{d} = {m}({fb}); p{d} = {m}({pb});" + (f" x{d} = {n}({small(fb)});" if known(fb) else "") +
                        (f" y{d} = {n}({small(pb)});" if known(pb) else ""))
            merge = {528: (fa, fb), 560: (fa, pb), 592: (pa, fb), 624: (pa, pb)}
            if x10 in merge:
                m, n = merge[x10]
                code = f"const f64 u = {m}, v = {n};" + (f" const f32 i = {small(m)};" if known(m) else "") + \
                    (f" const f32 j = {small(n)};" if known(n) else "") + f" f{d} = u; p{d} = v;"
                return "{ " + code + (f" x{d} = i;" if known(m) else "") + (f" y{d} = j;" if known(n) else "") + " }"
            if x5 in (18, 20, 21):
                sign = {18: "/", 20: "-", 21: "+"}[x5]
                return pair(two(sign, fa, fb), two(sign, pa, pb))
            if x5 == 25:
                return pair(mul(fa, fc), mul(pa, pc))
            if x5 in (12, 13):
                k = pc if x5 == 13 else fc
                return pair(mul(fa, k), mul(pa, k))
            if x5 in (14, 15):
                k = pc if x5 == 15 else fc
                return pair(fused(fa, k, fb, False, False), fused(pa, k, pb, False, False))
            if x5 in MADDS:
                return pair(fused(fa, fc, fb, *MADDS[x5]), fused(pa, pc, pb, *MADDS[x5]))
            if x5 == 10:
                return pair(two("+", fa, pb), rounded(pc))
            if x5 == 11:
                return pair(rounded(fc), two("+", fa, pb))
            return None
        if op == 59:
            if x5 in (18, 20, 21):
                return scalar(two({18: "/", 20: "-", 21: "+"}[x5], fa, fb))
            if x5 == 25:
                return scalar(mul(fa, fc))
            if x5 in MADDS:
                return scalar(fused(fa, fc, fb, *MADDS[x5]))
            if x5 == 24:
                return scalar(f"(f32)gx_fres_value(ctx, {fb})")
            return None
        if x10 in (0, 32):
            return self.compare(w, fa, fb, known, small)
        if x10 in (40, 72, 136, 264):
            m, n = {40: ("gxm_minus", "gxm_minusf"), 72: ("", ""), 136: ("gxv_nabs", "-__builtin_fabsf"),
                    264: ("gxv_abs", "__builtin_fabsf")}[x10]
            return f"f{d} = {m}({fb});" + (f" x{d} = {n}({small(fb)});" if known(fb) else "")
        if x10 == 12:
            return scalar(rounded(fb))
        if x10 == 15:
            return f"f{d} = gxm_fctiwz(ctx, {fb});"
        if x5 in (18, 20, 21) and x10 != 14:
            return f"f{d} = {fa} { {18: '/', 20: '-', 21: '+'}[x5]} {fb};"
        if x5 == 25:
            return f"f{d} = {fa} * {fc};"
        if x5 in MADDS:
            subtract, negative = MADDS[x5]
            r = f"__builtin_fma({fa}, {fc}, {term(fb, subtract)})"
            return f"f{d} = gxm_minus({r});" if negative else f"f{d} = {r};"
        if x5 == 23:
            code = f"const bool k = {fa} >= -0.0; f{d} = k ? {fc} : {fb};"
            if known(fb, fc):
                return f"{{ const f32 u = {small(fc)}, v = {small(fb)}; {code} x{d} = k ? u : v; }}"
            return "{ " + code + " }"
        return None

    @staticmethod
    def compare(w, m, n, known, small):
        t, i, j = ("f32", small(m), small(n)) if known(m, n) else ("f64", m, n)
        text, _ = compare_fields(w >> 23 & 7, "i < j", "i > j", "i == j", "__builtin_isunordered(i, j)")
        return f"{{ const {t} i = {i}, j = {j}; {text} }}"

    def plain(self, f, a, o, s, hw):
        w, op, code = o.word, o.word >> 26, None
        if self.psq(w) is not None:
            code = self.paired(w, a, s, hw)
        elif memory_kind(w):
            code = self.memory(w, s, hw)
        elif op in (4, 59, 63):
            code = self.floating(w, s)
        if code is None:
            code = o.code.replace("@", f"0x{a:08X}u")
        if "GXV_MFCR" in code:
            code = code.replace("GXV_MFCR", self.mfcr(f))
        return self.timebase(code)

    def leave(self, mask, pc):
        return f"{store(mask)} ctx->downcount += dc; return {pc};"

    def tail(self, f, target, mask):
        i = self.ready.get(target)
        if i is None:
            return self.leave(mask | 1 << LR, f"0x{target:08X}u")
        leave = f"{store(mask & ~(1 << LR))} ctx->downcount += dc; "
        call = f"GXV_TAIL return gxv_table[{i}](ctx, lr);"
        if self.cycle.get(f.start, -1) == self.cycle.get(target, -2):  # a loop of jumps between functions
            return (f"{leave}if (GXV_UNLIKELY(ctx->downcount <= {self.budget} || !dolrecomp_call_enter())) "
                    f"{{ ctx->lr = lr; return 0x{target:08X}u; }} {call}")
        return leave + call

    def body(self, f, index, before, flush, known, hardware, fills, edges):
        ops, out, used = f.ops, [], set()

        def goto(a):
            used.add(a)
            return f"goto L_{a:08X};"

        def jump(a, target, mask):
            if not f.inside(target):
                return self.tail(f, target, mask)
            if target > a:
                return goto(target)
            back = flush[a][3] & before[index[target]]
            if f.idle(a):
                return self.leave(back, f"0x{target:08X}u")
            # The time slice may end here: the host's events run, and this goes on unless one of them
            # stops it. Its registers stay where they are, and in ctx for whoever looks.
            return (f"if (GXV_UNLIKELY(ctx->downcount + dc <= {self.budget})) {{ {store(back)} "
                    f"ctx->downcount += dc; dc = 0; const u32 pc = gxv_host.advance(ctx, 0x{target:08X}u); "
                    f"if (pc != 0u) return pc; }} {goto(target)}")

        for i, b in enumerate(f.blocks):
            out.append((b[0], None))
            for a in b:
                o, main = ops[a], flush[a][0]
                charge = f.charges.get(a)
                line = f"dc -= {charge}; " if charge else ""
                line += self.fill(fills[a], known[a])
                if a == b[-1] and not self.leaves(f, o):
                    line += self.fill(edges[i], known[a])
                if o.kind == PLAIN:
                    line += self.plain(f, a, o, known[a], hardware.get(a, False))
                    line += self.stop(o, a, main)
                    if not f.inside(a + 4):
                        line += " " + self.tail(f, a + 4, main)
                elif o.kind == INTERPRET:
                    line += self.leave(main | 1 << LR, f"0x{a:08X}u")
                elif o.kind == JUMP:
                    line += jump(a, o.target, main)
                elif o.kind == COND:
                    pre, c = self.condition(o)
                    line += f"{pre}if ({c}) {{ {jump(a, o.target, main)} }}"
                    if not f.inside(a + 4):
                        line += " " + self.tail(f, a + 4, main)
                elif o.kind == RET:
                    pre, c = self.condition(o)
                    text = ""
                    if f.local_returns:
                        cases = " ".join(f"case 0x{t:08X}u: {goto(t)}" for t in f.local_returns if t in index)
                        text = f"if (ctx->downcount + dc > {self.budget}) switch (lr) {{ {cases} default: break; }} "
                    text += self.leave(main, "lr")
                    line += f"{pre}{text}" if c == "true" else f"{pre}if ({c}) {{ {text} }}"
                elif o.kind == CALL and f.inside(o.target):
                    line += f"lr = 0x{a + 4:08X}u; {jump(a, o.target, main)}"
                elif o.kind == CALL or o.kind == ICALL:
                    line += f"{store(main)} ctx->downcount += dc; dc = 0; "
                    back = f"0x{a + 4:08X}u"
                    if o.kind == ICALL:
                        call = f"gxv_call_indirect(ctx, {back}, {'lr' if o.use >> LR & 1 else 'ctr'})"
                    elif o.target not in self.ready:
                        out.append((None, line + f"ctx->lr = {back}; return 0x{o.target:08X}u;"))
                        continue
                    else:
                        call = f"gxv_table[{self.ready[o.target]}](ctx, {back})"
                        if self.cycle.get(f.start, -1) == self.cycle.get(o.target, -2):
                            line += (f"if (GXV_UNLIKELY(!dolrecomp_call_enter())) {{ ctx->lr = {back}; "
                                     f"return 0x{o.target:08X}u; }} ")
                    line += f"{{ const u32 pc = {call}; if (GXV_UNLIKELY(pc != {back})) return pc; }} lr = {back}; "
                    if not f.inside(a + 4):
                        line += self.tail(f, a + 4, 0)
                    else:
                        line += self.fill(edges[i], self.step(f, o, 0, known[a])[1])
                elif o.kind == IJUMP:
                    cases = " ".join(f"case 0x{t:08X}u: {jump(a, t, main)}" for t in f.jump_table if t in index)
                    if cases:
                        line += f"switch (ctr) {{ {cases} default: break; }} "
                    line += f"{store(main & ~(1 << LR))} ctx->downcount += dc; return gxv_call_indirect(ctx, lr, ctr);"
                out.append((None, line))
        entry = ""
        tests = ["!(ctx->msr & PPC_MSR_FP)"] * self.floats + ["ctx->gqr[0] != 0u"] * self.quantizer0
        if tests:
            entry = f"    if (GXV_UNLIKELY({' || '.join(tests)})) GXV_TAIL return checked_{f.start:08X}(ctx, lr);\n"
        if edges[None]:
            entry += f"    {self.fill(edges[None], 0)}\n"
        if f.blocks[0][0] != f.start:
            entry += f"    {goto(f.start)}\n"
        code = entry + "".join((f"L_{a:08X}:;\n" if a in used else "") if a is not None else f"    {t}\n" for a, t in out)
        return self.declare(code, tests, f.start)

    @staticmethod
    def declare(code, tests, start):
        names = set(re.findall(r"\b(?:[rfpcxy]\d+|ca|ctr)\b", re.sub(r"ctx->\w+", "", code)))
        groups = {"u32": [], "f64": [], "f32": [], "bool": []}
        for n in sorted(names, key=lambda n: (n[0], len(n), n)):
            if n[1:].isdigit() and int(n[1:]) > 31:
                continue
            t = "u32" if n == "ctr" or n[0] == "r" else "bool" if n[0] == "c" else "f64" if n[0] in "fp" else "f32"
            groups[t].append(n)
        zero = {"u32": "0", "f64": "0.0", "f32": "0.0f", "bool": "false"}
        head = f"GXV_CC u32 checked_{start:08X}(CPUState* ctx, u32 lr);\n" if tests else ""
        head += f"GXV_CC u32 fast_{start:08X}(DOLRECOMP_CONTEXT ctx, u32 lr) {{\n"
        for t, l in groups.items():
            if l:
                head += f"    {t} " + ", ".join(f"{n} = {zero[t]}" for n in l) + ";\n"
        return head + "    s64 dc = 0;\n" + code + "}\n\n"


HEADER = """
/* DolphinXR (locals.py). */
#define GXV_SO ((ctx->xer >> 31) != 0u)
#define GXV_FP(ctx) (((ctx)->msr & PPC_MSR_FP) != 0u || !g_ppc_lazy_fp_enabled)
#define GXV_READY(i) (dolrecomp_chunk_states[i] == 1u)
extern const u8* dolrecomp_chunk_states;
#include "core/cpu_direct.h"
#define GXV_TAIL __attribute__((musttail))
"""

TABLES = """// The functions of both copies, by chunk (locals.py).
#include "../generated.h"

"""


def write_tables(path, starts, fast):
    """The tables behind gxv_table: what runs for each chunk, as the host sets it."""
    out = [TABLES]
    for a in starts:
        out.append(f"void func_{a:08X}(CPUState* ctx);\n")
        if a in fast:
            out.append(f"GXV_CC u32 fast_{a:08X}(CPUState* ctx, u32 lr);\n")
        out.append(f"GXV_COLD GXV_CC u32 checked_{a:08X}(CPUState* ctx, u32 lr) "
                   f"{{ ctx->lr = lr; ctx->pc = 0x{a:08X}u; func_{a:08X}(ctx); return ctx->pc; }}\n"
                   f"GXV_COLD static GXV_CC u32 absent_{a:08X}(CPUState* ctx, u32 lr) "
                   f"{{ ctx->lr = lr; return 0x{a:08X}u; }}\n")
    for table, names in (("gxv_table", "absent_"), ("static const s_fast", "fast_"), ("static const s_checked", "checked_"),
                         ("static const s_absent", "absent_")):
        kind, _, label = table.rpartition(" ")
        out.append(f"{'static ' if kind else ''}gxv_fn {'const ' if kind else ''}{label}[] = {{\n")
        out += [f"    {names}{a:08X},\n" if names != "fast_" or a in fast else "    0,\n" for a in starts]
        out.append("};\n")
    out.append(f"const u32 gxv_table_size = {len(starts)}u;\n"
               f"const u32 gxv_first_start = 0x{starts[0]:08X}u, gxv_last_start = 0x{starts[-1]:08X}u;\n"
               "gxv_fn const* const gxv_fast = s_fast;\ngxv_fn const* const gxv_checked = s_checked;\n"
               "gxv_fn const* const gxv_absent = s_absent;\n")
    Path(path).write_text("".join(out), encoding="utf-8", newline="\n")


def write_file(args):
    path, image, words, writer = args
    functions = read_file((path, image, words))
    out, called, fast = [], set(), []
    quick = None if writer.exact else Fast(writer.live_in, writer.live_out, writer.any_in, writer.ready, writer.cycle)
    for f in functions:
        text = quick.write(f) if quick else None
        if text:
            out.append(text)
            fast.append(f.start)
        out.append(writer.write(f))
        called |= writer.called
    declarations = "".join(f"void func_{t:08X}(DOLRECOMP_CONTEXT ctx);\n" for t in sorted(called))
    Path(path).write_text("// DolRecomp output, rewritten by locals.py\n#include \"../generated.h\"\n\n" +
                          declarations + "\n" + "".join(out), encoding="utf-8", newline="\n")
    kinds = {}
    for f in functions:
        for a in f.order:
            k = f.ops[a].kind
            kinds[k] = kinds.get(k, 0) + 1
    return kinds, sum(len(f.entries) for f in functions), fast


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--generated", type=Path, action="append", required=True)
    parser.add_argument("--rel", type=Path, help="the REL of the tree that has a rel_layout.txt")
    parser.add_argument("--jobs", type=int)
    parser.add_argument("--exact", action="store_true",
                        help="write every changed register back, read or not (for STATICRECOMP_LOCKSTEP)")
    args = parser.parse_args()
    began = time.time()
    Function.exact = args.exact
    work, trees, words, starts = [], [], set(), []
    for tree in args.generated:
        header = (tree / "generated.h").read_text(encoding="utf-8")
        if "DOLRECOMP_CONTEXT" not in header:
            sys.exit("locals.py: run entries.py first")
        if "GXV_READY" in header:
            print("locals.py: already done")
            return 0
        image = tree / "rel_image.dol"
        image = image if image.exists() else tree / "main.dol"
        layout = tree / "rel_layout.txt"
        if layout.exists():
            if not args.rel:
                sys.exit("locals.py: --rel is needed: its data has the jump tables")
            words |= rel_words(args.rel.read_bytes(), layout.read_text())
        work += [(str(f), str(image)) for f in sorted((tree / "chunks").glob("*.c"))]
        words |= image_words(image.read_bytes())
        starts += [int(a, 16) for a in re.findall(r"^void func_([0-9A-F]{8})\(DOLRECOMP_CONTEXT ctx\);", header, re.M)]
        trees.append((tree, header))
    # The chunk order of gen_module_tables.py.
    ready = {a: i for i, a in enumerate(sorted(starts))}
    ordered = sorted(starts)
    words = sorted(w for w in words if not w & 3 and ordered[0] <= w < ordered[-1] + 0x10000)
    # Each file gets the words from its start (its name) to the next file's.
    first = sorted(int(re.search(r"_([0-9A-F]{8})\.c$", path)[1], 16) for path, _ in work) + [M32]
    for i, (path, image) in enumerate(work):
        at = int(re.search(r"_([0-9A-F]{8})\.c$", path)[1], 16)
        work[i] = (path, image, words[bisect.bisect_left(words, at):
                                      bisect.bisect_left(words, first[bisect.bisect_right(first, at)])])
    with ProcessPoolExecutor(args.jobs, initializer=setattr, initargs=(Function, "exact", args.exact)) as pool:
        functions = sorted(f for part in pool.map(summarize, work, chunksize=4) for f in part)
        live_in, live_out = solve(functions, args.exact)
        writer = Writer(live_in, live_out, ALL if args.exact else ANY_IN, ready, cycles(functions))
        kinds, entries, fast = {}, 0, set()
        for counts, n, quick in pool.map(write_file, [w + (writer,) for w in work], chunksize=4):
            entries += n
            fast.update(quick)
            for k, c in counts.items():
                kinds[k] = kinds.get(k, 0) + c
    names = "plain cond jump ret call icall ijump tail opaque stop interpret".split()
    print(f"locals.py: {len(functions)} functions, {entries} entry points; " + ", ".join(f"{names[k]} {c}" for k, c in sorted(kinds.items())))
    if not args.exact:
        print(f"locals.py: {len(fast)} functions have a fast copy")
        write_tables(trees[0][0] / "chunks" / "gxv_tables.c", ordered, fast)
    for tree, header in trees:
        header = header.replace("#ifndef DOLRECOMP_C_LOOP_CYCLE_BUDGET\n", HEADER.lstrip("\n") +
                                "\n#ifndef DOLRECOMP_C_LOOP_CYCLE_BUDGET\n", 1)
        (tree / "generated.h").write_text(header, encoding="utf-8", newline="\n")
    print(f"locals.py: done in {time.time() - began:.1f} s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
