#!/usr/bin/env python3
"""tools/fm1_patch.py: what it sends, through the host build of the firmware, comes back in STATE as asked; and its
readings are the screen's and go back to the same knob."""
import os, re, subprocess, sys, tempfile
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fm1_patch as T

BIN = os.path.join(ROOT, "build/host/flat20")
TMP = tempfile.mkdtemp()
fails = checks = 0
def check(name, cond, detail=""):
    global fails, checks
    checks += 1; fails += not cond
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  [" + str(detail) + "]"))

def run(lines):
    """the host build on a script; every STATE it sent, as fm1_patch.parse_state reads them"""
    script = os.path.join(TMP, "s.txt")
    open(script, "w").write("\n".join(lines) + "\n")
    r = subprocess.run([BIN, os.path.join(TMP, "s"), script], cwd=ROOT, capture_output=True, text=True, timeout=300)
    out = []
    for ln in r.stdout.splitlines():
        m = re.match(r"\s*(\d+) ms\s+SysEx out ((?:[0-9A-Fa-f]{2} ?)+)", ln)
        if m:
            st = T.parse_state([int(x, 16) for x in m.group(2).split()][1:-1])
            if st: out.append((int(m.group(1)), st))
    return out

def as_script(msgs, t):
    """fm1_patch's messages as the host's script lines, a millisecond apart from t"""
    out = []
    for m in msgs:
        if m[0] == "pc": out.append("%d midi 0xC0 %d 0" % (t, m[1]))
        elif m[0] == "cc": out.append("%d midi 0xB0 %d %d" % (t, m[1], m[2]))
        else: out.append("%d sysex %s" % (t, " ".join("%02X" % b for b in [0xF0] + m[1] + [0xF7])))
        t += 1
    return out

subprocess.check_call(["cc", "-O2", "-w", "-DDINGHY_HOST", '-DAPP_VER="dev"', "-Ifirmware/hal", "-Ifirmware/src",
                       "-Ifirmware/gen", "-o", BIN, "firmware/src/flat20.c"], cwd=ROOT)
P = lambda k: T.PARAMS.index("P_" + k)          # (the tests may say a knob by its name in ms20.h)

# 1. the readings: the screen's (value_text), and each one, kept as JSON, goes back to the same knob
check("the schema from the source: %d knobs, %d outputs, %d inputs, %d cables" % (T.NPARAM, T.NSRC, T.NDST, T.NCABLE),
      T.NPARAM == 36 and T.NCABLE == 8 and T.KIND["P_V1WAVE"][1] == ["TRI", "SAW", "PULSE", "NOISE"])
check("readings as the screen: 0, 10, 5.0 (step 64), +0.0, -5.0, +5.0, 7.0 at K(7), a sixteenth 0.005",
      [T.reading(P("LP_CUT"), 0), T.reading(P("LP_CUT"), T.KMAX), T.reading(P("LP_CUT"), 64 * 16), T.reading(P("TUNE"), 64 * 16),
       T.reading(P("TUNE"), 0), T.reading(P("TUNE"), T.KMAX), T.reading(P("LP_CUT"), 89 * 16), T.reading(P("LP_CUT"), 1)]
      == ["0.0", "10.0", "5.0", "+0.0", "-5.0", "+5.0", "7.0", "0.005"])
bad = [(i, n) for i in range(T.NPARAM) for n in range(0, T.KMAX + 1, 1 if T.KIND[T.PARAMS[i]][0] != "K_ENUM" else 16 * 32)
       if T.KIND[T.PARAMS[i]][0] != "K_ENUM" or n == 0 for n in [n + 16 * 16 if T.KIND[T.PARAMS[i]][0] == "K_ENUM" else n]
       if T.to_knob(i, ("%.3f" % T._exact(i, n)) if T.KIND[T.PARAMS[i]][0] != "K_ENUM" else T.reading(i, n)) != n]
check("every knob at every sixteenth: as JSON and back, the same", not bad, bad[:5])
bad = [(i, s) for i in range(T.NPARAM) if T.KIND[T.PARAMS[i]][0] == "K_DIAL"
       for s in ("%.1f" % (x / 10) for x in range(101)) if T.reading(i, T.to_knob(i, s)) != s or T.to_knob(i, s) % 16]
check("a dial given to one decimal: a whole step, which the screen reads as that", not bad, bad[:5])
check("PITCH +1 and -2.5 whole steps reading so", T.reading(P("V2PITCH"), T.to_knob(P("V2PITCH"), "+1")) == "+1.0" and
      T.reading(P("V2PITCH"), T.to_knob(P("V2PITCH"), "-2.5")) == "-2.5")
for bad_in in (("LP_CUT", "11"), ("V1WAVE", "SQR"), ("TUNE", "-6")):
    try: T.to_knob(P(bad_in[0]), bad_in[1]); ok = False
    except ValueError: ok = True
    check("refused: %s=%s" % bad_in, ok)
for cab in ([("S&H OUT", "TOTAL"), ("S&H OUT", "FREQ")], [("TOTAL", "TOTAL")], [("S&H OUT", "")] * 9):
    try: T.check_cables([(T.jack_id(a), T.jack_id(b)) for a, b in cab]); ok = False
    except ValueError: ok = True
    check("refused: cables %s" % (cab[:2],), ok)
# the names: the panel's and the screen's words, and enough of each word to say which
check("knob names as the panel: section and label", T.knob_name(P("HP_MG")) == "VOLTAGE CONTROLLED HIGHPASS FILTER: MG/T.EXT"
      and T.knob_name(P("E2_HOLD")) == "ENVELOPE GENERATOR 2: HOLD TIME" and T.knob_name(P("TUNE")) == "MASTER TUNE"
      and T.knob_name(P("MIX2")) == "VCO MIXER: VCO 2 LEVEL", [T.knob_name(P(k)) for k in ("HP_MG", "E2_HOLD", "TUNE", "MIX2")])
for q, k in (("highpass mg", "HP_MG"), ("HP FILTER MG/T.EXT", "HP_MG"), ("eg 2 hold", "E2_HOLD"), ("mg freq", "MG_RATE"),
             ("vco 2 pitch", "V2PITCH"), ("master tune", "TUNE"), ("vco 1 level", "MIX1"), ("vco 1 wave", "V1WAVE"),
             ("esp thr", "ESP_THR"), ("threshold", "ESP_THR"), ("frequency modulation mg", "FM_MG")):
    try: got = T.knob_index(q)
    except ValueError: got = None
    check("knob %r -> %s" % (q, k and T.knob_name(P(k))), got == (k and P(k)), got is not None and T.knob_name(got))
try: T.knob_index("cutoff"); ok = False
except ValueError as e: ok = "HIGHPASS" in str(e) and "LOWPASS" in str(e)
check("a name that could be two knobs: refused, naming both", ok)
J = lambda q: T.jack_name(T.jack_id(q))
check("jacks as the patch page names them", [J("s&h out"), J("s&h cl"), J("mg out square"), J("total"), J("signal in"),
      J("ext signal in"), J("vca control")] == ["S&H OUT", "S&H CLOCK", "MG OUT SQUARE", "TOTAL", "SIGNAL IN", "EXT SIGNAL IN",
      "VCA CONTROL INPUT"])
try: T.jack_id("trig out"); ok = False
except ValueError as e: ok = "KBD TRIG OUT" in str(e) and "ESP TRIG OUT" in str(e)
check("TRIG OUT: the keyboard's or the ESP's, asked", ok)
check("LINE OUT *, the FM-1's lead to the mixer, by name", J("line out") == "LINE OUT *" and J("band pass") == "BAND PASS OUT")
# a STATE from a firmware before LINE OUT * (one input fewer, every jack the same number): read, and written to as it is
old = T.parse_state(T.HEAD + [T.STATE, T.NPARAM, T.NSRC, T.NDST - 1] + [0] * (2 * T.NPARAM + 2 * T.NCABLE) + [0, 0, 3] + [0] * 12)
check("a firmware with one input fewer: its STATE read", old is not None and old["ndst"] == T.NDST - 1)
m = T.messages(old, cab=[(T.jack_id("s&h out"), T.jack_id("total"))])
check("... its cables sent with its own count of inputs", m and m[-1][1][5:8] == [T.CABLES, T.NSRC, T.NDST - 1], m)
try: T.messages(old, cab=[(T.jack_id("band pass"), T.jack_id("line out"))]); ok = False
except ValueError as e: ok = "LINE OUT" in str(e)
check("... and a cable into LINE OUT * refused there: it has none", ok)

# 2. through the firmware: knobs of every kind, to the sixteenth, and a new patch panel
S0 = run(["1500 end"])
cur = S0[-1][1]
want = {P("E2_HOLD"): T.to_knob(P("E2_HOLD"), "0"), P("LP_CUT"): T.to_knob(P("LP_CUT"), "7.2"),
        P("HP_PEAK"): T.to_knob(P("HP_PEAK"), "6.507"), P("V2PITCH"): T.to_knob(P("V2PITCH"), "+0.6"),
        P("V1WAVE"): T.to_knob(P("V1WAVE"), "PULSE"), P("V2SCALE"): T.to_knob(P("V2SCALE"), "4'"),
        P("TUNE"): T.to_knob(P("TUNE"), "-0.250")}
cab = [(T.jack_id(a), T.jack_id(b)) for a, b in [("S&H OUT", "TOTAL"), ("MG OUT SQUARE", "S&H CLOCK"), ("PINK", "S&H IN")]]
msgs = T.messages(cur, want, cab)
S = run(as_script(msgs, 600) + ["1500 end"])
got = [s for t, s in S if t >= 600]
st = got[-1] if got else None
check("written: %d messages; STATE has every knob as asked" % len(msgs), st and all(st["n"][i] == n for i, n in want.items()),
      st and {T.PARAMS[i]: (st["n"][i], n) for i, n in want.items() if st["n"][i] != n})
check("written: the other knobs as they were", st and all(st["n"][i] == cur["n"][i] for i in range(T.NPARAM) if i not in want))
check("written: the cables, the rest of the slots empty", st and st["cab"] == cab + [(0, 0)] * (T.NCABLE - len(cab)), st and st["cab"])
r = st and T.reading(P("HP_PEAK"), st["n"][P("HP_PEAK")])
check("a knob to the sixteenth: HP PEAK 6.507 reads %s (the nearest)" % r, st and st["n"][P("HP_PEAK")] % 16 and abs(float(r) - 6.507) < 0.003)
check("only what differs: the same again sends nothing", st and T.messages(st, want, cab) == [])
check("the NRPN let go after the sixteenths", msgs[-2:] != [] and ("cc", 99, 127) in msgs and ("cc", 98, 127) in msgs)
# a sixteenth on a knob, then a whole step there: the sixteenths go back to 0
m2 = T.messages(st, {P("HP_PEAK"): T.to_knob(P("HP_PEAK"), "6.5")})
S = run(as_script(msgs, 600) + as_script(m2, 1000) + ["1800 end"])
got = [s for t, s in S if t >= 1000]
check("a fine knob set to a whole step: its sixteenths to 0", got and got[-1]["n"][P("HP_PEAK")] % 16 == 0, got and got[-1]["n"][P("HP_PEAK")])
# a JSON round trip through the firmware: read, write it onto another preset, read the same back
j = T.to_json(st)
k2, c2 = T.from_json(j)
S = run(["300 midi 0xC0 5 0"] + as_script(T.messages(None, k2, c2), 700) + ["1600 end"])
got = [s for t, s in S if t >= 700]
check("JSON kept, then written onto preset 6: the same knobs and cables back", got and got[-1]["n"] == st["n"] and got[-1]["cab"] == st["cab"],
      got and [(T.PARAMS[i], a, b) for i, (a, b) in enumerate(zip(got[-1]["n"], st["n"])) if a != b])
# the patch from the videos: SIGNAL OUT into the ESP, BAND PASS OUT to the mixer
cab = [(T.jack_id(a), T.jack_id(b)) for a, b in [("SIGNAL OUT", "SIGNAL IN"), ("BAND PASS OUT", "LINE OUT")]]
S = run(as_script(T.messages(cur, cab=cab), 400) + ["1200 end"])
got = [s for t, s in S if t >= 400]
check("SIGNAL OUT > SIGNAL IN, BAND PASS OUT > LINE OUT *: written and read back", got and got[-1]["cab"][:2] == cab, got and got[-1]["cab"])
# a preset
S = run(as_script(T.messages(cur, preset=6), 400) + ["1200 end"])
got = [s for t, s in S if t >= 400]
check("preset 07 by program change 6: S&H RANDOM", got and got[-1]["preset"] == 6 and got[-1]["name"] == "S&H RANDOM", got and got[-1]["name"])

print("%d checks, %d failed" % (checks, fails))
sys.exit(1 if fails else 0)
