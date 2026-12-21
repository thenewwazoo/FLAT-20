#!/usr/bin/env python3
"""SYNC OUT through the firmware's whole path (flat20.c on the host, tests/host.c): GLOBAL's SYNC OUT ON makes the DAC's
left channel SYNC OUT *, a jack normalled to MIDI CLK *: a pulse every 12 MIDI clocks (2 PPQN, the Pocket Operator's and
the volca's), the first at the first 0xF8 after 0xFA (not at the 0xFA too: that would step a PO twice at a start),
whatever the MG does. A cable in SYNC OUT * replaces the normal; with SYNC OUT OFF nothing reaches the left channel,
cable or not (a preset cannot take it). The host logs each pulse's first frame (frames since boot); an event that
arrives at frame a is played at a + EV_L, and a clock pulse starts at the 32-frame call that frame falls in."""
import os, re, subprocess, sys, tempfile
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fm1_patch as T

TMP = tempfile.mkdtemp()
BIN = os.path.join(TMP, "flat20")
HALF = 256
L = 2 * HALF + 2                                 # flat20.c EV_L
FS = 44100
fails = checks = 0
def check(name, cond, detail=""):
    global fails, checks
    checks += 1; fails += not cond
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  [" + str(detail) + "]"))

subprocess.check_call(["cc", "-O2", "-w", "-DDINGHY_HOST", '-DAPP_VER="dev"', "-Ifirmware/hal", "-Ifirmware/src",
                       "-Ifirmware/gen", "-o", BIN, "firmware/src/flat20.c"], cwd=ROOT)

GLO, K1, K2 = 7, 2, 3                            # (the FM-1's GLOBAL button; KNOB 1 picks a row, KNOB 2 sets it)
SYNC_ON = ["500 btn %d" % GLO, "600 enc %d 1" % K2, "700 btn %d" % GLO]
MG_MIDI = ["800 btn %d" % GLO, "850 enc %d 1" % K1, "900 enc %d 1" % K2, "950 btn %d" % GLO]
CLOCK = ["1000 midi 0xFA 0 0", "1010 clock 120 96"]   # Start, then 4 beats' clocks 10 ms later (every 20.8 ms)
def cable(a, b):
    m = T.messages(None, cab=[(T.jack_id(a), T.jack_id(b))])[0]
    return "300 sysex " + " ".join("%02X" % x for x in [0xF0] + m[1] + [0xF7])

def pulses(lines, end=3500):
    path = os.path.join(TMP, "s.txt")
    open(path, "w").write("\n".join(lines + ["%d end" % end]) + "\n")
    out = subprocess.run([BIN, os.path.join(TMP, "out"), path], capture_output=True, text=True, cwd=ROOT).stdout
    return [int(m) for m in re.findall(r"SYNC pulse at frame (\d+)", out)]

def due(t_ms):                                   # the frame a clock that arrived at t_ms pulses at: the first of its
    f = int(t_ms * FS / 1000) - 2 * HALF + L     # call (the frame playing then, 2 halves behind the clock, + EV_L)
    return f - f % 32

p = pulses(CLOCK)
check("SYNC OUT OFF (the default): MIDI clock comes in, the left channel carries no pulse", p == [], p)

p = pulses(SYNC_ON + CLOCK)
want = [due(1010 + 250 * k) for k in range(8)]
check("SYNC OUT ON, nothing in its jack (the normal, MIDI CLK *): a pulse every 12 clocks, 8 in 4 beats at 120 BPM",
      len(p) == 8, p)
check("... each at its clock's frame plus EV_L, the first at the first 0xF8 after 0xFA, none at the 0xFA",
      p == want, "got %s, want %s" % (p, want))

p2 = pulses(SYNC_ON + MG_MIDI + CLOCK + ["2000 enc 3 -40", "2100 enc 3 25"], end=3500)
check("... the same pulses with MG CLOCK on MIDI and its RATE turned: the tempo, not the MG", p2 == want,
      "got %s" % p2)

KEY = ["2000 keys %d" % (1 << 7), "2600 keys 0"]
p = pulses([cable("KBD TRIG OUT", "SYNC OUT *")] + SYNC_ON + CLOCK + KEY)
check("SYNC OUT ON, KBD TRIG OUT in its jack: the cable overrides the clock, one pulse for the key and no other",
      len(p) == 1 and p[0] > int(2000 * FS / 1000), p)

p = pulses([cable("KBD TRIG OUT", "SYNC OUT *")] + CLOCK + KEY)
check("SYNC OUT OFF with a cable in SYNC OUT *: still nothing on the left channel (a preset cannot take it)", p == [], p)

print("%d checks, %d failed" % (checks, fails))
sys.exit(1 if fails else 0)
