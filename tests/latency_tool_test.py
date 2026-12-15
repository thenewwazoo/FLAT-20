#!/usr/bin/env python3
"""tools/fm1_latency.py without an FM-1: its patch is what it says, it finds KBD TRIG OUT's step where the engine puts it
(tests/render.c), it reads a FLAT20_DIAG build's frame code through the USB ring's slips, and it gives back a latency put
into a made-up recording, on the FM-1's clock and on the callbacks' stamps alone; DIAG is read as ms20_link.h writes it."""
import os, random, subprocess, sys, tempfile, wave
import numpy as np
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fm1_patch as T
import fm1_latency as L

TMP = tempfile.mkdtemp()
fails = checks = 0
def check(name, cond, detail=""):
    global fails, checks
    checks += 1; fails += not cond
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  [" + str(detail) + "]"))

# the patch: INIT, VOLUME 0, KBD TRIG OUT into LINE OUT *
import fm1_cpu as C
name, k, cab = C.build(L.PATCH)
check("the patch: KBD TRIG OUT > LINE OUT *, VOLUME 0", [(T.jack_name(a), T.jack_name(b)) for a, b in cab] == [("KBD TRIG OUT", "LINE OUT *")]
      and k[T.knob_index("volume")] == 0)

# the engine: notes at random 32-frame boundaries, as the firmware takes a gate; the step 374.86 samples after
REN = os.path.join(ROOT, "build/host/render_lat")
subprocess.check_call(["cc", "-O2", "-w", "-Ifirmware/src", "-o", REN, "tests/render.c", "-lm"], cwd=ROOT)
random.seed(3)
ev, t, gates = [], 100.0, []
for n in range(80):
    on = round(t * 44.1 / 32) * 32 / 44.1
    ev += ["@%.4f" % on, "on=60", "@%.4f" % (on + 30), "off"]
    gates.append(int(round(on * 44.1)))
    t = on + random.uniform(80, 150)
wav = os.path.join(TMP, "lat.wav")
subprocess.run([REN, wav, "%.2f" % (t / 1000 + 0.2), "kbdtrig:lineout"] + ev, check=True, capture_output=True)
f = wave.open(wav); x = np.frombuffer(f.readframes(f.getnframes()), np.int16).astype(float)
span = np.percentile(x, 99.5) - np.percentile(x, 0.5)
steps = L.find_steps(x, 0.3 * span)
d = steps - np.array(gates)
check("80 notes: 80 steps, none at a note's end", len(steps) == 80, len(steps))
check("each %.2f samples after its gate on average (TRIG_DELAY), every one within 2" % L.TRIG_DELAY, len(d) == 80 and
      abs(d.mean() - L.TRIG_DELAY) < 0.3 and np.abs(d - L.TRIG_DELAY).max() < 2.0, len(d) == 80 and (d.mean(), d.min(), d.max()))

# a FLAT20_DIAG recording made up: the FM-1's frames from 5120 (a half buffer's start), its right channel the frame
# code; the USB ring drops 30 frames at 40000 and plays 20 again at 90000; CoreAudio stamps every 64 samples, 15 us of
# noise, the FM-1's clock 50 ppm fast against the Mac's; each note sent 2.5 .. 5.5 ms (at random) before the frame its
# gate lands on
F = np.arange(5120, 5120 + len(x) - 10)
keep = np.ones(len(F), bool); keep[40000:40030] = False
F = F[keep]
F = np.concatenate([F[:90000], F[89980:90000], F[90000:]])
r = ((F % 1024) - 512).astype(np.int16)
xs = x[F - 5120]                                     # (the left channel as the ring delivers it)
dt = (1.0 + 50e-6) / 44100.0
stamps = [(i, 100.0 + F[i] * dt + random.gauss(0, 15e-6)) for i in range(0, len(xs), 64)]
true = [random.uniform(0.0025, 0.0055) for _ in gates]
sends = [100.0 + (g + 5120) * dt - tl for g, tl in zip(gates, true)]
idx = np.arange(100, len(r) - 100, 37).astype(float)
Fc = L.frames_at(r, idx)
Fw = F[idx.astype(int)] - F[100] + Fc[0]                 # (the code counts the frames modulo 1024: from the first)
near = (np.abs(idx - 40000) < 60) | (np.abs(idx - 90000) < 60)
check("the frame code read back through the slips, frame for frame (but within 60 samples of a slip)", L.frame_code(r) and
      np.abs(Fc - Fw)[~near].max() < 1e-9 and np.abs(Fc - Fw).max() <= 3, np.abs(Fc - Fw).max())
check("... and nothing taken for one in a plain recording", not L.frame_code((x / 64).astype(np.int16)))
res = L.analyse(xs, r, stamps, sends)
lat = np.array(res["latency"], float)
check("on the FM-1's clock: every note's latency as made, to 0.05 ms", len(lat) == 80 and np.abs(lat - true).max() < 5e-5,
      len(lat) == 80 and np.abs(lat - true).max())
check("... the FM-1's rate by the Mac's clock found (its frames 50 ppm short of 44100 a second)", abs(res["clock"]["rate_hz"] - 44100 / (1 + 50e-6)) < 0.05,
      res["clock"])
check("... the gate on a call's first frame each time (within the engine's own 2 samples)", np.abs(res["phase32"]).max() < 2.0, max(np.abs(res["phase32"])))
want = [((g + 5120) % 256) // 32 for g in gates]
check("... and the call of the block it came in, as made", res["call"] == want, list(zip(res["call"], want))[:5])
check("... the slips counted", res["clock"]["slips"] == 2, res["clock"])
res2 = L.analyse(xs, None, stamps, sends)
lat2 = np.array(res2["latency"], float)
check("without the code (each callback's stamp): as made, to the stamps' noise and a sample (0.1 ms)",
      len(lat2) == 80 and np.abs(lat2 - true).max() < 1e-4, len(lat2) == 80 and np.abs(lat2 - true).max())
s = L.stats(res["latency"])
check("the figures: n, mean, std, min, max", s["n"] == 80 and abs(s["mean"] - np.mean(true)) < 5e-5 and abs(s["max"] - max(true)) < 5e-5)

# DIAG as ms20_link.h encodes it (tests/link_test.py checks the encoder): read back
u14 = lambda v: [v >> 7, v & 127]
u28 = lambda v: [v >> 21 & 127, v >> 14 & 127, v >> 7 & 127, v & 127]
dg = (T.HEAD + [6] + [0, 0, 3] + u14(514) + u14(514) + u28(1542) + [0, 1, 0] + u14(514) + u14(600) + u28(65878)
      + [0, 0, 0, 0, 0, 0, 0] + u28(0) + [7, 2, 3, 16, 34] + u28(300000) + u28(17) + [0, 3] + u28(139264 * 256 + 64))
q = T.parse_diag(dg)
check("DIAG read: the keys', MIDI's and the main loop's n, min, max, mean (frames); the page, the saves, the longest; the "
      "halves, the late entries, the missed halves, the period",
      q == {"page": 7, "saves": 2, "save_us": 3 << 14 | 16 << 7 | 34, "halves": 300000, "late": 17, "missed": 3, "period": 139264.25,
            "key": {"n": 3, "min": 514, "max": 514, "mean": 514.0}, "midi": {"n": 128, "min": 514, "max": 600, "mean": 65878 / 128},
            "main": {"n": 0, "min": 0, "max": 0, "mean": None}}, q)
print("%d checks, %d failed" % (checks, fails))
sys.exit(1 if fails else 0)
