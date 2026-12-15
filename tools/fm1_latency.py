#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""How long a MIDI note takes from this computer to FLAT-20's sound, and how much that varies: notes sent to an FM-1 over
USB at known times while its USB audio is recorded, each note's onset found in the recording and set against when it
was sent.

  fm1_latency.py                            300 notes, the screen as it is
  fm1_latency.py --notes 500 --busy         ... with knob CCs flying all the while (the screen redraws its band)
  fm1_latency.py --page 7                   (a FLAT20_DIAG build: the screen to that page first, over CC 3; 7 has no scope)
  fm1_latency.py --save                     (a FLAT20_DIAG build: a flash save every 2.5 s, over CC 9)
  --ioi LO HI   the time from one note to the next, ms, at random between them (default 80 150: never locked to the
                5.8 ms block)      --gate MS  how long each note is held (default 30)
  --wav FILE    keep the recording     --json FILE  every note's figures     --port NAME, --device NAME (default: FM-1, Felucca)

The sound: KBD TRIG OUT patched into LINE OUT * (the FM-1's own output), every knob as INIT has it, VOLUME 0. The
keyboard's trigger falls from +5 V to 0 V 375 samples after the render takes the gate (IC13 / C17 delay it 8.4 ms;
tests/render.c, 600 notes at random times: 375.06 on average, std 0.5, all within 373.4 .. 375.3: the engine's own), a
step from rest that nothing else in the patch makes, the same whatever the oscillators' phase (an envelope's onset moves
by a millisecond with EG2's state). The step is found where it crosses halfway (to a fraction of a sample).

Times: each note's send time is time.monotonic() just before mido sends it (the call takes some 20 us). The recording's
samples are put on the same clock by PortAudio's own stamps: each callback's inputBufferAdcTime (CoreAudio's host time
of the buffer's first sample, as its driver reckons it, in the clock of stream.time) and its place in the recording; a
straight line through them all (the FM-1's 44.1 kHz against the Mac's clock) maps a sample to a time. The tool checks
that stream.time and time.monotonic() are one clock (on macOS both are mach_absolute_time) and prints the line's
residuals. The recording runs at the device's own rate (the Mac's setting, 48 kHz as it comes: no converter on the Mac;
the FM-1 resamples). A FLAT20_DIAG build counts its frames on the right channel (platform.c): then every sample is put
on the FM-1's own frame count, the line is drawn through the callbacks' stamps against those frames (the USB ring's
slips, frames dropped or sent twice, are then no error), and each onset's frame says which of the render's 32-frame
calls took the gate. So the latency is to the moment CoreAudio says the sample was made: the FM-1's own path from its render to
USB (a half buffer, 256 frames, and the ring) is in it, as an offset CoreAudio's latency figures may not exactly
remove. Its spread is the point: the onset's place in the recording against the note's send time.

It prints, over all notes: the latency (send to the step, less the 375 samples the trigger takes: to the frame the
render played the gate at), its mean, std, min, max; where the onsets land within the render's 32-frame calls and
256-frame blocks (since 0.7 an event is played at its own frame, EV_L after it arrived: anywhere in a call); and, from a
FLAT20_DIAG build, the firmware's own timing of the same notes (DIAG: from the arrival stamp to the frame played, in
frames: EV_L every time unless late) and, with that, the latency split into the way to the FM-1 (sent to the arrival
stamp: the Mac's MIDI, USB's 1 ms frames, the FM-1's 2 kHz poll) and EV_L. The sound the FM-1 had goes back at the end."""
import argparse, contextlib, io, json, os, random, sys, tempfile, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fm1_patch as fp
import fm1_cpu as fc

FS = 44100
NOTE = 60
TRIG_DELAY = 375.06                # samples from the gate taken to KBD TRIG OUT's step at LINE OUT (tests/render.c, 600 notes)
PATCH = {"name": "LATENCY", "knobs": {}, "cables": [["KBD TRIG OUT", "LINE OUT *"]]}
CC_BUSY = 16 + fp.PARAMS.index("P_ESP_THR")   # (--busy: a knob nothing patched hears; each CC redraws the screen's band)


def fit_clock(stamps):
    """stamps [(frame, adc_time)] -> (t0, dt, residuals): time = t0 + frame * dt, a least-squares line"""
    import numpy as np
    f = np.array([s[0] for s in stamps], float)
    t = np.array([s[1] for s in stamps], float)
    A = np.vstack([np.ones_like(f), f]).T
    (t0, dt), *_ = np.linalg.lstsq(A, t, rcond=None)
    return t0, dt, t - (t0 + dt * f)


def find_steps(x, min_step):
    """the falling steps in x (a recording, one channel): their place, to a fraction of a sample, where each crosses
    halfway between the level before it and after it. A step: x falls by more than min_step within 4 samples"""
    import numpy as np
    x = np.asarray(x, float)
    d = x[4:] - x[:-4]
    cand = np.nonzero(d < -min_step)[0]
    out, last = [], -10**9
    for c in cand:
        if c < last + 64: continue                      # (one step: its first 4-sample fall)
        last = c
        lo_i, hi_i = max(0, c - 8), min(len(x), c + 16)
        before, after = np.median(x[lo_i:c + 1]), np.median(x[c + 8:hi_i])
        th = (before + after) / 2
        seg = x[c:c + 12]
        k = int(np.argmax(seg < th))
        if k == 0 or seg[k] >= th: continue
        i = c + k
        out.append(i - 1 + (x[i - 1] - th) / (x[i - 1] - x[i]))
    return np.array(out)


def frame_code(r, ratio=1.0):
    """is r a FLAT20_DIAG build's right channel (frame % 1024 - 512)? ratio: the FM-1's frames a recorded sample (1 at
    44.1 kHz; 44100 / 48000 when the FM-1 sends 48 kHz: its resampler (usb.c uac_tap48) draws the count's ramp between
    frames, a sample's rounding off it, ringing for a few samples where it wraps)"""
    import numpy as np
    r = np.asarray(r, float)
    if len(r) < 4096: return False
    d = np.diff(r)
    d -= 1024.0 * np.round(d / 1024.0)
    m = np.convolve(d, np.ones(16) / 16.0, mode="valid")
    return bool(np.mean(np.abs(m - ratio) < 0.2) > 0.8)


def frames_at(r, idx, ratio=1.0, half=48, t=None):
    """the FM-1's frame at each sample of idx (fractional, ascending): around each, the code less the ramp's slope, its
    median taken round the circle of 1024 (the rounding and a wrap's ringing left out); unwrapped from one to the next
    along the slope, or by the time between them (t: each one's time, s, roughly: so the frames the FM-1 sent nothing
    for, a flash erase holding everything up, count too); the USB ring's slips, frames dropped or sent twice, show as a
    jump"""
    import numpy as np
    r = np.asarray(r, float) + 512.0
    out, prev, prev_i = [], None, None
    for i in idx:
        k = int(i)
        lo, hi = max(0, k - half), min(len(r), k + half + 1)
        c = r[lo:hi] - ratio * (np.arange(lo, hi) - i)
        d = (c - c[len(c) // 2] + 512.0) % 1024.0 - 512.0
        v = c[len(c) // 2] + float(np.median(d))
        if prev is not None:
            want = prev + (ratio * (i - prev_i) if t is None else FS * (t[len(out)] - t[len(out) - 1]))
            v += 1024.0 * round((want - v) / 1024.0)
        out.append(v)
        prev, prev_i = v, i
    return np.array(out)


def fit_robust(f, t):
    """time = t0 + f * dt through (f, t), twice: the second time without what lay more than 5 MADs off the first"""
    import numpy as np
    f, t = np.asarray(f, float), np.asarray(t, float)
    keep = np.ones(len(f), bool)
    for _ in range(2):
        A = np.vstack([np.ones(keep.sum()), f[keep]]).T
        (t0, dt), *_ = np.linalg.lstsq(A, t[keep], rcond=None)
        res = t - (t0 + dt * f)
        mad = np.median(np.abs(res - np.median(res))) + 1e-9
        keep = np.abs(res) < 5 * 1.4826 * mad
    return t0, dt, res, keep


def analyse(x, r, stamps, sends, rate=FS):
    """the recording (x: left, the trigger; r: right), the callbacks' stamps [(first sample, adc time)] and the notes'
    send times -> figures. With a frame code in r: every sample on the FM-1's own clock (its frames against the stamps,
    one line), the onsets' frames within the render's calls; without: each sample by its own callback's stamp"""
    import numpy as np
    out = {}
    x = np.asarray(x, float)
    span = np.percentile(x, 99.5) - np.percentile(x, 0.5)
    steps = find_steps(x, 0.3 * span)
    sf = np.array([st[0] for st in stamps]); sa = np.array([st[1] for st in stamps])
    ratio = FS / float(rate)
    if r is not None and frame_code(r, ratio):
        q = np.concatenate([sf.astype(float), steps])
        o = np.argsort(q, kind="stable")
        k = np.clip(np.searchsorted(sf, q, side="right") - 1, 0, len(sf) - 1)
        tq = sa[k] + (q - sf[k]) / rate                      # (each one's time by its callback's stamp: to unwrap by)
        fq = np.empty(len(q)); fq[o] = frames_at(r, q[o], ratio, t=tq[o])
        fc, fs = fq[:len(sf)], fq[len(sf):]
        t0, dt, res, keep = fit_robust(fc, sa)
        tt = t0 + dt * fs
        g = fs - TRIG_DELAY                                  # (the frame the render took the gate at)
        out["clock"] = {"by": "frame code", "rate_hz": 1.0 / dt, "res_std_us": 1e6 * res[keep].std(),
                        "res_max_us": 1e6 * np.abs(res[keep]).max(), "dropped": int((~keep).sum()),
                        "slips": int(np.sum(np.abs(np.diff(fc) - ratio * np.diff(sf)) > 3)), "frames": int(round(fc[-1] - fc[0]))}
        out["phase32"] = [float(v) for v in ((g + 16) % 32 - 16)]
        out["call"] = [int(v) for v in np.floor(((g + 16) % 256) / 32) % 8]
    else:
        t0, dt, res = fit_clock(list(zip(sf, sa)))
        k = np.searchsorted(sf, steps, side="right") - 1
        tt = sa[k] + (steps - sf[k]) / rate
        dt = 1.0 / FS
        out["clock"] = {"by": "each callback's stamp", "rate_hz": 1.0 / ((sa[-1] - sa[0]) / (sf[-1] - sf[0])),
                        "res_std_us": 1e6 * res.std(), "res_max_us": 1e6 * np.abs(res).max()}
        out["phase32"] = [float(v) for v in np.mod(steps / ratio - TRIG_DELAY, 32)]
    lat = match(sends, tt)
    out["latency"] = [None if v is None else float(v - TRIG_DELAY * dt) for v in lat]
    out["steps"] = len(steps)
    return out


def match(sends, steps_t, lo=0.0, hi=0.07):
    """each send time to the first step at lo .. hi s after it (None: none there)"""
    import numpy as np
    out = []
    for ts in sends:
        k = np.searchsorted(steps_t, ts + lo)
        out.append(steps_t[k] - ts if k < len(steps_t) and steps_t[k] - ts <= hi else None)
    return out


def stats(v):
    import numpy as np
    v = np.array([x for x in v if x is not None], float)
    if not len(v): return None
    return {"n": int(len(v)), "mean": float(v.mean()), "std": float(v.std()), "min": float(v.min()), "max": float(v.max()),
            "p50": float(np.percentile(v, 50)), "p99": float(np.percentile(v, 99))}


def ms(s): return "n %d  mean %.3f ms  std %.3f  min %.3f  max %.3f  (median %.3f, 99 %% %.3f)" % (
    s["n"], 1e3 * s["mean"], 1e3 * s["std"], 1e3 * s["min"], 1e3 * s["max"], 1e3 * s["p50"], 1e3 * s["p99"])


def main():
    import numpy as np, sounddevice as sd
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="\n".join(__doc__.split("\n")[1:]))
    ap.add_argument("--port")
    ap.add_argument("--device", default="Felucca")
    ap.add_argument("--notes", type=int, default=300)
    ap.add_argument("--ioi", type=float, nargs=2, default=[80.0, 150.0])
    ap.add_argument("--gate", type=float, default=30.0)
    ap.add_argument("--busy", action="store_true")
    ap.add_argument("--busy-ms", type=float, default=10.0)
    ap.add_argument("--page", type=int)
    ap.add_argument("--save", action="store_true")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--wav")
    ap.add_argument("--json")
    a = ap.parse_args()
    random.seed(a.seed)

    fm = fp.FM1(a.port)
    st0 = fm.state()
    kept = os.path.join(tempfile.gettempdir(), "flat20-sound-%s.json" % time.strftime("%Y%m%d-%H%M%S"))
    open(kept, "w").write(json.dumps(fp.to_json(st0), indent=1) + "\n")
    print("the sound now: %02d %s%s (kept in %s)" % (st0["preset"] + 1, st0["name"], " *" if st0["edited"] else "", kept))
    name, knobs, cab = fc.build(PATCH)
    M = fm.mido.Message
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            fm.apply(knobs, cab)
        if a.page is not None:
            fm.out.send(M("control_change", control=3, value=a.page))
        # one clock? stream.time (PortAudio: CoreAudio's host time) against time.monotonic()
        frames, stamps, chunks, flags = [0], [], [], []
        def cb(indata, n, ti, status):
            stamps.append((frames[0], ti.inputBufferAdcTime, ti.currentTime))
            chunks.append(indata.copy())
            if status: flags.append((frames[0], str(status)))
            frames[0] += n
        dev = next(i for i, d in enumerate(sd.query_devices()) if a.device.lower() in d["name"].lower() and d["max_input_channels"] >= 1)
        rate = int(sd.query_devices(dev)["default_samplerate"])   # (the device's own: no converter on the Mac)
        stream = sd.InputStream(device=dev, samplerate=rate, channels=2, dtype="int16", blocksize=64, latency="low", callback=cb)
        stream.start()
        offs = []
        for _ in range(50):
            m0 = time.monotonic(); s = stream.time; m1 = time.monotonic()
            offs.append(s - (m0 + m1) / 2)
            time.sleep(0.001)
        off = float(np.median(offs))
        print("clocks: stream.time - time.monotonic() = %.1f us (spread %.1f us over 50 reads)" % (off * 1e6, (max(offs) - min(offs)) * 1e6))
        time.sleep(0.6)
        fm.cpu_reset()                                       # (a FLAT20_DIAG build: DIAG starts over too)
        diag = [None]
        # the notes, at random times; CCs between them (--busy), a save every 2.5 s (--save)
        ev, t = [], time.monotonic() + 0.3
        for k in range(a.notes):
            ev.append((t, "on")); ev.append((t + a.gate / 1000.0, "off"))
            t += random.uniform(*a.ioi) / 1000.0
        t_end = t + 0.2
        if a.busy:
            tb, v = ev[0][0] - 0.1, 0
            while tb < t_end:
                ev.append((tb, "cc")); tb += a.busy_ms / 1000.0
        if a.save:
            tb = ev[0][0] + 1.0
            while tb < t_end:
                ev.append((tb, "save")); tb += 2.5
        ev.sort()
        sends, sendlen, cc_v = [], [], 60
        for when, what in ev:
            while True:
                now = time.monotonic()
                if now >= when: break
                if when - now > 0.002: time.sleep(0.0005)
            if what == "on":
                t0 = time.monotonic(); fm.out.send(M("note_on", note=NOTE, velocity=100)); t1 = time.monotonic()
                sends.append(t0); sendlen.append(t1 - t0)
            elif what == "off":
                fm.out.send(M("note_off", note=NOTE, velocity=0))
            elif what == "cc":
                cc_v ^= 1; fm.out.send(M("control_change", control=CC_BUSY, value=cc_v))
            else:
                fm.out.send(M("control_change", control=9, value=127))
            for m in fm.inp.iter_pending():
                if m.type == "sysex" and fp.parse_diag(m.data): diag[0] = fp.parse_diag(m.data)
        time.sleep(0.3)
        t_diag = time.time() + 2.5
        while time.time() < t_diag:                          # (the DIAG after the last note, if the build sends one)
            m = fm.inp.poll()
            if m is None: time.sleep(0.005); continue
            if m.type == "sysex" and fp.parse_diag(m.data): diag[0] = fp.parse_diag(m.data); break
        stream.stop(); stream.close()
    finally:
        with contextlib.redirect_stdout(io.StringIO()):
            try:
                fm.send(fc.restore_messages(fm.state(), st0))
                back = fm.state(timeout=2.5, newer=True)
                if not (back["n"] == st0["n"] and back["cab"] == st0["cab"] and back["preset"] == st0["preset"]):
                    fm.send(fc.restore_messages(fm.state(), st0, full=True))
            except SystemExit:
                pass
    back = fm.state()
    print("the sound is back: %02d %s" % (st0["preset"] + 1, st0["name"]) if back["n"] == st0["n"] and back["cab"] == st0["cab"]
          and back["preset"] == st0["preset"] else "the sound was not all put back: python3 tools/fm1_patch.py write %s" % kept)

    xr = np.concatenate(chunks)
    x, r = xr[:, 0], xr[:, 1]
    if a.wav:
        import wave
        w = wave.open(a.wav, "wb"); w.setnchannels(2); w.setsampwidth(2); w.setframerate(rate); w.writeframes(xr.astype("<i2").tobytes()); w.close()
    res = analyse(x, r, [(f, ad - off) for f, ad, _ in stamps], sends, rate)
    c = res["clock"]
    print("recording: %d samples at %d Hz, %d callbacks%s; on the FM-1's clock by %s: %.3f Hz by the Mac's; stamps off the line std %.1f "
          "us, worst %.1f%s" % (len(x), rate, len(stamps), (", %d flagged (%s)" % (len(flags), flags[0][1])) if flags else "", c["by"],
                                c["rate_hz"], c["res_std_us"], c["res_max_us"],
                                "; %d slips of the USB ring in %d frames" % (c["slips"], c["frames"]) if "slips" in c else ""))
    lat = res["latency"]
    s = stats(lat)
    miss = sum(v is None for v in lat)
    print("steps found %d for %d notes (%d without one); mido's send took %.0f us at most" % (res["steps"], len(sends), miss, 1e6 * max(sendlen)))
    if s: print("latency, sent to the frame the render took the gate at: " + ms(s))
    ph = np.array(res["phase32"])
    if len(ph):
        print("the gate's frame against the render's 32-frame calls%s: mean %.2f, std %.2f, min %.2f, max %.2f" % (
              " (0: a call's first frame)" if "call" in res else " (recording's frames: the USB ring's slips move it)",
              ph.mean(), ph.std(), ph.min(), ph.max()))
    if "call" in res:
        print("... which of a block's 8 calls took it: %s" % " ".join(str(int(n)) for n in np.bincount(res["call"], minlength=8)))
    evl = None
    if diag[0]:
        d = diag[0]
        for k, what in (("midi", "MIDI (USB, TRS)"), ("key", "the keys"), ("main", "the main loop's (encoders, presets)")):
            q = d[k]
            if q["n"]:
                print("firmware (DIAG): %s, arrival to the frame played: n %d  mean %.3f frames  min %d  max %d%s" % (
                      what, q["n"], q["mean"], q["min"], q["max"], "  (every one the same)" if q["min"] == q["max"] else ""))
        if d["midi"]["n"] and d["midi"]["min"] == d["midi"]["max"]:
            evl = d["midi"]["min"]
        print("firmware (DIAG): page %d; flash saves %d, the longest %.1f ms; %d halves, the audio interrupt late enough "
              "for its clock to carry on at %d of them, %d gone by unseen" % (d["page"], d["saves"], d["save_us"] / 1000.0,
                                                                              d["halves"], d["late"], d["missed"]))
    if s and evl is not None:
        # the firmware plays each note EV_L frames after its arrival (DIAG: every one): the rest is the way to it, the
        # Mac's MIDI and USB (its 1 ms frames) and the FM-1's poll of EP1 (0.5 ms), plus CoreAudio's own offset
        frame = 1.0 / res["clock"]["rate_hz"] if res["clock"]["by"] == "frame code" else 1.0 / FS
        part = [None if v is None else v - evl * frame for v in lat]
        print("sent to the firmware's arrival stamp (latency less EV_L = %d frames, %.3f ms): %s" % (evl, 1e3 * evl * frame, ms(stats(part))))
    if a.json:
        open(a.json, "w").write(json.dumps({"args": vars(a), "sends": sends, "offset_s": off, "stats": s, "diag": diag[0],
                                            "flags": flags, **res}, indent=1) + "\n")


if __name__ == "__main__":
    main()
