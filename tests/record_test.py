#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""tools/fm1_record.py, without an FM-1: FLAT-20 on this computer (tests/host.c) plays the FM-1, its panel link (what it
prints as SysEx out, and its keys' MIDI out) is taken as a recording, the recording is replayed, and the replay's
screen must be the one the first run showed, frame by frame: its knob band and its status bar (the scopes and the MG
lamp run on the engine's own time, so they are left out)."""
import json, os, re, shutil, subprocess, sys, tempfile
from PIL import Image, ImageChops

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fm1_record as rec

FPS = 20
fails = checks = 0
def check(name, cond, detail=""):
    global fails, checks
    checks += 1
    fails += not cond
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  [" + str(detail) + "]"))

# the FM-1's ids (platform.c): buttons OCT- 0, OCT+ 1, FX 2, SEL 3, ENV 4, LFO 5, EDIT 6, HOME 8, SAVE 9, PLAY 12, REC 13;
# encoders SELECT 0, ALGORITHM 1, KNOB 1..4 2..5, PRESETS 6
SESSION = """
300 keys 0x80
600 enc 3 -2
900 keys 0
1100 btn 8
1700 btn 8
2300 enc 2 1
2600 btn 4
3000 btndown 3
3100 enc 3 3
3300 btnup 3
3600 keys 0x800
3900 enc 1 6
4200 enc 1 -10
4500 keys 0
4800 btn 1
5100 btn 6
5400 enc 2 3
5700 enc 3 2
6000 enc 4 5
6300 btn 6
6600 btn 5
6900 btn 12
7200 keys 0x4
7500 keys 0
7800 btn 9
8100 btndown 13
8400 btnup 13
8700 enc 6 2
9300 btn 2
9600 enc 0 -3
10000 end
"""

def main():
    tmp = tempfile.mkdtemp()
    try:
        dev = os.path.join(tmp, "device")
        os.makedirs(dev)
        exe = os.path.join(dev, "flat20")
        subprocess.check_call(["cc", "-O2", "-w", "-DDINGHY_HOST", "-DAPP_VER=\"dev\"", "-Ifirmware/hal", "-Ifirmware/src",
                               "-Ifirmware/gen", "-o", exe, "firmware/src/flat20.c"], cwd=ROOT)
        open(os.path.join(dev, "s.txt"), "w").write(SESSION.strip() + "\n")
        out = subprocess.run([exe, os.path.join(dev, "f"), os.path.join(dev, "s.txt"), str(FPS)], cwd=ROOT,
                             capture_output=True, text=True, check=True).stdout
        sess = os.path.join(tmp, "session")
        os.makedirs(sess)
        n = 0
        with open(os.path.join(sess, "session.jsonl"), "w") as o:
            o.write(json.dumps({"meta": "fm1_record", "v": 1, "schema": [rec.NPARAM, rec.NSRC, rec.NDST]}) + "\n")
            for line in out.splitlines():
                m = re.match(r"\s*(\d+) ms  (SysEx|MIDI) out (.*)", line)
                if not m: continue
                x = m.group(3).split()
                b = bytes(int(v, 16) for v in x) if m.group(2) == "SysEx" else bytes([int(x[0], 16), int(x[1]), int(x[2])])
                o.write(json.dumps({"t": int(m.group(1)), "src": "fm1", "b": b.hex()}) + "\n")
                n += 1
            o.write(json.dumps({"meta": "end", "t": 10000}) + "\n")
        check("the device run sends the link (%d messages), VIEW among them" % n,
              n > 50 and " 03 04 " in out.replace("SysEx out F0 7D 46 32 30", " "), n)

        prefix, ts0, _ = rec.replay(sess, FPS, say=lambda *a: None)
        script = open(os.path.join(sess, "replay.txt")).read()
        check("the replay pages by SELECT (HOME, ENV, EDIT, LFO, FX: no knob turned)", script.count(" enc 0 ") >= 6,
              script.count(" enc 0 "))
        check("... holds SEL, and lets go", " btndown 3" in script and " btnup 3" in script)
        check("... chooses cable 3 on the patch page (KNOB 1)", " enc 2 3" in script)

        def frame(p, k): return Image.open("%s-%05d.ppm" % (p, k)).convert("RGB")
        def differs(a, b):
            d = ImageChops.difference(a, b).convert("L").point(lambda v: 255 if v > 16 else 0)
            d.paste(0, (11, 220, 19, 228))                 # (the MG lamp: the engine's own time)
            return d.crop((0, 0, 240, 120)).getbbox() or d.crop((0, 200, 240, 240)).getbbox()
        # original frame k (host ms 50 k) is replay ms T0 + 50 k - ts0: frame k + T0 / 50, give or take one (a frame is
        # taken as the millisecond starts, before the app draws it; the link sends a change up to 33 ms late)
        sh = rec.T0 // (1000 // FPS)
        bad = []
        for k in range(8, 10000 // (1000 // FPS) - 1):          # (from 400 ms: the first run's splash is gone)
            a = frame(os.path.join(dev, "f"), k)
            if all(differs(a, frame(prefix, k + sh + j)) for j in (-1, 0, 1)):
                bad.append(k * 1000 // FPS)
        check("the replay's screen is the device's, frame by frame (band and status bar, %d frames)" % (10000 // (1000 // FPS) - 9),
              not bad, bad[:20])
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("%d checks, %d failed" % (checks, fails))
    return 1 if fails else 0

if __name__ == "__main__":
    sys.exit(main())
