#!/usr/bin/env python3
"""Events at a constant latency, to the frame, through the firmware's whole path (flat20.c on the host, tests/host.c):
notes from USB, the TRS jack and the FM-1's keys, knob CCs, the bender and the switch, each at a random time to the
microsecond, are each played exactly EV_L frames after the frame they arrived at (the forward ring's record of every
event: DINGHY_EVLOG), and the sound agrees: KBD TRIG OUT, patched into LINE OUT *, falls the engine's own 375 samples
after the frame each gate was played at, every one (the notes far enough apart for the trigger to have settled: C17
still recovering from the last note makes the next fall early, by up to 13 samples 30 ms after a release). The host's clock: a frame is 544 ticks (as TIMER4's on the FM-1),
and the half rendered when n halves have gone by has its anchor at n halves' ticks (tests/host.c): the frame playing at
tick t is then floor(t / 544) - 2 HALF_FRAMES."""
import os, random, re, subprocess, sys, tempfile, wave
import numpy as np
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fm1_patch as T
import fm1_cpu as C
import fm1_latency as LT

TMP = tempfile.mkdtemp()
BIN = os.path.join(ROOT, "build/host/flat20_ev")
HALF = 256
L = 2 * HALF + 2                                 # flat20.c EV_L
fails = checks = 0
def check(name, cond, detail=""):
    global fails, checks
    checks += 1; fails += not cond
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  [" + str(detail) + "]"))

subprocess.check_call(["cc", "-O2", "-w", "-DDINGHY_HOST", '-DAPP_VER="dev"', "-Ifirmware/hal", "-Ifirmware/src",
                       "-Ifirmware/gen", "-o", BIN, "firmware/src/flat20.c"], cwd=ROOT)

def script_line(t_ms, what):
    return "%.3f %s" % (t_ms, what)

random.seed(7)
lines = []
name, knobs, cab = C.build(LT.PATCH)               # (INIT, VOLUME 0, KBD TRIG OUT into LINE OUT *)
t = 100.0
for m in T.messages(None, knobs, cab):
    if m[0] == "cc": lines.append(script_line(t, "midi 0xB0 %d %d" % (m[1], m[2])))
    else: lines.append(script_line(t, "sysex " + " ".join("%02X" % b for b in [0xF0] + m[1] + [0xF7])))
    t += 1.0
t = 400.0
gates = []                                       # (time ms, source) of each note's on
srcs = ["midi", "trs", "keys"]
for k in range(90):
    src = srcs[k % 3]
    on, off = t, t + 30.0
    if src == "keys":
        lines += [script_line(on, "keys %d" % (1 << 7)), script_line(off, "keys 0")]
    else:
        lines += [script_line(on, "%s 0x90 60 100" % src), script_line(off, "%s 0x80 60 0" % src)]
    gates.append((on, src))
    t += random.uniform(150.0, 250.0)
end = t + 200.0
# knob CCs (a knob nothing hears here: ESP THRESHOLD), the bender, the switch: anywhere, between the notes too
tb = 380.0
while tb < end - 100.0:
    tb += random.uniform(3.0, 25.0)
    r = random.random()
    if r < 0.4: lines.append(script_line(tb, "midi 0xB0 %d %d" % (16 + T.PARAMS.index("P_ESP_THR"), random.randrange(128))))
    elif r < 0.5: lines.append(script_line(tb, "enc %d %d" % (2, random.choice((-1, 1)))))   # (KNOB 1: the main loop's)
    elif r < 0.8: lines.append(script_line(tb, "midi 0xE0 %d %d" % (random.randrange(128), random.randrange(128))))
    else: lines.append(script_line(tb, "midi 0xB0 64 %d" % random.choice((0, 127))))
lines.append("%d end" % int(end))
sc = os.path.join(TMP, "ev.txt")
open(sc, "w").write("\n".join(lines) + "\n")
r = subprocess.run([BIN, os.path.join(TMP, "ev"), sc], cwd=ROOT, capture_output=True, text=True, timeout=600,
                   env=dict(os.environ, DINGHY_EVLOG="1"))
played = [(int(m.group(1), 16), int(m.group(2)), int(m.group(3)))
          for m in re.finditer(r"played ([0-9A-F]{8}) stamp (\d+) frame (\d+)", r.stdout)]

# 1. every event of the interrupts' ring (USB, the TRS jack, the keys) played EV_L frames after it arrived; the main
# loop's (an encoder, the cables) too, here (the host's main loop hands them over within the millisecond)
ev = [(p, s, f) for p, s, f in played if (p >> 4 & 15) != 3]
mn = [(p, s, f) for p, s, f in played if (p >> 4 & 15) == 3 and s > 0]
offm = [f - (s // 544 - 2 * HALF) for p, s, f in mn]
check("%d of the main loop's events (encoder detents, cable ends): each played %d frames after its stamp" % (len(mn), L),
      len(mn) > 20 and set(offm) == {L}, sorted(set(offm))[:8])
off = [f - (s // 544 - 2 * HALF) for p, s, f in ev]
n_note = sum(1 for p, s, f in ev if p >> 8 & 0xF0 in (0x80, 0x90))
check("%d events (%d notes on and off) from USB, the TRS jack and the keys: every one played %d frames after it arrived"
      % (len(ev), n_note, L), len(ev) > 300 and n_note == 180 and set(off) == {L}, sorted(set(off))[:8])
bysrc = {c: sum(1 for p, s, f in ev if p >> 4 & 15 == c) for c in (0, 1, 2)}
check("... from all three: USB %d, TRS %d, keys %d" % (bysrc[0], bysrc[1], bysrc[2]), all(bysrc.values()), bysrc)
st = [s for p, s, f in played]
ons = [s for p, s, f in ev if (p >> 8 & 0xF0) == 0x90 and (p >> 24 & 127)]
bad = [(on, s) for (on, src), s in zip(gates, ons) if abs(s - int(round(on * 1000)) * 44100 * 544 // 1000000) > 0]
check("the notes' stamps are their times in the script (to the tick: 23,990.4 a ms)", len(ons) == len(gates) and not bad, bad[:3])

# 2. the sound: KBD TRIG OUT's fall, the engine's TRIG_DELAY after the frame each gate was played at
f = wave.open(os.path.join(TMP, "ev.wav"))
x = np.frombuffer(f.readframes(f.getnframes()), np.int16).astype(float).reshape(-1, 2)[:, 0]
span = np.percentile(x, 99.5) - np.percentile(x, 0.5)
steps = LT.find_steps(x, 0.3 * span)
gf = np.array([f for p, s, f in ev if (p >> 8 & 0xF0) == 0x90 and (p >> 24 & 127)])
d = np.array([steps[np.argmin(np.abs(steps - g - LT.TRIG_DELAY))] - g for g in gf]) if len(steps) else np.array([])
check("%d falls of KBD TRIG OUT for %d gates, each %.2f samples after its gate's frame (TRIG_DELAY %.2f; the engine's "
      "spread, 0.5): mean %.2f, min %.2f, max %.2f" % (len(steps), len(gf), LT.TRIG_DELAY, LT.TRIG_DELAY,
                                                      d.mean() if len(d) else 0, d.min() if len(d) else 0, d.max() if len(d) else 0),
      len(steps) == len(gf) == 90 and np.abs(d - LT.TRIG_DELAY).max() < 1.0, (len(steps), len(gf)))
# the gate's frame against when it was sent: constant (to the frame's rounding), so the fall is too
sent = np.array([on for on, src in gates])
lag = (steps[:len(sent)] if len(steps) == len(sent) else np.zeros(len(sent))) - sent * 44.1
check("each fall at its note's time + %d frames + TRIG_DELAY, to within a frame (the arrival's own rounding to the frame)"
      % (L - 2 * HALF), len(steps) == len(sent) and np.abs(lag - (L - 2 * HALF) - LT.TRIG_DELAY).max() < 1.5,
      (lag.min(), lag.max()) if len(lag) else None)
print("%d checks, %d failed" % (checks, fails))
sys.exit(1 if fails else 0)
