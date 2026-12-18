#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The engine's cost per 256-frame block, in instructions retired on this Mac (arm64), scenario by scenario: the
firmware's own app_audio (tests/host.c's build of flat20.c), called as the FM-1's audio interrupt calls it, with a
counter in every basic block of the code it runs. tools/blockcount/README.md says how it works and what it is good for.

  run.py                         every scenario in tools/blockcount/scenarios/*.ini (= --all)
  run.py --scenario held         the scenarios whose name has this in it (a section name, a patch, "+mod" ...)
  run.py --list                  the scenarios, expanded (nothing run)
  run.py --breakdown NAME        what the costliest block of scenario NAME spends that its cheapest does not: by C
                                 function (inlined code goes to the function it is written in) and by source line
  run.py --compare A:B C:D       the same between block B of scenario A and block D of scenario C
  run.py --selftest              the counter checked: known counts, the plain and the counted code agree
  --seconds S                    override every scenario's length
  --jobs N                       scenarios run at once (default: the CPUs)
  --no-check                     skip the plain (uncounted) build's run: by default each scenario also runs without
                                 the counter, and its sound must be the counted run's, bit for bit
  --top N                        lines in a breakdown (default 25)
  --limit N                      fail (exit 1) if any scenario's costliest block takes more than N instructions
                                 (tests/run_tests.sh: the budget's limit, from the device calibration in README.md)

Out: build/blockcount/out/NAME.counts (block, instructions; blocks numbered from the end of the warm-up, which is
-N .. -1, marked w), .dump (the per-basic-block runs of the lowest and highest block), build/blockcount/summary.txt
(the table, printed too). The device estimate: the FM-1's costliest block, % of the 5800 us budget, 21.3 + 81.1 per
million host instructions of the costliest block here (a line through 32 measured pairs, within -11 .. +7 points of
it: README.md): an ESTIMATE, not a measurement."""
import argparse, concurrent.futures as cf, configparser, glob, json, math, os, re, shlex, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fm1_patch as fp          # noqa: E402  (the knobs' and jacks' names -> the patch's bytes)
import fm1_cpu as fc            # noqa: E402  (BUILTIN: the torture patches; INIT; SPARE and repatch_sets)

BUILD = os.path.join(ROOT, "build", "blockcount")
OUT = os.path.join(BUILD, "out")
FS = 44100
BLOCK = 256
CALL = 32
# the FM-1's costliest block, % of the budget, from the costliest block's count here: a straight line through 32 pairs
# (the torture patches WORST, DFAM KICK, CRAZY, CRAZY 2, plain and modulated, no key / held / repatch / retrigger;
# tools/fm1_cpu.py on the FM-1, 2026-12-15): within -11 .. +7 points of it (an estimate, not a measurement)
EST_A, EST_B = 21.3, 81.1
CC = os.environ.get("CC", "cc")
# as the FM-1's build compiles flat20.c (tools/build.py: -Os -fno-builtin -ffp-contract=off), less what is the chip's;
# no stack protector (the chip's build has none); -g only for the source lines (it does not change the code: --selftest)
CFLAGS = os.environ.get("BC_CFLAGS", "-Os -ffp-contract=off -fno-builtin -fno-stack-protector").split()
HOSTFLAGS = ["-DDINGHY_HOST", '-DAPP_VER="bc"', "-Wall", "-Wno-unused-function", "-Wno-initializer-overrides",
             "-I" + os.path.join(ROOT, "firmware/hal"), "-I" + os.path.join(ROOT, "firmware/src"),
             "-I" + os.path.join(ROOT, "firmware/gen")]

# the modulated form of a patch: the MG and the EGs on every modulation input, fast (the "recompute only when the
# input moves" caches then recompute all the time: FM's exponential, the cutoffs, the VCA's base current ...)
MODULATED = {"frequency modulation mg": "5", "frequency modulation eg1": "5", "highpass mg": "5", "highpass eg2": "5",
             "lowpass mg": "5", "lowpass eg2": "5", "modulation generator frequency": "10",
             "modulation generator wave form": "5", "eg 1 delay": "0", "eg 1 attack": "0.5", "eg 1 release": "1",
             "eg 2 hold": "0", "eg 2 attack": "0.5", "eg 2 decay": "1", "eg 2 sustain": "5", "eg 2 release": "1"}

# the scope as each page sets it (flat20.c SCOPE[], scope_trig): its two sources (ms20.h: an output SRC_*, or
# MS_SCOPE_MIX / _HP / _LP, numbered on from MS_NSRC) and the VCO it holds still by
_S = fp.SRCS.index
SCOPE = {"off": (0, 0, 0), "vco1": (_S("VCO 1 *"), 0, 1), "vco2": (_S("VCO 2 *"), 0, 2), "mix": (fp.NSRC, 0, 1),
         "hp": (fp.NSRC + 1, fp.NSRC, 1), "lp": (fp.NSRC + 2, fp.NSRC + 1, 1), "esp": (_S("BAND PASS OUT"), 0, 0)}


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        sys.exit("run.py: %s failed:\n%s%s" % (" ".join(cmd[:3]) + " ...", r.stdout, r.stderr))
    return r


# ---- the build: engine.c -> assembly -> counted (and plain) -> linked with the driver
def newest(paths):
    return max(os.path.getmtime(p) for p in paths)


def build(force=False):
    os.makedirs(BUILD, exist_ok=True)
    srcs = [os.path.join(HERE, f) for f in ("engine.c", "driver.c", "instrument.py", "run.py")]
    srcs += [p for d in ("firmware/src", "firmware/hal", "firmware/gen") for p in glob.glob(os.path.join(ROOT, d, "*"))
             if os.path.isfile(p)]
    srcs.append(os.path.join(ROOT, "tests", "host.c"))   # (platform.c includes it on the host: it is built in too)
    stamp = os.path.join(BUILD, "stamp")
    key = " ".join(CFLAGS) + " | " + CC
    bins = [os.path.join(BUILD, b) for b in ("bc_count", "bc_plain")]
    if not force and all(os.path.exists(b) for b in bins) and os.path.exists(stamp) and \
            open(stamp).read() == key and os.path.getmtime(stamp) >= newest(srcs):
        return
    s = os.path.join(BUILD, "engine.s")
    run([CC, *CFLAGS, "-g", "-S", *HOSTFLAGS, "-o", s, os.path.join(HERE, "engine.c")], cwd=ROOT)
    for mode, tag in (("count", "count"), ("none", "plain")):
        r = run([sys.executable, os.path.join(HERE, "instrument.py"), s, os.path.join(BUILD, "engine_%s.s" % tag),
                 os.path.join(BUILD, "meta_%s.json" % tag), "--mode", mode])
        if r.stdout.strip(): print(r.stdout.strip())
        run([CC, "-c", "-w", "-o", os.path.join(BUILD, "engine_%s.o" % tag), os.path.join(BUILD, "engine_%s.s" % tag)])
    run([CC, "-O2", "-Wall", "-Wno-unused-function", "-I" + os.path.join(ROOT, "firmware/src"), "-c",
         "-o", os.path.join(BUILD, "driver.o"), os.path.join(HERE, "driver.c")])
    for tag in ("count", "plain"):
        run([CC, "-o", os.path.join(BUILD, "bc_" + tag), os.path.join(BUILD, "driver.o"),
             os.path.join(BUILD, "engine_%s.o" % tag)])
    open(stamp, "w").write(key)


# ---- patches: fm1_cpu.py's BUILTIN, tools/torture/*.json, [patch NAME] sections of the scenario files (load_scenarios)
def kv(text):
    """'a knob = 5, another = SAW' -> [(name, value)]"""
    out = []
    for part in re.split(r"[,\n]", text):
        if part.strip():
            k, sep, v = part.partition("=")
            if not sep: raise ValueError("%r: say KNOB = VALUE" % part.strip())
            out.append((k.strip(), v.strip()))
    return out


def cable_list(text):
    """'A > B; C > D' -> [(A, B)] (names as fm1_patch.py takes them)"""
    out = []
    for part in re.split(r"[;\n]", text):
        if part.strip():
            a, sep, b = part.replace("->", ">").partition(">")
            if not sep: raise ValueError("%r: say FROM > TO" % part.strip())
            out.append((a.strip(), b.strip()))
    return out


def patch_bytes(spec, overlay=(), extra=(), replace=None, volume=None):
    """-> (knobs {i: n sixteenths} for all 36, cables [(a, b)] jack ids): fm1_cpu.build's, VOLUME as the patch has it
    (fm1_cpu.py measures at 0: --set volume=0 / volume = 0 for that)"""
    _, knobs, cab = fc.build(spec)
    vk = fp.knob_index("volume")
    k2, _ = fp.from_json({"knobs": spec.get("knobs", {})})
    knobs[vk] = k2.get(vk, fp.to_knob(vk, fc.INIT["volume"]))
    for k, v in overlay:
        knobs[fp.knob_index(k)] = fp.to_knob(fp.knob_index(k), v)
    if volume is not None:
        knobs[vk] = fp.to_knob(vk, volume)
    if replace is not None:
        cab = [(fp.jack_id(a), fp.jack_id(b)) for a, b in replace]
    cab = list(cab)
    for a, b in extra:                                # (each that has its jacks free and a slot, as fm1_cpu's SPARE)
        c = (fp.jack_id(a), fp.jack_id(b))
        if len(cab) < fp.NCABLE and not set(c) & {j for x in cab for j in x}:
            cab.append(c)
    fp.check_cables(cab)
    return knobs, cab


def cable_words(cab):
    c = list(cab) + [(0, 0)] * (fp.NCABLE - len(cab))
    return " ".join("%d %d" % ab for ab in c)


# ---- scenarios
class Scenario:
    def __init__(self, name, section, patch, knobs, cab, actions, seconds, warm, scope):
        self.name, self.section, self.patch, self.knobs, self.cab = name, section, patch, knobs, cab
        self.actions, self.seconds, self.warm, self.scope = actions, seconds, warm, scope

    def events(self, dumps=()):
        nb = int(math.ceil(self.seconds * FS / BLOCK))
        wb = int(math.ceil(self.warm * FS / BLOCK))
        lines = ["# %s" % self.name, "blocks %d" % (wb + nb), "warm %d" % wb,
                 "patch %s %s %s" % (" ".join(str(self.knobs[i] // fp.FINE) for i in range(fp.NPARAM)),
                                     " ".join(str(self.knobs[i] % fp.FINE) for i in range(fp.NPARAM)),
                                     cable_words(self.cab))]
        lines += ["dump %d" % d for d in dumps]
        ev = []                                       # (t ms after the warm-up, order, op)
        page, _, div = self.scope.partition(" ")
        a, b, t = SCOPE[page]
        if page != "off":                             # (after the first call: its ms20_init clears the engine's state)
            lines.append("@1 scope %d %d %d %d" % (a, b, t, int(div or 4)))
        end = self.seconds * 1000.0
        for act in self.actions:
            ev += expand(act, end, self.cab)
        ev.sort(key=lambda e: (e[0], e[1]))
        for tm, _, op in ev:
            frame = wb * BLOCK + tm * FS / 1000.0
            call = max(0, int(math.ceil(frame / CALL - 1e-9)))
            if call < (wb + nb) * (BLOCK // CALL):
                lines.append("@%d %s" % (call, op))
        return "\n".join(lines) + "\n"


def nums(words, key, default=None, conv=float):
    if key in words:
        i = words.index(key)
        return conv(words[i + 1])
    return default


def times(every, end, start=0.0):
    t = start
    while t < end:
        yield t
        t += every


def expand(act, end, cab):
    """an action line -> events (t ms, order, driver op). Times run from the end of the warm-up."""
    w = shlex.split(act)
    if not w: return []
    v, ev = w[0], []
    on = lambda t, n: ev.append((t, 1, "midi 144 %d 100" % n))
    off = lambda t, n: ev.append((t, 0, "midi 128 %d 0" % n))
    if v == "hold":                                  # hold NOTE: down from the start, never let go
        on(0.0, int(w[1]))
    elif v in ("notes", "retrig"):                   # notes N.. every MS [len MS]; retrig N every MS [len MS]
        ns = [int(x) for x in w[1:w.index("every")]]
        every = nums(w, "every")
        ln = nums(w, "len", every / 2)
        for k, t in enumerate(times(every, end)):
            n = ns[k % len(ns)]
            on(t, n)
            off(t + ln, n)
    elif v == "legato":                              # legato N.. every MS overlap MS: each key down before the last is up
        ns = [int(x) for x in w[1:w.index("every")]]
        every, ov = nums(w, "every"), nums(w, "overlap", 20.0)
        for k, t in enumerate(times(every, end)):
            on(t, ns[k % len(ns)])
            off(t + every + ov, ns[k % len(ns)])
    elif v == "sweep":                               # sweep KNOB, KNOB.. period MS [step MS]: CC 16+ up and down, each
        names = [x.strip() for x in " ".join(w[1:w.index("period")]).split(",") if x.strip()]   # a phase of its own
        period, step = nums(w, "period"), nums(w, "step", 10.0)
        for j, name in enumerate(names):
            i = fp.knob_index(name)
            last = None
            for t in times(step, end):
                ph = ((t / period) + j / max(1, len(names))) % 1.0
                val = int(round(127 * (2 * ph if ph < 0.5 else 2 - 2 * ph)))
                if val != last:
                    ev.append((t, 2, "midi 176 %d %d" % (16 + i, val)))
                    last = val
    elif v == "wheel":                               # wheel period MS [step MS]: the bender up and down (-5 .. +5 V)
        period, step = nums(w, "period"), nums(w, "step", 10.0)
        for t in times(step, end):
            ph = (t / period) % 1.0
            x = int(round(16383 * (2 * ph if ph < 0.5 else 2 - 2 * ph)))
            ev.append((t, 2, "midi 224 %d %d" % (x & 127, x >> 7)))
    elif v == "button":                              # button every MS: CC 64 (the momentary switch) on, off, ...
        every = nums(w, "every")
        for k, t in enumerate(times(every, end)):
            ev.append((t, 2, "midi 176 64 %d" % (127 if k % 2 == 0 else 0)))
    elif v == "repatch":                             # repatch every MS: fm1_cpu.py --repatch's cycle of cables
        sets = fc.repatch_sets(cab)
        for k, t in enumerate(times(nums(w, "every"), end)):
            ev.append((t, 3, "cables " + cable_words(sets[(k + 1) % len(sets)])))
    elif v == "nan":                                 # nan every MS [field out_lp|lp|hp]: poison, the engine resets
        field = nums(w, "field", "out_lp", str)
        for t in times(nums(w, "every"), end, nums(w, "start", 0.0)):
            ev.append((t, 4, "nan " + field))
    elif v == "knob":                                # knob NAME = VALUE at MS: one change (an encoder's), to sixteenths
        name, _, rest = " ".join(w[1:]).partition("=")
        val, _, at = rest.partition(" at ")
        i = fp.knob_index(name.strip())
        ev.append((float(at), 2, "knob %d %d" % (i, fp.to_knob(i, val.strip()))))
    else:
        raise ValueError("unknown action %r" % act)
    return ev


def load_scenarios(seconds=None):
    """every scenarios/*.ini, each file read on its own (its [DEFAULT] is its own); [patch NAME] sections from any file
    are known to all"""
    inis = []
    for f in sorted(glob.glob(os.path.join(HERE, "scenarios", "*.ini"))):
        ini = configparser.ConfigParser(interpolation=None, inline_comment_prefixes=(";",), delimiters=("=",))
        ini.optionxform = str
        ini.read(f)
        inis.append(ini)
    pats, own = {s["name"]: dict(s) for s in fc.BUILTIN}, set()
    for f in sorted(glob.glob(os.path.join(ROOT, "tools", "torture", "*.json"))):
        j = fc.load(f)
        pats[j["name"]] = j
    torture = list(pats)
    for ini in inis:
        for sec in ini.sections():
            if sec.startswith("patch "):
                d = ini[sec]
                spec = {"name": sec[6:].strip(), "knobs": dict(kv(d.get("knobs", ""))),
                        "cables": [list(c) for c in cable_list(d.get("cables", ""))]}
                pats[spec["name"]] = spec
                own.add(spec["name"])
    out = []
    for ini in inis:
        for sec in ini.sections():
            if sec.startswith("patch "): continue
            d = ini[sec]
            names = [x.strip() for x in d.get("patches", "INIT").split(",") if x.strip()]
            if names == ["all"]:
                names = torture
            forms = {"no": [False], "yes": [True], "both": [False, True]}[d.get("modulated", "no").strip()]
            actions = [a.strip() for a in d.get("do", "").split("\n") if a.strip()]
            sets = kv(d.get("set", ""))
            extra = cable_list(d.get("cables+", ""))
            repl = cable_list(d["cables"]) if "cables" in d else None
            vol = d.get("volume", "").strip() or None
            for pn in names:
                if pn not in pats:
                    if pn.endswith(".json"): pats[pn] = fc.load(os.path.join(ROOT, pn))
                    else: raise ValueError("[%s]: no patch %r (BUILTIN, tools/torture/*.json, [patch ...])" % (sec, pn))
                for m in forms:
                    knobs, cab = patch_bytes(pats[pn], (list(MODULATED.items()) if m else []) + sets, extra, repl, vol)
                    name = "%s/%s%s" % (sec, pats[pn]["name"].replace(" ", "_"), "+mod" if m else "")
                    sc = Scenario(name, sec, pats[pn]["name"], knobs, cab, actions,
                                  seconds or float(d.get("seconds", "3")), float(d.get("warm", "0.5")),
                                  d.get("scope", "off").strip())
                    for act in actions: expand(act, 1.0, cab)          # (every name checked before anything runs)
                    out.append(sc)
    return out


# ---- running
def safe(name): return re.sub(r"[^A-Za-z0-9_.+-]", "_", name)


def run_one(sc, check=True, dumps=()):
    os.makedirs(OUT, exist_ok=True)
    base = os.path.join(OUT, safe(sc.name))
    open(base + ".events", "w").write(sc.events(dumps))
    run([os.path.join(BUILD, "bc_count"), base + ".events", base + ".counts", base + ".dump"])
    rows, warm, h = [], [], None
    for line in open(base + ".counts"):
        p = line.split()
        if p[0] == "hash": h = p[1]
        elif len(p) == 3: warm.append(int(p[1]))
        else: rows.append(int(p[1]))
    same = None
    if check:
        run([os.path.join(BUILD, "bc_plain"), base + ".events", base + ".counts_plain"])
        hp = open(base + ".counts_plain").read().split()[-1]
        same = hp == h
    return {"name": sc.name, "counts": rows, "warm": warm, "hash": h, "same": same, "base": base}


def stats(r):
    c = r["counts"]
    lo, hi = min(c), max(c)
    return {"min": lo, "max": hi, "spread": hi - lo, "spread_pct": 100.0 * (hi - lo) / hi, "mean": sum(c) / len(c),
            "imin": c.index(lo), "imax": c.index(hi)}


def rmax_count(results): return max(max(r["counts"]) for r in results)


def est(x): return "%5.1f" % (EST_A + EST_B * x / 1e6)


def table(results):
    lines = ["instructions per 256-frame block (after the warm-up); est %%: the device's load ESTIMATED from them "
             "(%.1f + %.1f %% per M; not measured)" % (EST_A, EST_B),
             "%-44s %9s %9s %9s %6s %9s  %5s %5s  %s" % ("scenario", "min", "max", "spread", "%", "mean", "est%",
                                                         "est%", "plain"),
             "%-44s %9s %9s %9s %6s %9s  %5s %5s" % ("", "", "", "", "", "", "min", "max")]
    for r in results:
        s = stats(r)
        lines.append("%-44s %9d %9d %9d %6.2f %9.0f  %5s %5s  %s" % (
            r["name"][:44], s["min"], s["max"], s["spread"], s["spread_pct"], s["mean"], est(s["min"]), est(s["max"]),
            {None: "-", True: "same", False: "DIFFERS"}[r["same"]]))
    allmin = min(results, key=lambda r: stats(r)["min"])
    allmax = max(results, key=lambda r: stats(r)["max"])
    smin, smax = stats(allmin), stats(allmax)
    lines += ["",
              "lowest block:  %d instructions (est. %s %%), %s block %d" % (smin["min"], est(smin["min"]).strip(),
                                                                            allmin["name"], smin["imin"]),
              "highest block: %d instructions (est. %s %%), %s block %d" % (smax["max"], est(smax["max"]).strip(),
                                                                             allmax["name"], smax["imax"]),
              "across all: spread %d (%.1f %% of the highest)" % (smax["max"] - smin["min"],
                                                                 100.0 * (smax["max"] - smin["min"]) / smax["max"])]
    bad = [r["name"] for r in results if r["same"] is False]
    if bad: lines.append("THE COUNTED BUILD'S SOUND DIFFERS FROM THE PLAIN ONE'S: " + ", ".join(bad))
    return "\n".join(lines), allmin, allmax


# ---- breakdowns: per-basic-block runs of two blocks -> by C function and by source line
def read_dump(path, want):
    """want: 'min' / 'max' / a block number -> (block, total, {bb: runs})"""
    cur, out = None, {}
    for line in open(path):
        p = line.split()
        if p[0] == "block":
            b, tot, tag = int(p[1]), int(p[2]), p[3]
            cur = (b, tot) if (want == tag or (isinstance(want, int) and want == b)) else None
            if cur: out[cur] = {}
        elif cur:
            out[cur][int(p[0])] = int(p[1])
    if not out: sys.exit("run.py: no block %s in %s" % (want, path))
    (b, tot), runs = next(iter(out.items()))
    return b, tot, runs



_funcs_cache = {}


def c_function(path, line):
    """the C function a source line is written in (by reading the file: a definition starts at column 0)"""
    if path not in _funcs_cache:
        starts = []
        try:
            src = open(path if os.path.isabs(path) else os.path.join(ROOT, path), encoding="latin-1").read().split("\n")
        except OSError:
            src = []
        for i, l in enumerate(src):
            if re.match(r"^(static|void|int|uint\w*|float|ms20_\w+|FM1_HOT|const)\b", l) and "(" in l \
                    and not l.rstrip().endswith(";") and "=" not in l.split("(")[0]:
                m = [x for x in re.findall(r"(\w+)\s*\(", re.sub(r"__attribute__\(\(.*?\)\)", "", l))
                     if x not in ("FM1_HOT", "__attribute__", "always_inline", "noinline")]
                if m: starts.append((i + 1, m[0]))
        _funcs_cache[path] = starts
    name = "?"
    for ln, nm in _funcs_cache[path]:
        if ln <= line: name = nm
        else: break
    return name


def attribute(runs, meta):
    """{bb: runs} -> ({(file, line): instructions}, {asm function: instructions}, {(file, call-site line): ...})"""
    by_line, by_fn, by_site = {}, {}, {}
    for k, n in runs.items():
        b = meta["blocks"][k - 1]
        by_fn[b["fn"]] = by_fn.get(b["fn"], 0) + n * b["n"]
        for fi, ln, c in b["lines"]:
            key = (meta["files"].get(str(fi), "?"), ln)
            by_line[key] = by_line.get(key, 0) + n * c
        for f, ln, c in b["sites"]:
            by_site[(f, ln)] = by_site.get((f, ln), 0) + n * c
    return by_line, by_fn, by_site


def breakdown(a, b, top=25):
    """a, b: (label, dump path, want). The difference b - a, by C function and by source line"""
    meta = json.load(open(os.path.join(BUILD, "meta_count.json")))
    (la, pa, wa), (lb, pb, wb) = a, b
    ba, ta, ra = read_dump(pa, wa)
    bb, tb, rb = read_dump(pb, wb)
    la_, fa, sa = attribute(ra, meta)
    lb_, fb, sb = attribute(rb, meta)
    out = ["%s block %d: %d instructions;  %s block %d: %d;  difference %+d" % (la, ba, ta, lb, bb, tb, tb - ta)]
    cfa, cfb = {}, {}
    for src, dst in ((la_, cfa), (lb_, cfb)):
        for (f, ln), n in src.items():
            k = (os.path.basename(f), c_function(f, ln))
            dst[k] = dst.get(k, 0) + n
    keys = sorted(set(cfa) | set(cfb), key=lambda k: -abs(cfb.get(k, 0) - cfa.get(k, 0)))
    out.append("\nby C function (code inlined counts where it is written)      %10s %10s %10s" % ("first", "second", "diff"))
    for k in keys:
        d = cfb.get(k, 0) - cfa.get(k, 0)
        if d or cfa.get(k, 0) > 0.01 * ta:
            out.append("  %-58s %10d %10d %+10d" % ("%s %s" % (k[1], k[0]), cfa.get(k, 0), cfb.get(k, 0), d))
    out.append("\nby compiled function (after inlining)                         %10s %10s %10s" % ("first", "second", "diff"))
    for k in sorted(set(fa) | set(fb), key=lambda k: -abs(fb.get(k, 0) - fa.get(k, 0))):
        out.append("  %-58s %10d %10d %+10d" % (k, fa.get(k, 0), fb.get(k, 0), fb.get(k, 0) - fa.get(k, 0)))
    for title, x, y in (("by source line (the %d that differ most)" % top, la_, lb_),
                        ("by call site: the line of the compiled function that runs it, inlined code and all", sa, sb)):
        keys = sorted(set(x) | set(y), key=lambda k: -abs(y.get(k, 0) - x.get(k, 0)))[:top]
        out.append("\n%-62s %10s %10s %10s" % (title, "first", "second", "diff"))
        for k in keys:
            d = y.get(k, 0) - x.get(k, 0)
            if not d: break
            out.append("  %-58s %10d %10d %+10d" % ("%s:%d (%s)" % (os.path.basename(k[0]), k[1], c_function(k[0], k[1])),
                                                    x.get(k, 0), y.get(k, 0), d))
    return "\n".join(out)


# ---- the self-test
def selftest():
    d = os.path.join(BUILD, "selftest")
    os.makedirs(d, exist_ok=True)
    ok = True
    run([CC, *CFLAGS, "-g", "-S", "-o", os.path.join(d, "c.s"), os.path.join(HERE, "selftest_c.c")])
    open(os.path.join(d, "all.s"), "w").write(open(os.path.join(HERE, "selftest.s")).read() + "\n" +
                                              open(os.path.join(d, "c.s")).read())
    r = run([sys.executable, os.path.join(HERE, "instrument.py"), os.path.join(d, "all.s"), os.path.join(d, "all_count.s"),
             os.path.join(d, "meta.json"), "--all"])
    print(r.stdout.strip())
    run([CC, "-c", "-w", "-o", os.path.join(d, "all_count.o"), os.path.join(d, "all_count.s")])
    run([CC, *CFLAGS, "-DBC_REF", "-c", "-o", os.path.join(d, "ref.o"), os.path.join(HERE, "selftest_c.c")])
    run([CC, "-O1", "-o", os.path.join(d, "selftest"), os.path.join(HERE, "selftest_main.c"),
         os.path.join(d, "all_count.o"), os.path.join(d, "ref.o")])
    r = subprocess.run([os.path.join(d, "selftest")], capture_output=True, text=True)
    print(r.stdout.strip())
    ok &= r.returncode == 0
    # the engine: every instruction of the counted functions is in exactly one block (the blocks' lengths add up to
    # the plain object's instructions in those functions, as otool disassembles them), and -g changes no instruction
    build()
    meta = json.load(open(os.path.join(BUILD, "meta_count.json")))
    dis = run(["otool", "-tv", os.path.join(BUILD, "engine_plain.o")]).stdout.split("\n")
    per, cur = {}, None
    for l in dis:
        m = re.match(r"^(_[\w.$]+):$", l)          # (clang's split-off parts: _f.cold.1)
        if m: cur = m.group(1); per[cur] = 0; continue
        if cur and re.match(r"^[0-9a-f]{8,}\s", l): per[cur] += 1
    nb = {}
    for b in meta["blocks"]: nb[b["fn"]] = nb.get(b["fn"], 0) + b["n"]
    for f in meta["counted"]:
        good = per.get(f) == nb.get(f)
        ok &= good
        print("%-24s %6s instructions in the object, %6d in its blocks%s" % (f, per.get(f), nb.get(f, 0),
                                                                           "" if good else "  MISMATCH"))
    nog = os.path.join(BUILD, "engine_nog.o")
    run([CC, *CFLAGS, "-c", *HOSTFLAGS, "-o", nog, os.path.join(HERE, "engine.c")], cwd=ROOT)
    strip = lambda p: [re.sub(r"^[0-9a-f]+\s+", "", l) for l in run(["otool", "-tV", p]).stdout.split("\n")[1:]]
    same = strip(nog) == strip(os.path.join(BUILD, "engine_plain.o"))
    ok &= same
    print("-g changes no instruction of engine.c's code: %s" % ("yes" if same else "NO: the source lines may mislead"))
    print("selftest: %s" % ("ok" if ok else "FAILED"))
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="\n".join(__doc__.split("\n")[1:]))
    ap.add_argument("--scenario", action="append", default=[])
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--breakdown")
    ap.add_argument("--compare", nargs=2, metavar="SCENARIO:BLOCK")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--seconds", type=float)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--no-check", action="store_true")
    ap.add_argument("--rebuild", action="store_true")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--limit", type=int, metavar="N")
    a = ap.parse_args()
    if a.selftest:
        sys.exit(0 if selftest() else 1)
    try:
        scs = load_scenarios(a.seconds)
    except ValueError as e:
        sys.exit("run.py: %s" % e)
    if a.list:
        for s in scs:
            print("%-44s %-14s %4.1f s  %s%s" % (s.name, s.patch, s.seconds, "; ".join(s.actions) or "(no key)",
                                                 "  scope " + s.scope if s.scope != "off" else ""))
        return
    build(a.rebuild)
    byname = {s.name: s for s in scs}
    if a.compare:
        want = []
        for arg in a.compare:
            n, _, blk = arg.rpartition(":")
            if n not in byname: sys.exit("run.py: no scenario %r (--list)" % n)
            want.append((n, int(blk)))
        base = {}
        for n in dict.fromkeys(n for n, _ in want):        # (each scenario run once, with every block asked of it)
            base[n] = run_one(byname[n], check=False, dumps=[b for m, b in want if m == n])["base"]
        print(breakdown(*[(n, base[n] + ".dump", b) for n, b in want], top=a.top))
        return
    if a.breakdown:
        if a.breakdown not in byname: sys.exit("run.py: no scenario %r (--list)" % a.breakdown)
        r = run_one(byname[a.breakdown], check=False)
        print(breakdown((a.breakdown + " (lowest)", r["base"] + ".dump", "min"),
                        (a.breakdown + " (highest)", r["base"] + ".dump", "max"), top=a.top))
        return
    pick = [s for s in scs if not a.scenario or any(p in s.name for p in a.scenario)]
    if not pick: sys.exit("run.py: no scenario matches (--list)")
    with cf.ThreadPoolExecutor(a.jobs) as ex:
        results = list(ex.map(lambda s: run_one(s, not a.no_check), pick))
    txt, rmin, rmax = table(results)
    br = breakdown(("lowest: " + rmin["name"], rmin["base"] + ".dump", "min"),
                   ("highest: " + rmax["name"], rmax["base"] + ".dump", "max"), top=a.top)
    txt += "\n\nthe highest block against the lowest:\n" + br
    print(txt)
    open(os.path.join(BUILD, "summary.txt"), "w").write(txt + "\n")
    if any(r["same"] is False for r in results): sys.exit(1)
    if a.limit is not None:
        over = [(max(r["counts"]), r["name"]) for r in results if max(r["counts"]) > a.limit]
        for m, n in sorted(over, reverse=True):
            print("over the limit: %s, %d instructions (%d over %d)" % (n, m, m - a.limit, a.limit), file=sys.stderr)
        if over: sys.exit(1)
        print("every scenario's costliest block under %d instructions (the highest %d, %s)" % (a.limit, rmax_count(results), rmax["name"]))


if __name__ == "__main__":
    main()
