#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The engine's CPU load on an FM-1, patch by patch: the longest 256-frame render (STATE's cpu, of the 5800 us there
are: 100 % is a dropout), with no key and with a key held, silently (VOLUME at 0: the load does not depend on it).

  fm1_cpu.py --builtin                      the torture set (below; docs/OPTIMIZATION-PLAN.md)
  fm1_cpu.py --patch a.json b.json          patches as fm1_patch.py read -o keeps them (knobs and cables)
  fm1_cpu.py --builtin --patch a.json --seconds 5 --repatch
  --seconds N   how long each measurement lasts (default 3)
  --repatch     a third column: the key held, the cables pulled and put back over MIDI (CABLES every --repatch-ms)
  --list        the built-in set, as it is written (nothing sent)
  --port NAME   (default: the first port with FM-1 in its name)

For each patch: every knob is written (a knob the patch does not name: as INIT has it), the cables, VOLUME 0; then
0.5 s to settle, the peak started over (the CPU message), N s with no key, the peak read; started over again, note 48
on, N s, the peak read, note off. The sound the FM-1 had (preset, knobs, cables) goes back at the end, Ctrl-C too
(also kept in a JSON file in the temp folder: fm1_patch.py write puts it back by hand).

A patch (built in, or a file): {"name": ..., "knobs": {knob: value}, "cables": [[from, to], ...]}, in fm1_patch.py's
names and values (fm1_patch.py names lists them). Needs a firmware whose STATE carries cpu (ms20_link.h)."""
import argparse, contextlib, io, itertools, json, os, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fm1_patch as fp

NOTE = 48

# INIT (flat20.c FACTORY[0]): a fresh panel, dials at 0 and the centred ones at their middle, and only what it takes to
# hear a key at 10. A patch's knobs go over this, so every knob is set whatever the FM-1 had.
INIT = {"vco 1 wave form": "SAW", "vco 1 scale": "8'", "vco 2 wave form": "SAW", "vco 2 scale": "8'",
        "vco 1 level": "10", "lp filter cutoff": "10", "eg 2 sustain": "10", "volume": "10"}

# the torture set: the worst a real MS-20 can be asked to do at once (docs/OPTIMIZATION-PLAN.md). Add one here.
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
    {"name": "ESP TRIG",                       # a loud tone into the ESP: ESP TRIG OUT switching at audio rate
     "knobs": {"esp signal level": "10", "esp threshold": "3"},
     "cables": [["VCO 1 *", "SIGNAL IN"], ["ESP TRIG OUT", "S&H CLOCK"], ["S&H OUT", "TOTAL"]]},
    {"name": "DFAM",
     "knobs": {"esp signal level": "5", "eg 1 release": "3"},
     "cables": [["EG 1 REV OUT", "TOTAL"], ["KBD CV OUT", "VCA CONTROL INPUT"], ["WHITE", "SIGNAL IN"],
                ["BAND PASS OUT", "VCA IN"], ["VCA OUT", "EXT SIGNAL IN"]]},
]
# --repatch on a patch with free slots: these go in and out too (the first whose jacks are free)
SPARE = [["MG OUT TRIANGLE", "HP CUTOFF FREQ"], ["PINK", "S&H IN"], ["EG 1 OUT", "VCO 2 CV IN"], ["KBD TRIG OUT", "EG 1 TRIG IN"]]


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


class Bench:
    def __init__(self, fm, seconds):
        self.fm, self.seconds, self.note_on = fm, seconds, False

    def put(self, knobs, cab):
        with contextlib.redirect_stdout(io.StringIO()):      # (fm1_patch's "sent N messages")
            self.fm.apply(knobs, cab)

    def key(self, on):
        M = self.fm.mido.Message
        self.fm.out.send(M("note_on", note=NOTE, velocity=100) if on else M("note_off", note=NOTE, velocity=0))
        self.note_on = on

    def peak(self, during=None):
        """the peak over the next N s (during: called over and over meanwhile), in us"""
        self.fm.cpu_reset()
        t_end = time.time() + self.seconds
        while time.time() < t_end:
            if during: during()
            else: time.sleep(min(0.05, max(0, t_end - time.time())))
        st = self.fm.state()
        if st["cpu_us"] is None:
            raise SystemExit("this FM-1's firmware does not report its CPU load (STATE has no cpu): update it")
        return st["cpu_us"]

    def measure(self, knobs, cab, repatch_ms=None):
        self.put(knobs, cab)
        time.sleep(0.5)
        idle = self.peak()
        self.key(True)
        try:
            held = self.peak()
            rep = None
            if repatch_ms:
                sets, t = itertools.cycle(repatch_sets(cab)), [0.0]
                def step():
                    if time.time() >= t[0]:
                        self.fm.send(fp.messages(None, cab=next(sets)))
                        t[0] = time.time() + repatch_ms / 1000.0
                    time.sleep(0.002)
                rep = self.peak(step)
                self.fm.send(fp.messages(None, cab=cab))
        finally:
            self.key(False)
        return idle, held, rep


def pct(us): return "%6.1f %%" % (100.0 * us / fp.CPU_BUDGET_US) if us is not None else ""


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="\n".join(__doc__.split("\n")[1:]))
    ap.add_argument("--port")
    ap.add_argument("--seconds", type=float, default=3.0)
    ap.add_argument("--patch", nargs="+", default=[], metavar="FILE")
    ap.add_argument("--builtin", action="store_true")
    ap.add_argument("--repatch", action="store_true")
    ap.add_argument("--repatch-ms", type=float, default=50.0)
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    try:
        specs = BUILTIN if a.builtin or not a.patch else []
        specs = specs + [load(f) for f in a.patch]
        patches = [build(s) for s in specs]                   # (every name checked before the port is opened)
        for _, _, cab in patches:
            if a.repatch: repatch_sets(cab)
    except (ValueError, OSError) as e:
        raise SystemExit("fm1_cpu.py: %s" % e)
    if a.list:
        for s in specs: print(json.dumps(s))
        return
    fm = fp.FM1(a.port)
    st0 = fm.state()
    if st0["cpu_us"] is None:
        raise SystemExit("this FM-1's firmware does not report its CPU load (STATE has no cpu): update it")
    kept = os.path.join(tempfile.gettempdir(), "flat20-sound-%s.json" % time.strftime("%Y%m%d-%H%M%S"))
    open(kept, "w").write(json.dumps(fp.to_json(st0), indent=1) + "\n")
    print("the sound now: %02d %s%s (kept in %s); %.0f s a measurement, note %d" %
          (st0["preset"] + 1, st0["name"], " *" if st0["edited"] else "", kept, a.seconds, NOTE))
    print("%-16s %9s %9s%s" % ("patch", "no key", "key held", "  repatch" if a.repatch else ""))
    bench = Bench(fm, a.seconds)
    rows = []
    try:
        for name, knobs, cab in patches:
            idle, held, rep = bench.measure(knobs, cab, a.repatch_ms if a.repatch else None)
            rows.append((name, idle, held, rep))
            print("%-16s %9s %9s%s" % (name[:16], pct(idle), pct(held), (" %9s" % pct(rep)) if a.repatch else ""), flush=True)
    except KeyboardInterrupt:
        print("\n(stopped)")
    finally:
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
    if rows:
        worst = max(rows, key=lambda r: max(x for x in r[1:] if x is not None))
        print("worst: %s, %s" % (worst[0], pct(max(x for x in worst[1:] if x is not None)).strip()))


if __name__ == "__main__":
    main()
