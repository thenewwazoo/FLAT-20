#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Basic-block instruction counting for arm64 (Apple clang) assembly: tools/blockcount's counter.

  instrument.py IN.s OUT.s META.json [--mode count|none] [--root _app_audio ...] [--all]

Reads the compiler's assembly (clang -S, best with -g: the .loc lines say which source line each instruction is),
finds the basic blocks of every function reachable from the roots (calls, tail calls and addresses taken, through
the call graph in the file; --all: every function), and puts at the head of each a counter update:

    stp  x16, x17, [sp, #-144]!          ; sp down 144 first: below Darwin's 128-byte red zone, 16-aligned
    adrp x16, ___bc_cnt@PAGE
    add  x16, x16, ___bc_cnt@PAGEOFF
    ldr  x17, [x16]                      ; ___bc_cnt[0]: every instruction of the original program run so far
    add  x17, x17, #N                    ;   (N: the block's own instructions, the counter's not counted)
    str  x17, [x16]
   [add  x16, x16, #H, lsl #12]          ; (block numbers past 4095)
    ldr  x17, [x16, #L]                  ; ___bc_cnt[k]: how often block k has run
    add  x17, x17, #1
    str  x17, [x16, #L]
    ldp  x16, x17, [sp], #144

No instruction there writes NZCV (add, not adds; loads and stores never do), so the flags pass through untouched; x16
and x17 are put back as they were; nothing at or above the incoming sp - 128 (a leaf's red zone) is written. A tbz /
tbnz (+-32 KB) is rewritten as the opposite test around a b (+-128 MB), as the counters make functions longer; the
extra b is not counted (it is not the compiler's). .loh hints (the linker's adrp rewrites) are dropped: they name
instructions by label, and a counter may sit between. --mode none: the file as it was, with the same symbols
(___bc_cnt with no blocks), so a build of it links with the same driver.

META.json: for each block its function, its instructions, the source lines they come from and the lines they were
inlined at (the outermost: the line of the compiled function that called the inlined code); the files; the calls
from counted code to code that is not counted (libc's bzero, memcpy ...), which the counts leave out."""
import argparse, json, re, sys

COND = re.compile(r"^(b\.\w+|cbn?z|tbn?z)$")
UNCOND = {"b", "br", "ret", "braa", "brab", "braaz", "brabz", "retaa", "retab"}
BRANCHES = COND.pattern  # (for the reader)
LABEL = re.compile(r"^([A-Za-z_.$][\w.$]*):")
SKIP_LOCAL = re.compile(r"^(Lloh|Ltmp|Lfunc_begin|Lfunc_end|Lcfi)")


def is_text_section(args):
    a = args.replace(" ", "")
    return a.startswith("__TEXT,__text")


def split_insn(s):
    """an instruction line (stripped, comment off) -> (mnemonic, operand string)"""
    parts = s.split(None, 1)
    return parts[0].lower(), parts[1] if len(parts) > 1 else ""


def parse(lines):
    """-> functions: name -> dict(start, end, ...); per line its kind"""
    section_text = False
    funcs, order, cur = {}, [], None
    kinds = []                                       # per line: ("insn", mn, ops) / ("label", name) / ("dir", word) / None
    for i, raw in enumerate(lines):
        s = raw.split(";", 1)[0].strip() if not raw.lstrip().startswith(".") else raw.strip()
        if raw.lstrip().startswith((".ascii", ".asciz")):
            s = raw.strip()
        if not s:
            kinds.append(None); continue
        if s.startswith("."):
            w = s.split(None, 1)
            d = w[0]
            if d == ".section":
                section_text = is_text_section(w[1] if len(w) > 1 else "")
                if not section_text: cur = None
            elif d == ".text":
                section_text = True
            elif d in (".data", ".const", ".cstring", ".literal4", ".literal8", ".literal16", ".zerofill", ".bss"):
                section_text = False; cur = None
            kinds.append(("dir", d, s)); continue
        m = LABEL.match(s)
        if m:
            name = m.group(1)
            kinds.append(("label", name))
            if section_text and name.startswith("_"):
                cur = name
                funcs[cur] = {"start": i, "end": i}
                order.append(cur)
            continue
        if section_text and cur:
            mn, ops = split_insn(s)
            kinds.append(("insn", mn, ops))
            funcs[cur]["end"] = i
        else:
            kinds.append(("other", s))
    return funcs, order, kinds


def branch_target(mn, ops):
    """the label a branch goes to (or None: a register)"""
    if mn in ("b", "bl") or mn.startswith("b."):
        t = ops.strip()
    elif mn in ("cbz", "cbnz"):
        t = ops.split(",")[-1].strip()
    elif mn in ("tbz", "tbnz"):
        t = ops.split(",")[-1].strip()
    else:
        return None
    return t if re.match(r"^[A-Za-z_.$][\w.$]*$", t) else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src"); ap.add_argument("dst"); ap.add_argument("meta")
    ap.add_argument("--mode", choices=("count", "none"), default="count")
    ap.add_argument("--root", action="append", default=None)
    ap.add_argument("--all", action="store_true")
    a = ap.parse_args()
    lines = open(a.src, encoding="latin-1").read().split("\n")
    funcs, order, kinds = parse(lines)
    files = {}
    for raw in lines:
        m = re.match(r'^\s*\.file\s+(\d+)\s+"([^"]*)"(?:\s+"([^"]*)")?', raw)
        if m:
            d, f = m.group(2), m.group(3)
            files[int(m.group(1))] = (d + "/" + f) if f and not f.startswith("/") else (f or d)

    # the call graph: bl / b to a function, an address taken (adrp/add of a function's symbol), from the roots
    refs = {f: set() for f in funcs}
    for f, r in funcs.items():
        for i in range(r["start"], r["end"] + 1):
            k = kinds[i]
            if k and k[0] == "insn":
                for sym in re.findall(r"\b(_[A-Za-z_]\w*)", k[2]):
                    refs[f].add(sym)
    if a.all:
        counted = set(funcs)
    else:
        roots = a.root or ["_app_audio"]
        for r in roots:
            if r not in funcs: sys.exit("instrument.py: no function %s in %s" % (r, a.src))
        counted, todo = set(), list(roots)
        while todo:
            f = todo.pop()
            if f in counted: continue
            counted.add(f)
            todo += [g for g in refs[f] if g in funcs and g not in counted]
    external = sorted({s for f in counted for s in refs[f] if s not in funcs and re.match(r"^_[a-z_]\w*$", s)
                       and any(k and k[0] == "insn" and k[1] in ("bl", "b") and branch_target(k[1], k[2]) == s
                               for k in (kinds[i] for i in range(funcs[f]["start"], funcs[f]["end"] + 1)))})

    # labels some branch (or data: a jump table) goes to
    targets = set()
    for i, k in enumerate(kinds):
        if k and k[0] == "insn":
            t = branch_target(k[1], k[2])
            if t: targets.add(t)
        elif k and k[0] == "dir" and k[1] in (".long", ".quad", ".short", ".byte"):
            targets.update(re.findall(r"\b(L[\w$]+)", k[2]))
    jt = [i for i, k in enumerate(kinds) if k and k[0] == "dir" and k[1] in (".byte", ".short") and "LBB" in k[2]]
    if jt and a.mode == "count":
        print("instrument.py: compact jump tables (line %d ...): their offsets may not fit once counters go in; "
              "build with -mllvm -aarch64-enable-compress-jump-tables=false" % (jt[0] + 1), file=sys.stderr)

    blocks = []                                      # dict(fn, n, lines {(file, line): count}, at: line index)
    heads = {}                                       # line index -> block number (1-based)
    loc = (0, 0)
    for f in order:
        if f not in counted: continue
        r = funcs[f]
        pending, bb, loc, site = True, None, (0, 0), ("?", 0)
        for i in range(r["start"], r["end"] + 1):
            k = kinds[i]
            if not k: continue
            if k[0] == "dir":
                m = re.match(r"^\.loc\s+(\d+)\s+(\d+)", k[2])
                if m and int(m.group(2)):            # (line 0, code the compiler made that no line owns: spills,
                    loc = (int(m.group(1)), int(m.group(2)))   # moves: the last line before it keeps it)
                    # the call site: clang's comment gives the inlining chain (file:line:col @[ caller @[ ... ] ]): the
                    # last is the line in the compiled function the inlined code was called from
                    chain = re.findall(r"([\w./+-]+):(\d+):\d+", k[2].split(";", 1)[1] if ";" in k[2] else "")
                    site = (chain[-1][0], int(chain[-1][1])) if chain else (files.get(loc[0], "?"), loc[1])
                continue
            if k[0] == "label":
                if i == r["start"] or k[1] in targets or k[1].startswith("LBB") or not SKIP_LOCAL.match(k[1]) and k[1] != f:
                    pending = True
                continue
            if k[0] != "insn": continue
            if pending:
                bb = {"fn": f, "n": 0, "lines": {}, "sites": {}, "at": i}
                blocks.append(bb)
                heads[i] = len(blocks)
                pending = False
            bb["n"] += 1
            bb["lines"][loc] = bb["lines"].get(loc, 0) + 1
            bb["sites"][site] = bb["sites"].get(site, 0) + 1
            mn = k[1]
            if COND.match(mn) or mn in UNCOND:
                pending = True

    out = []
    nskip = 0
    for i, raw in enumerate(lines):
        k = kinds[i]
        if a.mode == "count":
            if k and k[0] == "dir" and k[1] == ".loh":
                continue
            if k and k[0] == "dir" and k[1] == ".subsections_via_symbols":
                out += symbols(blocks, a.mode)
            if i in heads:
                b = heads[i]
                n = blocks[b - 1]["n"]
                off = 8 * b
                hi, lo = off >> 12, off & 4095
                seq = ["\tstp\tx16, x17, [sp, #-144]!", "\tadrp\tx16, ___bc_cnt@PAGE", "\tadd\tx16, x16, ___bc_cnt@PAGEOFF",
                       "\tldr\tx17, [x16]"]
                if n >= 4096: seq.append("\tadd\tx17, x17, #%d, lsl #12" % (n >> 12))
                if n & 4095: seq.append("\tadd\tx17, x17, #%d" % (n & 4095))
                seq.append("\tstr\tx17, [x16]")
                if hi: seq.append("\tadd\tx16, x16, #%d, lsl #12" % hi)
                seq += ["\tldr\tx17, [x16, #%d]" % lo, "\tadd\tx17, x17, #1", "\tstr\tx17, [x16, #%d]" % lo,
                        "\tldp\tx16, x17, [sp], #144"]
                out += ["\t; ---- blockcount: block %d, %d instructions" % (b, n)] + seq
            if k and k[0] == "insn" and k[1] in ("tbz", "tbnz") and in_counted(i, funcs, counted):
                ops = [x.strip() for x in k[2].split(",")]
                nskip += 1
                inv = "tbnz" if k[1] == "tbz" else "tbz"
                out += ["\t%s\t%s, %s, Lbc_skip%d" % (inv, ops[0], ops[1], nskip), "\tb\t%s" % ops[2], "Lbc_skip%d:" % nskip]
                continue
        else:
            if k and k[0] == "dir" and k[1] == ".subsections_via_symbols":
                out += symbols([], a.mode)
        out.append(raw)
    if not any(k and k[0] == "dir" and k[1] == ".subsections_via_symbols" for k in kinds):
        out += symbols(blocks if a.mode == "count" else [], a.mode)
    open(a.dst, "w", encoding="latin-1").write("\n".join(out))
    meta = {"mode": a.mode, "files": {str(k): v for k, v in files.items()},
            "counted": sorted(counted), "external_calls": external,
            "blocks": [{"fn": b["fn"], "n": b["n"], "asm_line": b["at"] + 1,
                        "lines": [[fi, ln, c] for (fi, ln), c in sorted(b["lines"].items())],
                        "sites": [[fi, ln, c] for (fi, ln), c in sorted(b["sites"].items())]} for b in blocks]
                      if a.mode == "count" else []}
    json.dump(meta, open(a.meta, "w"))
    if a.mode == "count":
        print("instrument.py: %d functions counted, %d blocks, %d instructions; calls out of counted code: %s"
              % (len(counted), len(blocks), sum(b["n"] for b in blocks), ", ".join(external) or "none"))


def in_counted(i, funcs, counted):
    for f in counted:
        if funcs[f]["start"] <= i <= funcs[f]["end"]: return True
    return False


def symbols(blocks, mode):
    n = len(blocks)
    o = ["", "\t; ---- blockcount: ___bc_cnt[0] the instructions run, [k] block k's runs; ___bc_ninstr[k] its length",
         "\t.globl\t___bc_cnt", "\t.zerofill\t__DATA,__bss,___bc_cnt,%d,3" % (8 * (n + 1)),
         "\t.section\t__TEXT,__const", "\t.globl\t___bc_nbb", "\t.p2align\t2", "___bc_nbb:", "\t.long\t%d" % n,
         "\t.globl\t___bc_ninstr", "\t.p2align\t2", "___bc_ninstr:", "\t.long\t0"]
    for i in range(0, n, 16):
        o.append("\t.long\t" + ", ".join(str(b["n"]) for b in blocks[i:i + 16]))
    o.append("")
    return o


if __name__ == "__main__":
    main()
