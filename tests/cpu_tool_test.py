#!/usr/bin/env python3
"""tools/fm1_cpu.py without an FM-1: its torture patches are what they say (every knob set, INIT under them as the
firmware has it, VOLUME 0, the cables valid), they go through the host build of the firmware and come back in STATE as
built, the --repatch panels are valid, the sound before is put back, and the CPU message is the link's."""
import json, os, re, subprocess, sys, tempfile
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fm1_patch as T
import fm1_cpu as C

BIN = os.path.join(ROOT, "build/host/flat20")
TMP = tempfile.mkdtemp()
fails = checks = 0
def check(name, cond, detail=""):
    global fails, checks
    checks += 1; fails += not cond
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  [" + str(detail) + "]"))

def run(lines):
    """the host build on a script; every STATE it sent, as fm1_patch.parse_state reads them; and what it printed"""
    script = os.path.join(TMP, "s.txt")
    open(script, "w").write("\n".join(lines) + "\n")
    r = subprocess.run([BIN, os.path.join(TMP, "s"), script], cwd=ROOT, capture_output=True, text=True, timeout=300)
    out = []
    for ln in r.stdout.splitlines():
        m = re.match(r"\s*(\d+) ms\s+SysEx out ((?:[0-9A-Fa-f]{2} ?)+)", ln)
        if m:
            st = T.parse_state([int(x, 16) for x in m.group(2).split()][1:-1])
            if st: out.append((int(m.group(1)), st))
    return out, r.stdout

def as_script(msgs, t):
    out = []
    for m in msgs:
        if m[0] == "pc": out.append("%d midi 0xC0 %d 0" % (t, m[1]))
        elif m[0] == "cc": out.append("%d midi 0xB0 %d %d" % (t, m[1], m[2]))
        else: out.append("%d sysex %s" % (t, " ".join("%02X" % b for b in [0xF0] + m[1] + [0xF7])))
        t += 1
    return out

subprocess.check_call(["cc", "-O2", "-w", "-DDINGHY_HOST", '-DAPP_VER="dev"', "-Ifirmware/hal", "-Ifirmware/src",
                       "-Ifirmware/gen", "-o", BIN, "firmware/src/flat20.c"], cwd=ROOT)
VOL = T.knob_index("volume")

# 1. the patches as built
built = [C.build(s) for s in C.BUILTIN]
check("the torture set: INIT, EVERYTHING, AUDIO TRIG, ESP TRIG, DFAM", [b[0] for b in built] == ["INIT", "EVERYTHING", "AUDIO TRIG", "ESP TRIG", "DFAM"])
check("every patch sets every knob, VOLUME at 0", all(sorted(k) == list(range(T.NPARAM)) and k[VOL] == 0 for _, k, _ in built))
check("cables: INIT none, EVERYTHING all 8, DFAM 5", [len(c) for _, _, c in built] == [0, 8, 1, 3, 5], [len(c) for _, _, c in built])
named = lambda c: [(T.jack_name(a), T.jack_name(b)) for a, b in c]
check("EVERYTHING's cables, by the patch page's names", named(built[1][2]) == [
    ("WHITE", "SIGNAL IN"), ("BAND PASS OUT", "EXT SIGNAL IN"), ("ESP TRIG OUT", "TRIG IN"), ("VCO 1 *", "S&H CLOCK"),
    ("S&H OUT", "TOTAL"), ("EG 2 REV OUT", "LP CUTOFF FREQ"), ("VCA OUT", "FREQ"), ("WHEEL", "INITIAL GAIN")], named(built[1][2]))
k = built[1][1]
reads = {q: T.reading(T.knob_index(q), k[T.knob_index(q)]) for q in ("hp filter peak", "lp filter peak", "esp signal level", "eg 1 delay", "eg 2 hold")}
check("EVERYTHING: both PEAKs 10, SIGNAL LEVEL 9, DELAY and HOLD 5", reads == {"hp filter peak": "10.0", "lp filter peak": "10.0",
      "esp signal level": "9.0", "eg 1 delay": "5.0", "eg 2 hold": "5.0"}, reads)
check("knob names land where meant (lp filter eg2, frequency modulation mg, esp threshold)",
      [T.PARAMS[T.knob_index(q)] for q in ("lp filter eg2", "frequency modulation mg", "esp threshold", "eg 2 decay")]
      == ["P_LP_EG", "P_FM_MG", "P_ESP_THR", "P_E2_DEC"])
check("--repatch: every panel valid, each cable out in turn, a spare in where a slot is free",
      all(len(C.repatch_sets(c)) == 1 + len(c) + (len(c) < T.NCABLE) for _, _, c in built), [len(C.repatch_sets(c)) for _, _, c in built])
# a file as fm1_patch.py read -o keeps it: every knob, as floats
f = os.path.join(TMP, "mine.json")
open(f, "w").write(json.dumps({"knobs": {"lp filter peak": 7.249, "vco 1 wave form": "PULSE"}, "cables": [["S&H OUT", "TOTAL"]]}))
n, k, c = C.build(C.load(f))
check("a JSON file: named after it, its knobs over INIT, VOLUME 0", n == "mine" and T.reading(T.knob_index("lp filter peak"), k[T.knob_index("lp filter peak")]) == "7.249"
      and T.reading(T.knob_index("vco 1 wave"), k[T.knob_index("vco 1 wave")]) == "PULSE" and k[VOL] == 0 and named(c) == [("S&H OUT", "TOTAL")])
for bad in ({"knobs": {"cutoff": "5"}}, {"cables": [["TOTAL", "TOTAL"]]}, {"knobs": {"volume": "11"}}):
    try: C.build(bad); ok = False
    except ValueError: ok = True
    check("refused: %s" % json.dumps(bad), ok)

# 2. INIT under every patch is the firmware's INIT (preset 1), VOLUME aside
S, _ = run(["300 midi 0xC0 0 0", "1200 end"])
init = [s for t, s in S if t >= 300]
init = init[-1] if init else None
_, k, _ = built[0]
check("INIT as built is flat20.c's INIT, VOLUME aside", init and init["name"] == "INIT" and
      all(init["n"][i] == k[i] for i in range(T.NPARAM) if i != VOL) and init["n"][VOL] == T.KMAX and init["cab"] == [(0, 0)] * T.NCABLE,
      init and {T.PARAMS[i]: (init["n"][i], k[i]) for i in range(T.NPARAM) if init["n"][i] != k[i]})

# 3. through the firmware: each patch written over the boot sound (FLAT BEAT) comes back as built
S0, _ = run(["1200 end"])
cur = S0[-1][1]
for name, k, c in built:
    S, _ = run(as_script(T.messages(cur, k, c), 400) + ["1300 end"])
    got = [s for t, s in S if t >= 400]
    st = got[-1] if got else None
    check("%s written: every knob and cable back in STATE" % name, st and st["n"] == [k[i] for i in range(T.NPARAM)]
          and st["cab"] == list(c) + [(0, 0)] * (T.NCABLE - len(c)), st and (st["cab"], [T.PARAMS[i] for i in range(T.NPARAM) if st["n"][i] != k[i]]))

# 4. the sound put back: an edited one (knobs and cables written), and a preset as saved (loaded again: not edited)
_, k, c = built[1]
mine = dict(cur, n=list(cur["n"]), edited=True)
mine["n"][T.knob_index("lp filter peak")] = 99
S, _ = run(as_script(T.messages(cur, {T.knob_index("lp filter peak"): 99}), 300)
           + as_script(T.messages(cur, k, c), 600) + as_script(C.restore_messages(dict(cur, n=k, cab=c), mine), 900) + ["1800 end"])
got = [s for t, s in S if t >= 900]
check("an edited sound put back: every knob and cable as before", got and got[-1]["n"] == mine["n"] and got[-1]["cab"] == mine["cab"],
      got and [T.PARAMS[i] for i in range(T.NPARAM) if got[-1]["n"][i] != mine["n"][i]])
saved = dict(cur, preset=6, edited=False)
S, _ = run(["300 midi 0xC0 6 0"] + as_script(T.messages(None, k, c), 700) + as_script(C.restore_messages(dict(cur, n=k, cab=c), saved), 1100) + ["2000 end"])
got = [s for t, s in S if t >= 1100]
check("a saved preset put back: loaded again, not marked edited", got and got[-1]["preset"] == 6 and got[-1]["name"] == "S&H RANDOM"
      and not got[-1]["edited"], got and (got[-1]["preset"], got[-1]["edited"]))
full = C.restore_messages(dict(cur, preset=6, n=k, cab=c), saved, full=True)
check("... and with full, the knobs and cables that differ too", any(m[0] == "sysex" for m in full) and any(m[0] == "cc" for m in full), full[:3])

# 5. the CPU message: the link's, claimed by the firmware, and STATE's cpu read
cpu_msg = T.HEAD + [T.CPU]
check("the CPU message: F0 7D 46 32 30 VER 05 F7", [0xF0] + cpu_msg + [0xF7] == [0xF0, 0x7D, 0x46, 0x32, 0x30, T.LINK_VER, 5, 0xF7])
S, out = run(as_script([("sysex", cpu_msg)], 300) + ["1500 end"])
check("the firmware claims it", "not the app's" not in out and S, out[-300:])
check("STATE's cpu read (0 on the host: it does not time its render)", S and all(s["cpu_us"] == 0 for _, s in S), [s["cpu_us"] for _, s in S][:3])
st = T.parse_state(T.HEAD + [T.STATE, T.NPARAM, T.NSRC, T.NDST] + [0] * (2 * T.NPARAM + 2 * T.NCABLE) + [0, 0, 3] + [0] * 12 + [45, 40])
check("STATE's cpu 45 << 7 | 40 = 5800 us: 100 %", st and st["cpu_us"] == 5800 and T.cpu_pct(st) == 100.0 and C.pct(5800).strip() == "100.0 %")

print("%d checks, %d failed" % (checks, fails))
sys.exit(1 if fails else 0)
