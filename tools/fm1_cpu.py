#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The engine's CPU load on an FM-1, patch by patch: how long a 256-frame block takes to render, its longest, its
shortest and how they spread (STATE's CPU report, of the 5800 us there are: 100 % is a dropout), with no key, with a key
held, and more, silently (VOLUME at 0: the load does not depend on it).

  fm1_cpu.py --builtin                      the torture set (below; docs/REALTIME-PLAN.md)
  fm1_cpu.py --patch a.json b.json          patches as fm1_patch.py read -o keeps them (knobs and cables)
  fm1_cpu.py --builtin --patch tools/torture/*.json --modulated --repatch --retrigger --seconds 5
  fm1_cpu.py --long 20 --json run.json      every scenario over and over for 20 minutes: the torture set, the patches in
                                            tools/torture/ (and --patch), each modulated too, every column; at the end
                                            each scenario's shortest and longest block over the whole run
  --seconds N   how long each measurement lasts (default 3)
  --repatch     a column: the key held, the cables pulled and put back over MIDI (CABLES every --repatch-ms)
  --retrigger   a column: the key played again and again (on 60 ms, off 40 ms: the envelopes never settle)
  --modulated   each patch also in its modulated form, "NAME ~": the MG and the EGs into every modulation input,
                fast (MOD_UP, MOD_SHORT below). The engine recomputes some results only when their inputs move (the FM
                exponential, the cutoffs, the VCA's base current), and a still panel never moves them
  --hist BASE WIDTH  the histogram's window, us (default: from a first second of each measurement, see below)
  --json FILE   every measurement as JSON (the histograms whole)
  --list        the patches as they are written (nothing sent)
  --note N      the key the columns play (MIDI note, default 48: VCO 1 at 130.8 Hz at 8'). The screen's scope records
                every sample from about 184 Hz up (flat20.c sets its divider from the pitch: --note 60 for 1)
  --usb-audio [RATE]  the FM-1's USB audio streaming to this computer all the while (recorded and thrown away; RATE
                default 48000; needs sounddevice): what the USB's service adds to the whole audio interrupt (irq)
  --port NAME   (default: the first port with FM-1 in its name)

For each patch: every knob is written (a knob the patch does not name: as INIT has it), the cables, VOLUME 0; then
0.5 s to settle. Each measurement: the report started over (the CPU message), about a second of the column's doing,
the next STATE read: its shortest and longest block give the histogram's window (the 30 bins between them, with some
room either side; the first and last bins take what falls outside); started over again with that window, N s, the next
STATE read. A line for it: the shortest and longest block (us, % of the budget), the spread between them, the whole audio
interrupt's shortest and longest pass (platform.c: the render and the platform's work around it), the blocks counted,
and the histogram, a character a bin (" .:-=+*#%@", by the log of its count against the fullest), with what fell under
and over the window counted in [ ]. The sound the FM-1 had (preset, knobs, cables) goes back at the end, Ctrl-C too
(also kept in a JSON file in the temp folder: fm1_patch.py write puts it back by hand).

A patch (built in, or a file): {"name": ..., "knobs": {knob: value}, "cables": [[from, to], ...]}, in fm1_patch.py's
names and values (fm1_patch.py names lists them). Needs a firmware whose STATE carries the CPU report (ms20_link.h);
with only cpu (0.6.0) the longest block alone is shown."""
import argparse, contextlib, glob, io, itertools, json, math, os, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fm1_patch as fp

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NOTE = 48
PRE = 0.8              # s: the first part of a measurement, for its histogram's window
BLOCKS_S = 44100 / 256.0                              # (blocks a second)
SHADES = " .:-=+*#%@"

# INIT (flat20.c FACTORY[0]): a fresh panel, dials at 0 and the centred ones at their middle, and only what it takes to
# hear a key at 10. A patch's knobs go over this, so every knob is set whatever the FM-1 had.
INIT = {"vco 1 wave form": "SAW", "vco 1 scale": "8'", "vco 2 wave form": "SAW", "vco 2 scale": "8'",
        "vco 1 level": "10", "lp filter cutoff": "10", "eg 2 sustain": "10", "volume": "10"}

# the torture set: the worst a real MS-20 can be asked to do at once (docs/REALTIME-PLAN.md). Add one here.
BUILTIN = [
    {"name": "INIT"},
    {"name": "EVERYTHING",                     # 8 cables, every circuit busy: the ESP clipping, both PEAKs at 10,
     "knobs": {"hp filter peak": "10", "lp filter peak": "10", "esp signal level": "9",   # EG1 DELAY and EG2 HOLD
               "eg 1 delay": "5", "eg 2 hold": "5", "lp filter eg2": "5", "hp filter cutoff": "3",
               "frequency modulation mg": "3", "vco 2 level": "10"},
     "cables": [["WHITE", "SIGNAL IN"], ["BAND PASS OUT", "EXT SIGNAL IN"], ["ESP TRIG OUT", "TRIG IN"],
                ["VCO 1 *", "S&H CLOCK"], ["S&H OUT", "TOTAL"], ["EG 2 REV OUT", "LP CUTOFF FREQ"],
                ["VCA OUT", "FREQ"], ["WHEEL", "INITIAL GAIN"]]},
    {"name": "AUDIO TRIG",                     # VCO 2 into TRIG IN: the EGs as oscillators
     "knobs": {"eg 1 attack": "0", "eg 1 release": "0", "eg 2 attack": "0", "eg 2 decay": "0", "eg 2 release": "0",
               "eg 2 sustain": "5", "vco 2 level": "10"},
     "cables": [["VCO 2 *", "TRIG IN"]]},
    {"name": "ESP TRIG",                       # a pulse wave into the ESP: TRIG OUT falls and rises every cycle, its S&H
     "knobs": {"vco 1 wave form": "PULSE", "vco 1 scale": "32'",      # clocked by it takes WHITE into the low-pass's
               "esp signal level": "4", "esp threshold": "5.5",       # cutoff. 32' (32 Hz at note 48, 16 Hz at 36):
               "lp filter cutoff": "5", "lp filter eg2": "6"},        # the follower lets go in 22 ms (R3 C1), so the
     "cables": [["VCO 1 *", "SIGNAL IN"], ["ESP TRIG OUT", "S&H CLOCK"],   # envelope falls under THRESHOLD between
                ["WHITE", "S&H IN"], ["S&H OUT", "LP CUTOFF FREQ"]]},      # cycles only for tones under ~70 Hz
    {"name": "DFAM",
     "knobs": {"esp signal level": "5", "eg 1 release": "3"},
     "cables": [["EG 1 REV OUT", "TOTAL"], ["KBD CV OUT", "VCA CONTROL INPUT"], ["WHITE", "SIGNAL IN"],
                ["BAND PASS OUT", "VCA IN"], ["VCA OUT", "EXT SIGNAL IN"]]},
]
TORTURE = os.path.join(ROOT, "tools", "torture")      # (the owner's patches: --long takes them all)
# --repatch on a patch with free slots: these go in and out too (the first whose jacks are free)
SPARE = [["MG OUT TRIANGLE", "HP CUTOFF FREQ"], ["PINK", "S&H IN"], ["EG 1 OUT", "VCO 2 CV IN"], ["KBD TRIG OUT", "EG 1 TRIG IN"]]
# --modulated: these knobs at least this (every modulation amount up, the MG fast) ...
MOD_UP = {"frequency modulation mg": "3", "frequency modulation eg1": "3", "hp filter mg": "5", "hp filter eg2": "5",
          "lp filter mg": "5", "lp filter eg2": "5", "mg frequency": "8"}
# ... and these at most this (the envelopes quick: with --retrigger they move all the time)
MOD_SHORT = {"eg 1 attack": "0.5", "eg 1 release": "1", "eg 2 attack": "0.5", "eg 2 decay": "1", "eg 2 release": "1"}
COLS = ["no key", "key held", "repatch", "retrigger"]


def build(spec):
    """a patch -> (its name, knobs {i: n} for every knob, cables [(a, b)]); VOLUME at 0"""
    knobs = {i: fp.to_knob(i, "0") if fp.KIND[fp.PARAMS[i]][0] != "K_ENUM" else fp.to_knob(i, fp.KIND[fp.PARAMS[i]][1][0])
             for i in range(fp.NPARAM)}
    for k, v in INIT.items():
        knobs[fp.knob_index(k)] = fp.to_knob(fp.knob_index(k), v)
    k2, cab = fp.from_json(spec)
    knobs.update(k2)
    knobs[fp.knob_index("volume")] = 0
    return spec.get("name") or "?", knobs, cab or []


def modulated(patch):
    """a built patch's modulated form: "NAME ~", MOD_UP's knobs raised to theirs, MOD_SHORT's lowered; the cables as they are"""
    name, knobs, cab = patch
    k = dict(knobs)
    for q, v in MOD_UP.items():
        i = fp.knob_index(q); k[i] = max(k[i], fp.to_knob(i, v))
    for q, v in MOD_SHORT.items():
        i = fp.knob_index(q); k[i] = min(k[i], fp.to_knob(i, v))
    return name + " ~", k, list(cab)


def load(path):
    """a patch from a JSON file (fm1_patch.py read -o makes one); named after the file if it has no name"""
    j = json.load(open(path))
    return dict(j, name=j.get("name") or os.path.splitext(os.path.basename(path))[0])


def repatch_sets(cab):
    """the panels --repatch cycles through: the patch's, then each cable out in turn, then a spare one in (a slot free)"""
    sets = [list(cab)] + [cab[:k] + cab[k + 1:] for k in range(len(cab))]
    if len(cab) < fp.NCABLE:
        used = {j for c in cab for j in c}
        for a, b in SPARE:
            c = (fp.jack_id(a), fp.jack_id(b))
            if not set(c) & used:
                sets.append(list(cab) + [c]); break
    for s in sets: fp.check_cables(s)
    return sets


def restore_messages(cur, st, full=False):
    """what puts st (a STATE dict: the sound before) back on an FM-1 that has cur. A preset as it was saved (not edited):
    loaded again, so it is not marked edited either; else the preset, if it is another, then every knob and cable that
    differs (tools/fm1_install.py's put_sound_back). full: every knob and cable whatever (when the preset alone did not
    bring it all back)"""
    if not st["edited"] and not full:
        return [("pc", st["preset"])]
    other = cur["preset"] != st["preset"]
    return fp.messages(None if other else cur, dict(enumerate(st["n"])), list(st["cab"]), st["preset"] if other else None)


def window(lo, hi, nbin=fp.NHIST):
    """the histogram's window for blocks seen from lo to hi us: (base, width), the inner nbin - 2 bins over lo .. hi and
    some room either side, bin 0 under it and the last over it"""
    span = max(hi - lo, 1)
    width = max(1, int(math.ceil(span * 1.4 / (nbin - 2))))
    base = max(0, lo - ((nbin - 2) * width - span) // 2 - width)
    return base, width


def shade(hist):
    """the histogram as text: '[under] ' + a character a bin of the window + ' [over]'"""
    inner = hist[1:-1]
    top = max(inner) if any(inner) else 1
    ch = lambda n: SHADES[0] if not n else SHADES[1 + min(len(SHADES) - 2, int(math.log(n) / math.log(top) * (len(SHADES) - 2))
                                                         if top > 1 else len(SHADES) - 2)]
    return "[%d] %s [%d]" % (hist[0], "".join(ch(n) for n in inner), hist[-1])


def pct(us): return "%6.1f %%" % (100.0 * us / fp.CPU_BUDGET_US) if us is not None else ""


def line(rep):
    """one measurement, as a line (rep: a STATE's report, or {'max': us} alone from a firmware before the rest)"""
    if rep is None: return ""
    if rep.get("n") is None:
        return "max %5d us %s" % (rep["max"], pct(rep["max"]))
    if not rep["n"]: return "no block counted"
    c = rep
    return ("min %5d us %s  max %5d us %s  spread %4d us %5.1f %%  irq %d..%d  n %d  %d+%d us/bin %s" % (
        c["min"], pct(c["min"]).strip(), c["max"], pct(c["max"]).strip(), c["max"] - c["min"],
        100.0 * (c["max"] - c["min"]) / fp.CPU_BUDGET_US, c["irq_min"], c["irq_max"], c["n"], c["base"], c["width"],
        shade(c["hist"])))


class Bench:
    def __init__(self, fm, seconds, hist=None):
        self.fm, self.seconds, self.hist, self.note_on, self.note = fm, seconds, hist, False, NOTE
        self.windows = {}                                  # (patch, column): a window from before (--long)

    def put(self, knobs, cab):
        with contextlib.redirect_stdout(io.StringIO()):      # (fm1_patch's "sent N messages")
            self.fm.apply(knobs, cab)

    def key(self, on):
        M = self.fm.mido.Message
        self.fm.out.send(M("note_on", note=self.note, velocity=100) if on else M("note_off", note=self.note, velocity=0))
        self.note_on = on

    def read(self, during=None, timeout=3.0):
        """the next STATE from now, the column's doing going on meanwhile"""
        for _ in self.fm.inp.iter_pending(): pass
        t_end = time.time() + timeout
        while time.time() < t_end:
            if during: during()
            for m in self.fm.inp.iter_pending():
                if m.type == "sysex":
                    st = fp.parse_state(m.data)
                    if st: return st
            if not during: time.sleep(0.005)
        raise SystemExit("no STATE from the FM-1 in %.1f s: is FLAT-20 running, and is the port its USB MIDI?" % timeout)

    def run(self, seconds, during=None):
        t_end = time.time() + seconds
        while time.time() < t_end:
            if during: during()
            else: time.sleep(min(0.05, max(0, t_end - time.time())))

    def since(self, t0, during=None):
        """the report of the first STATE whose blocks fit the time since the reset at t0 (the FM-1 renders 172.3 a
        second; a STATE sent before the reset took is let go); None if the count is far over (the reset was lost: the
        firmware takes one SysEx at a time, and one coming while another waits is dropped); a firmware with cpu alone:
        {"max": us, "n": None}"""
        for _ in range(4):
            st = self.read(during)
            c = st.get("cpu")
            if c is None:
                if st["cpu_us"] is None:
                    raise SystemExit("this FM-1's firmware does not report its CPU load (STATE has no cpu): update it")
                return {"max": st["cpu_us"], "n": None}
            want = (time.time() - t0) * BLOCKS_S
            if c["n"] > 1.3 * want + 200: return None
            if c["n"] >= 0.5 * want: return dict(c)
        return dict(c)

    def report(self, key, during=None):
        """one measurement: the CPU report over the next N s (during: called over and over meanwhile)"""
        for _ in range(3):
            win = self.hist or self.windows.get(key)
            if win is None:                                  # (a first look, for the histogram's window)
                t0 = time.time(); self.fm.cpu_reset()
                self.run(PRE, during)
                c = self.since(t0, during)
                if c is None: continue
                win = window(c["min"], c["max"]) if c.get("n") else (0, 0)
            t0 = time.time()
            if win[1]: self.fm.cpu_reset(win[0], win[1])
            else: self.fm.cpu_reset()
            self.run(self.seconds, during)
            c = self.since(t0, during)
            if c is None: continue
            if c.get("n") and self.hist is None:             # (the next time this one is measured: a window that fits it)
                lo, hi = c["min"], c["max"]
                if key in self.windows: lo, hi = min(lo, self.windows[key][2]), max(hi, self.windows[key][3])
                self.windows[key] = window(lo, hi) + (lo, hi)
            return c
        raise SystemExit("the FM-1 did not start its CPU report over (three CPU messages lost)")

    def measure(self, name, knobs, cab, cols):
        """the patch's measurements, a column each: {column: report}"""
        self.put(knobs, cab)
        time.sleep(0.5)
        out = {}
        for col in cols:
            if col == "no key":
                out[col] = self.report((name, col))
                continue
            during = None
            if col == "repatch":
                sets, t = itertools.cycle(repatch_sets(cab)), [0.0]
                def during():
                    if time.time() >= t[0]:
                        self.fm.send(fp.messages(None, cab=next(sets)))
                        t[0] = time.time() + self.repatch_ms / 1000.0
                    time.sleep(0.002)
            elif col == "retrigger":
                t = [0.0]
                def during():
                    now = time.time()
                    if now >= t[0]:
                        self.key(not self.note_on)
                        t[0] = now + (0.06 if self.note_on else 0.04)
                    time.sleep(0.002)
            if col != "retrigger": self.key(True)
            try:
                out[col] = self.report((name, col), during)
            finally:
                if col == "repatch": self.fm.send(fp.messages(None, cab=cab))
                self.key(False)
            time.sleep(0.3)
        return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="\n".join(__doc__.split("\n")[1:]))
    ap.add_argument("--port")
    ap.add_argument("--seconds", type=float, default=3.0)
    ap.add_argument("--patch", nargs="+", default=[], metavar="FILE")
    ap.add_argument("--builtin", action="store_true")
    ap.add_argument("--modulated", action="store_true")
    ap.add_argument("--repatch", action="store_true")
    ap.add_argument("--repatch-ms", type=float, default=50.0)
    ap.add_argument("--retrigger", action="store_true")
    ap.add_argument("--long", type=float, metavar="MINUTES")
    ap.add_argument("--hist", type=int, nargs=2, metavar=("BASE", "WIDTH"))
    ap.add_argument("--json", metavar="FILE")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--note", type=int, default=NOTE)
    ap.add_argument("--usb-audio", type=int, nargs="?", const=48000, metavar="RATE")
    a = ap.parse_args()
    if a.long:
        a.builtin = a.modulated = a.repatch = a.retrigger = True
        a.patch = sorted(glob.glob(os.path.join(TORTURE, "*.json"))) + [p for p in a.patch if os.path.abspath(p) not in
                                                                         {os.path.abspath(q) for q in glob.glob(os.path.join(TORTURE, "*.json"))}]
    if a.hist and not 1 <= a.hist[1] <= 16383: raise SystemExit("fm1_cpu.py: --hist WIDTH 1..16383 us")
    if not 0 <= a.note <= 127: raise SystemExit("fm1_cpu.py: --note 0..127")
    try:
        specs = BUILTIN if a.builtin or not a.patch else []
        specs = specs + [load(f) for f in a.patch]
        patches = []
        for s in specs:                                       # (every name checked before the port is opened)
            p = build(s)
            patches += [p, modulated(p)] if a.modulated else [p]
        for _, _, cab in patches:
            if a.repatch: repatch_sets(cab)
    except (ValueError, OSError) as e:
        raise SystemExit("fm1_cpu.py: %s" % e)
    cols = [c for c in COLS if c in ("no key", "key held") or (c == "repatch" and a.repatch) or (c == "retrigger" and a.retrigger)]
    if a.list:
        for name, k, cab in patches:
            print(json.dumps({"name": name, "knobs": {fp.knob_name(i): fp.reading(i, n) for i, n in sorted(k.items())},
                              "cables": [[fp.jack_name(x), fp.jack_name(y)] for x, y in cab]}))
        return
    fm = fp.FM1(a.port)
    st0 = fm.state()
    if st0["cpu_us"] is None:
        raise SystemExit("this FM-1's firmware does not report its CPU load (STATE has no cpu): update it")
    kept = os.path.join(tempfile.gettempdir(), "flat20-sound-%s.json" % time.strftime("%Y%m%d-%H%M%S"))
    open(kept, "w").write(json.dumps(fp.to_json(st0), indent=1) + "\n")
    print("the sound now: %02d %s%s (kept in %s); %.0f s a measurement, note %d%s%s" %
          (st0["preset"] + 1, st0["name"], " *" if st0["edited"] else "", kept, a.seconds, a.note,
           "; for %.0f minutes" % a.long if a.long else "",
           "; USB audio streaming at %d Hz" % a.usb_audio if a.usb_audio else ""), flush=True)
    bench = Bench(fm, a.seconds, tuple(a.hist) if a.hist else None)
    bench.repatch_ms, bench.note = a.repatch_ms, a.note
    rec = usb_audio(a.usb_audio) if a.usb_audio else None
    rows, t_end, npass = [], time.time() + 60.0 * (a.long or 0), 0
    try:
        while True:
            npass += 1
            if a.long: print("-- pass %d" % npass, flush=True)
            for name, knobs, cab in patches:
                res = bench.measure(name, knobs, cab, cols)
                for col in cols:
                    rows.append({"pass": npass, "patch": name, "column": col, "report": res[col]})
                    print("%-14s %-9s %s" % (name[:14], col, line(res[col])), flush=True)
            if not a.long or time.time() >= t_end: break
    except KeyboardInterrupt:
        print("\n(stopped)")
    finally:
        if rec: rec.stop(); rec.close()
        try:
            if bench.note_on: bench.key(False)
            same = lambda s: s["n"] == st0["n"] and s["cab"] == st0["cab"] and s["preset"] == st0["preset"]
            back = None
            for full in (False, True):
                cur = fm.state()
                fm.send(restore_messages(cur, st0, full))
                end = time.time() + 3.0
                while time.time() < end:
                    back = fm.state(timeout=2.5, newer=True)
                    if same(back): break
                if same(back): break
            ok = back is not None and same(back)
            print("the sound is back: %02d %s" % (st0["preset"] + 1, st0["name"]) if ok else
                  "the sound was not all put back: python3 tools/fm1_patch.py write %s" % kept)
        except (KeyboardInterrupt, SystemExit) as e:
            print("the sound was not put back (%s): python3 tools/fm1_patch.py write %s" % (e, kept))
    if a.json:
        open(a.json, "w").write(json.dumps({"seconds": a.seconds, "note": a.note, "usb_audio": a.usb_audio, "rows": rows},
                                           indent=1) + "\n")
    if rows:
        print(summary(rows, cols))


def usb_audio(rate):
    """the FM-1's USB audio (its input on this computer: "Felucca") recorded and thrown away, so that it streams"""
    try:
        import sounddevice as sd
    except ImportError:
        raise SystemExit("fm1_cpu.py: --usb-audio needs sounddevice (pip install sounddevice)")
    dev = [i for i, d in enumerate(sd.query_devices()) if "felucca" in d["name"].lower() and d["max_input_channels"]]
    if not dev: raise SystemExit("fm1_cpu.py: --usb-audio: no FM-1 (Felucca) audio input on this computer")
    s = sd.InputStream(device=dev[0], samplerate=rate, channels=2, dtype="int16", blocksize=256, callback=lambda *x: None)
    s.start()
    time.sleep(0.5)
    return s


def summary(rows, cols):
    """each patch's shortest and longest block over every pass, a column each; then the worst, and the whole audio
    interrupt's longest pass (the real deadline: the render and the platform's work around it, USB audio included)"""
    names = list(dict.fromkeys(r["patch"] for r in rows))
    out = [("%-14s %s" % ("over the run", "".join("%-24s" % c for c in cols))).rstrip()]
    agg, irq = {}, []
    for r in rows:
        c = r["report"]
        if c is None: continue
        lo = c.get("min") if c.get("n") else None
        a = agg.setdefault((r["patch"], r["column"]), [None, None, 0])
        a[0] = lo if a[0] is None else (a[0] if lo is None else min(a[0], lo))
        a[1] = c["max"] if a[1] is None else max(a[1], c["max"])
        a[2] += c.get("n") or 0
        if c.get("n") and c.get("irq_max") is not None: irq.append((c["irq_max"], r["patch"], r["column"]))
    for n in names:
        cells = []
        for col in cols:
            v = agg.get((n, col))
            cells.append("%-24s" % ("" if v is None else "%s .. %s" % (pct(v[0]).strip() if v[0] is not None else "?", pct(v[1]).strip())))
        out.append(("%-14s " % n[:14] + "".join(cells)).rstrip())
    lo = [v[0] for v in agg.values() if v[0] is not None]
    worst = max(agg.items(), key=lambda kv: kv[1][1])
    out.append("all: shortest %s, longest %s (%s, %s); %d blocks" % (pct(min(lo)).strip() if lo else "?", pct(worst[1][1]).strip(),
                                                                    worst[0][0], worst[0][1], sum(v[2] for v in agg.values())))
    if irq:
        m = max(irq, key=lambda x: x[0])          # (the first, if several)
        out.append("the whole audio interrupt's longest pass: %d us, %s of the budget (%s, %s)" % (m[0], pct(m[0]).strip(), m[1], m[2]))
    return "\n".join(out)


if __name__ == "__main__":
    main()
