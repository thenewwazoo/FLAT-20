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
check("cables: INIT none, EVERYTHING all 8, ESP TRIG 4, DFAM 5", [len(c) for _, _, c in built] == [0, 8, 1, 4, 5], [len(c) for _, _, c in built])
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

# the owner's DFAM KICK (tools/torture/): loads as a patch, its knobs to the sixteenth, VOLUME 0
dk = C.build(C.load(os.path.join(ROOT, "tools/torture/dfam_kick.json")))
check("tools/torture/dfam_kick.json: DFAM KICK, 5 cables, FM MG/T.EXT 9.7, VOLUME 0", dk[0] == "DFAM KICK" and len(dk[2]) == 5 and
      T.reading(T.knob_index("frequency modulation mg"), dk[1][T.knob_index("frequency modulation mg")]).startswith("9.7") and dk[1][VOL] == 0,
      (dk[0], len(dk[2])))
# --modulated: every modulation amount at least MOD_UP's, the envelopes at most MOD_SHORT's, the rest and the cables as they were
for p in built + [dk]:
    m = C.modulated(p)
    up = all(m[1][T.knob_index(q)] == max(p[1][T.knob_index(q)], T.to_knob(T.knob_index(q), v)) for q, v in C.MOD_UP.items())
    short = all(m[1][T.knob_index(q)] == min(p[1][T.knob_index(q)], T.to_knob(T.knob_index(q), v)) for q, v in C.MOD_SHORT.items())
    rest = {i for i in range(T.NPARAM)} - {T.knob_index(q) for q in list(C.MOD_UP) + list(C.MOD_SHORT)}
    check("%s ~: the modulation up, the envelopes short, the rest and the cables as %s" % (p[0], p[0]),
          m[0] == p[0] + " ~" and up and short and all(m[1][i] == p[1][i] for i in rest) and m[2] == p[2] and m[1][VOL] == 0)
k = C.modulated(built[0])[1]
check("INIT ~: FM MG/T.EXT 3, LP MG 5, MG FREQUENCY 8, EG 2 DECAY 0 (as INIT: short already)", [T.reading(T.knob_index(q), k[T.knob_index(q)]) for q in
      ("frequency modulation mg", "lp filter mg", "mg frequency", "eg 2 decay")] == ["3.0", "5.0", "8.0", "0.0"])

# ESP TRIG, rendered on the host (tests/render.c, the engine alone): the pulse wave into the ESP makes TRIG OUT fall and rise
# every cycle (at note 48 and at 36, the key the bench holds and one under it), its S&H takes a new value each time, and
# the sound is not the same panel's without the cables
import wave
REN = os.path.join(ROOT, "build/host/render_cpu")
subprocess.check_call(["cc", "-O2", "-w", "-Ifirmware/src", "-o", REN, "tests/render.c", "-lm"], cwd=ROOT)
src = open(os.path.join(ROOT, "tests/render.c")).read()
names = lambda arr: re.findall(r'"([^"]*)"', re.search(arr + r"\[[^]]*\] = \{(.*?)\};", src, re.S).group(1))
PN, SN, DN = names("PN"), names("SN"), names("DN")
def render_args(knobs, cab, vol=None):
    out = []
    for i, n in sorted(knobs.items()):
        if vol is not None and i == VOL: n = vol
        if T.KIND[T.PARAMS[i]][0] == "K_ENUM": out.append("%s=%d" % (PN[i], (n // T.FINE) >> 5))
        else: out.append("%s=%.6f" % (PN[i], (n // T.FINE) / 12.7))
    jn = lambda j: SN[j] if j < T.NSRC else DN[j - T.NSRC + 1]
    return out + ["%s:%s" % (jn(a), jn(b)) for a, b in cab]
def render(args, secs=1.0):
    w = os.path.join(TMP, "r.wav")
    subprocess.run([REN, w, str(secs)] + args, check=True, capture_output=True)
    f = wave.open(w)
    b = f.readframes(f.getnframes())
    return [int.from_bytes(b[2 * i:2 * i + 2], "little", signed=True) for i in range(len(b) // 2)]
_, ek, ec = built[3]
for note, hz in ((48, 32.7), (36, 16.35)):
    tr = render(render_args(ek, ec) + ["tap=esptrig", "@0", "on=%d" % note])
    hi = [x > 3000 for x in tr]                                  # (TRIG OUT: 0 or 4.98 V of 15 V full scale)
    edges = sum(1 for a, b in zip(hi, hi[1:]) if a != b)
    check("ESP TRIG at note %d: TRIG OUT falls and rises every cycle of the VCO (%.1f Hz: %d edges a second)" % (note, hz, 2 * round(hz)),
          abs(edges - 2 * hz) <= 4, edges)
sh = render(render_args(ek, ec) + ["tap=sh", "@0", "on=48"])
check("ESP TRIG: its S&H moves (S&H OUT spreads over volts, many values)", len(set(sh)) > 30 and max(sh) - min(sh) > 2000,
      (len(set(sh)), min(sh), max(sh)))
a = render(render_args(ek, ec, vol=T.KMAX) + ["@0", "on=48"])
b = render(render_args(ek, [], vol=T.KMAX) + ["@0", "on=48"])
check("ESP TRIG: the sound is not that of the same knobs without the cables (the S&H moves the cutoff)", a != b and any(a))

# the CPU report: its window, its histogram as text, a line, the summary over a run
check("the histogram's window: the blocks seen in the middle 30 bins, bin 0 under", C.window(3400, 3460) == (3382, 3) and
      C.window(3400, 3400) == (3385, 1) and C.window(100, 5000)[0] == 0, (C.window(3400, 3460), C.window(3400, 3400)))
base, width = C.window(3400, 3460)
check("... 3400 and 3460 land inside it", 1 <= (3400 - base) // width <= T.NHIST - 2 and 1 <= (3460 - base) // width <= T.NHIST - 2)
h = [3] + [0] * 5 + [1, 10, 100, 1000, 100, 10, 1] + [0] * 17 + [2]
check("the histogram as text: [under] a character a bin [over]", C.shade(h) == "[3]      .-*@*-.                  [2]", C.shade(h))
rep = {"max": 3460, "min": 3400, "n": 520, "irq_min": 3500, "irq_max": 3590, "base": 3390, "width": 3, "hist": h}
check("a measurement's line: min, max, spread, the interrupt, the blocks, the window and the histogram",
      C.line(rep) == "min  3400 us 58.6 %  max  3460 us 59.7 %  spread   60 us   1.0 %  irq 3500..3590  n 520  3390+3 us/bin [3]      .-*@*-.                  [2]",
      C.line(rep))
check("... and from a firmware with cpu alone (0.6.0): the longest", C.line({"max": 5479, "n": None}) == "max  5479 us   94.5 %", C.line({"max": 5479, "n": None}))
rows = [{"pass": 1, "patch": "A", "column": "no key", "report": dict(rep)}, {"pass": 2, "patch": "A", "column": "no key", "report": dict(rep, min=3300, max=3500)},
        {"pass": 1, "patch": "B", "column": "key held", "report": dict(rep, max=5800)}]
sm = C.summary(rows, ["no key", "key held"]).splitlines()
check("--long's summary: each scenario's shortest and longest over every pass, then the worst", sm[1].split()[1:] == ["56.9", "%", "..", "60.3", "%"]
      and "longest 100.0 % (B, key held)" in sm[-2] and "1560 blocks" in sm[-2], sm)
check("... and the whole audio interrupt's longest pass over the run (the deadline)",
      sm[-1] == "the whole audio interrupt's longest pass: 3590 us, 61.9 % of the budget (A, no key)", sm[-1])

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
check("... a STATE with cpu alone (0.6.0): no report after it", st and st["cpu"] is None)
link_h = open(os.path.join(ROOT, "firmware/src/ms20_link.h")).read()
check("fm1_patch.py's NHIST is ms20_link.h's LINK_NHIST", T.NHIST == int(re.search(r"#define LINK_NHIST (\d+)u", link_h).group(1)))
u14 = lambda v: [v >> 7, v & 127]
tail = u14(3300) + [0, 4, 8] + u14(4200) + u14(3400) + u14(3200) + u14(25) + sum((u14(k * 100) for k in range(T.NHIST)), [])
st = T.parse_state(T.HEAD + [T.STATE, T.NPARAM, T.NSRC, T.NDST] + [0] * (2 * T.NPARAM + 2 * T.NCABLE) + [0, 0, 3] + [0] * 12 + [45, 40] + tail)
check("STATE's CPU report read: min, n, the interrupt's, the window, the histogram", st and st["cpu"] == {"max": 5800, "min": 3300,
      "n": 4 << 7 | 8, "irq_max": 4200, "irq_min": 3400, "base": 3200, "width": 25, "hist": [k * 100 for k in range(T.NHIST)]}, st and st["cpu"])
# the CPU message with a window, through the firmware: claimed, and STATE's report carries the window from then
sent = []
class Out:
    def send(self, m): sent.append(m)
class Fake(T.FM1):
    def __init__(self): import mido; self.mido, self.out = mido, Out()
Fake().cpu_reset(3382, 3); Fake().cpu_reset()
check("FM1.cpu_reset(base, width): F0 7D 46 32 30 VER 05 base_hi base_lo width_hi width_lo F7; without: the plain one",
      [list(m.bytes()) for m in sent] == [[0xF0] + cpu_msg + u14(3382) + u14(3) + [0xF7], [0xF0] + cpu_msg + [0xF7]], [m.hex() for m in sent])
S, out = run(as_script([("sysex", cpu_msg + u14(3382) + u14(3))], 300) + ["1500 end"])
check("... the firmware claims it, and STATE's window is it", "not the app's" not in out and S and S[-1][1]["cpu"]["base"] == 3382 and
      S[-1][1]["cpu"]["width"] == 3 and S[-1][1]["cpu"]["n"] == 0, S and S[-1][1]["cpu"])

print("%d checks, %d failed" % (checks, fails))
sys.exit(1 if fails else 0)
