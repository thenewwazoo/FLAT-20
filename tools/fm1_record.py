#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Record a session on a connected FM-1, then film its screen from the recording afterwards: a demo video.

  fm1_record.py record DIR [--keyboard NAME] [--no-audio]
        Listen to the FM-1 until Ctrl-C: everything it sends over USB MIDI (the panel link's STATE and LIVE, the notes of
        its own keys), and its USB audio (DIR/audio.wav). --keyboard: a MIDI keyboard plugged into this computer, passed
        through to the FM-1 and logged as it goes (a substring of its port name; --ports lists them). A keyboard on the
        FM-1's TRS jack works too, without it: its notes are read back from LIVE (to the 33 ms the link sends).
        -> DIR/session.jsonl
  fm1_record.py render DIR [--fps 30] [--size 720] [--host-audio] [--keep-frames]
        Replay DIR/session.jsonl into FLAT-20 running on this computer (tests/host.c, the same firmware source) and film its
        screen: DIR/demo.mp4, with the FM-1's own recorded sound (--host-audio: the host's render of it instead).
        Also DIR/replay.txt, the host script it made (tests/run_host.sh takes it).
  --port NAME (default: the first port with FM-1 in its name), --ports to list them

What the replay knows. The link carries the sound (every knob to the sixteenth, the cables, the preset and its name, the
octave, HOLD, SAVE), the wheel, the switch and the key, and (VIEW, from 0.5.2) the page, the patch page's chosen cable
and SEL held; the keyboard's MIDI is replayed as sent. So the screen comes back as it was, but for what the engine does
on its own time: a scope's wave and the MG lamp run on this computer's clock, not the FM-1's. A firmware before VIEW
leaves the page to be guessed: a knob turned shows its page (a cable changed: the patch page), and the replay goes there
as it moves. Knobs moved by another program over MIDI (the Mac app, fm1_patch.py) are replayed as such. The firmware
built here must be the one on the FM-1 (its counts are checked).
"""
import argparse, json, os, shutil, struct, subprocess, sys, tempfile, threading, time, wave

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fm1_patch as fp                                   # (the schema, read from the firmware source; parse_state)

PARAMS, NPARAM, NCABLE, FINE, NSRC, NDST = fp.PARAMS, fp.NPARAM, fp.NCABLE, fp.FINE, fp.NSRC, fp.NDST
NPRESET = fp.NPRESET
PAGE_OF = {PARAMS.index(p): pg for pg, ps in enumerate(fp.PAGES) for p in ps if p != "0"}
NPAGE, PG_PATCH, PAGE0 = len(fp.PAGES), len(fp.PAGES) - 1, 4      # (flat20.c: NPAGE, PG_PATCH, app_main's page = 4)
# the FM-1 build's ids (platform.c)
BTN_OCT_DOWN, BTN_OCT_UP, BTN_SEL, BTN_SAVE, BTN_PLAY, BTN_REC = 0, 1, 3, 9, 12, 13
ENC_SELECT, ENC_KNOB1 = 0, 2
T0 = 2500          # host ms the recording starts at: after the splash and a PROGRAM name from setting it up
WINDOW = 250       # ms: a change on the link this soon after the keyboard sent its like is the keyboard's doing
LIVE, VIEW = 2, 4

def is_enum(i): return fp.KIND[PARAMS[i]][0] == "K_ENUM"

# ---------------------------------------------------------------------------------------------------- record
def record(a):
    import mido
    d = a.dir
    os.makedirs(d, exist_ok=True)
    ins, outs = mido.get_input_names(), mido.get_output_names()
    pick = lambda names, s: next((n for n in names if s.lower() in n.lower()), None)
    fi, fo = pick(ins, a.port or "FM-1"), pick(outs, a.port or "FM-1")
    if not fi or not fo:
        raise SystemExit("no FM-1 among the MIDI ports (--ports lists them)\n  in:  %s\n  out: %s" % (ins, outs))
    kb = None
    if a.keyboard:
        ki = pick([n for n in ins if n != fi], a.keyboard)
        if not ki: raise SystemExit("no MIDI input like %r: %s" % (a.keyboard, ins))
        kb = mido.open_input(ki)
    fin, fout = mido.open_input(fi), mido.open_output(fo)
    log = open(os.path.join(d, "session.jsonl"), "w")
    lock = threading.Lock()
    t0 = time.monotonic()
    ms = lambda: round((time.monotonic() - t0) * 1000.0, 2)
    def put(obj):
        with lock:
            log.write(json.dumps(obj) + "\n")
    put({"meta": "fm1_record", "v": 1, "port": fi, "keyboard": kb.name if kb else None, "date": time.strftime("%Y-%m-%d %H:%M:%S"),
         "schema": [NPARAM, NSRC, NDST]})

    stream, wav, audio_t = None, None, [None]
    if not a.no_audio:
        try:
            import sounddevice as sd
            dev = next((i for i, x in enumerate(sd.query_devices()) if x["max_input_channels"] > 0 and
                        ("felucca" in x["name"].lower() or "fm-1" in x["name"].lower())), None)
            if dev is None:
                print("no FM-1 audio input found: recording MIDI only (render with --host-audio)")
            else:
                fs = int(sd.query_devices(dev)["default_samplerate"])
                wav = wave.open(os.path.join(d, "audio.wav"), "wb")
                wav.setnchannels(2); wav.setsampwidth(2); wav.setframerate(fs)
                def cb(x, n, ti, status):
                    if audio_t[0] is None:                 # the first frame's time, on the log's clock
                        audio_t[0] = ms() - n * 1000.0 / fs
                        put({"meta": "audio", "file": "audio.wav", "t": round(audio_t[0], 2), "fs": fs})
                    if status: put({"meta": "audio_status", "t": ms(), "s": str(status)})
                    wav.writeframes(x.tobytes())
                stream = sd.InputStream(device=dev, samplerate=fs, channels=2, dtype="int16", blocksize=1024, callback=cb)
                stream.start()
        except ImportError:
            print("sounddevice not installed: recording MIDI only (render with --host-audio)")

    import signal
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))   # (kill: stopped as Ctrl-C)
    print("recording %s%s%s -> %s  (Ctrl-C to stop)" % (fi, " + " + kb.name if kb else "", " + audio" if stream else "", d))
    n_state = 0
    try:
        while True:
            busy = False
            for m in fin.iter_pending():
                busy = True
                b = m.bytes()
                put({"t": ms(), "src": "fm1", "b": bytes(b).hex()})
                if m.type == "sysex" and fp.parse_state(m.data) is not None:
                    n_state += 1
                    if n_state == 1: print("the FM-1's state: got it, recording")
            if kb:
                for m in kb.iter_pending():
                    busy = True
                    if m.type in ("clock", "active_sensing", "sysex"): continue   # (the FM-1 takes no clock here; a SysEx from
                    fout.send(m)                                                  # a keyboard could be an update frame)
                    put({"t": ms(), "src": "kbd", "b": bytes(m.bytes()).hex()})
            if not busy: time.sleep(0.0005)
    except KeyboardInterrupt:
        pass
    if stream: stream.stop(); stream.close(); wav.close()
    put({"meta": "end", "t": ms()})
    log.close()
    print("\n%.1f s recorded%s. Next: %s render %s" % (ms() / 1000.0, "" if n_state else
          " (but no STATE came from the FM-1: is FLAT-20 running?)", sys.argv[0], d))

# ---------------------------------------------------------------------------------------------------- render
def load(path):
    ev, meta = [], {}
    for line in open(path):
        line = line.strip()
        if not line: continue
        o = json.loads(line)
        if "meta" in o: meta[o["meta"]] = o
        else: ev.append((o["t"], o["src"], bytes.fromhex(o["b"])))
    ev.sort(key=lambda e: e[0])
    return ev, meta

def parse_view(b):
    d = list(b[1:-1])
    if d[:5] != fp.HEAD or len(d) < 9 or d[5] != VIEW: return None
    return {"page": d[6], "sel": d[7], "fine": d[8] & 1}

def parse_live(b):
    d = list(b[1:-1])
    if d[:5] != fp.HEAD or len(d) < 12 or d[5] != LIVE: return None
    return {"gate": d[6], "note": d[7], "wheel": (d[8] << 7 | d[9]) - 127, "button": d[10]}

def patch_bytes(st):
    n = st["n"]
    p = bytes(x // FINE for x in n)
    f = bytes(x % FINE for x in n)
    cab = bytes(j for c in st["cab"] for j in c)
    name = st["name"].encode("ascii", "replace")[:12].ljust(12, b"\0")
    return p + cab + name + f                               # ms20_patch_t: p, cable, name, f (100 bytes)

def wheel_of(v):
    """flat20.c midi_in: a pitch bend's value (-8192..8191) -> the wheel (C's division, toward zero)"""
    x = v * 127 + (-4096 if v < 0 else 4096)
    x = -(-x // 8191) if x < 0 else x // 8191
    return max(-127, min(127, x))

def bend_for(w):
    """the pitch bend whose wheel is exactly w (-127..127)"""
    c = int(round(w * 8191 / 127))
    v = next(v for v in sorted(range(max(-8192, c - 80), min(8191, c + 80) + 1), key=lambda v: abs(v - c)) if wheel_of(v) == w)
    return v + 8192

def make_script(ev, meta):
    """the recording -> (host script lines, the bank as blob 0, where the recording starts, its end): see the module's
    words on what is known and what is guessed"""
    first = next(((t, s) for t, src, b in ev if src == "fm1" and b[0] == 0xF0
                  for s in [fp.parse_state(b[1:-1])] if s), None)
    if not first: raise SystemExit("no STATE from the FM-1 in the recording: nothing to replay")
    ts0, init = first
    out = []
    at = lambda t: T0 + max(0, int(round(t - ts0)))
    def midi(t, st, d1, d2): out.append((t, "midi 0x%02X %d %d" % (st, d1, d2)))
    def btn(t, b): out.append((t, "btn %d" % b))
    def enc(t, e, n): out.append((t, "enc %d %d" % (e, n)))

    # the bank: each preset as first seen unedited (as the FM-1 loads it); the first STATE's whatever it is
    bank = {}
    for t, src, b in ev:
        if src == "fm1" and b[0] == 0xF0:
            s = fp.parse_state(b[1:-1])
            if s and not s["edited"] and s["preset"] not in bank: bank[s["preset"]] = s
    bank.setdefault(init["preset"], init)
    blank = dict(init)
    blob = struct.pack("<I", 0) + b"".join(patch_bytes(bank.get(i, blank)) for i in range(NPRESET))
    model_bank = {i: dict(bank.get(i, blank)) for i in range(NPRESET)}

    # the first page: that of the first turn seen
    page0 = None
    prev = init
    for t, src, b in ev:
        if t < ts0 or src != "fm1" or b[0] != 0xF0: continue
        s = fp.parse_state(b[1:-1])
        if not s: continue
        if s["preset"] == prev["preset"]:
            ch = [i for i in range(NPARAM) if s["n"][i] != prev["n"][i]]
            if ch: page0 = PAGE_OF[ch[0]]; break
            if s["cab"] != prev["cab"]: page0 = PG_PATCH; break
        prev = s
    page0 = PAGE0 if page0 is None else page0
    # a firmware that says what its screen shows (VIEW): no guessing
    vw = [(t, v) for t, src, b in ev if src == "fm1" and b[0] == 0xF0 for v in [parse_view(b)] if v]
    view0 = next((v for t, v in reversed(vw) if t <= ts0), vw[0][1] if vw else None)
    if view0: page0 = view0["page"]
    live0 = next((l for t, src, b in reversed([e for e in ev if e[0] <= ts0]) if src == "fm1" and b[0] == 0xF0
                  for l in [parse_live(b)] if l), None)

    # set the host up as the FM-1 was (host ms, before T0); its settings start at preset 1 (index), octave 0, HOLD off
    cur = {"st": dict(init), "page": PAGE0, "sel": 0, "wheel": 0, "button": 0, "note": None, "nrpn": None}
    t = 100
    if init["preset"] != 1: out.append((t, "midi 0xC0 %d 0" % init["preset"])); t += 100
    for _ in range(abs(init["octave"])):
        btn(t, BTN_OCT_UP if init["octave"] > 0 else BTN_OCT_DOWN); t += 60
    if init["edited"]:                                     # (a knob set to itself: the SAVE lamp lit, nothing else)
        i = next(i for i in range(NPARAM) if init["n"][i] % FINE == 0)
        midi(t, 0xB0, 16 + i, init["n"][i] // FINE); t += 20
    def goto(t, pg):
        if pg == cur["page"]: return
        dlt = (pg - cur["page"]) % NPAGE
        enc(t, ENC_SELECT, dlt if dlt <= NPAGE // 2 else dlt - NPAGE)
        cur["page"] = pg
    def choose(t, k):                                      # (the patch page's KNOB 1: on that page only)
        if k == cur["sel"] or cur["page"] != PG_PATCH: return
        dlt = (k - cur["sel"]) % NCABLE
        enc(t, ENC_KNOB1, dlt if dlt <= NCABLE // 2 else dlt - NCABLE); cur["sel"] = k
    if view0 and view0["sel"]:
        goto(t, PG_PATCH); t += 60; choose(t, view0["sel"]); t += 60
    if view0 and view0["fine"]:
        out.append((t, "btndown %d" % BTN_SEL)); cur["fine"] = 1
    cur.setdefault("fine", 0)
    def wheel(t, w):
        v = bend_for(w); midi(t, 0xE0, v & 127, v >> 7); cur["wheel"] = w
    goto(t, page0); t += 60
    if live0:
        if live0["wheel"]: wheel(t, live0["wheel"]); t += 20
        if live0["button"]: out.append((t, "btndown %d" % BTN_REC)); cur["button"] = 1
    assert t < T0

    # then the recording, in its own time
    last = {}                                              # what the keyboard last touched: "note", "wheel", "button",
    def touched(k, t): last[k] = t                         # "pc", "hold", ("knob", i) -> its time
    def explained(k, t): return k in last and t - last[k] <= WINDOW
    kb_nrpn = [127, 127]
    nsx = 0
    end = ts0
    for t_rec, src, b in ev:
        if t_rec < ts0: continue
        end = max(end, t_rec)
        t = at(t_rec)
        st = b[0]
        if src == "kbd":
            if st >= 0xF0 or len(b) < 2: continue
            ty = st & 0xF0
            d1, d2 = b[1], b[2] if len(b) > 2 else 0
            midi(t, st, d1, d2)
            if ty in (0x80, 0x90): touched("note", t)
            elif ty == 0xE0: touched("wheel", t)
            elif ty == 0xC0: touched("pc", t)
            elif ty == 0xB0:
                if d1 in (1, 2): touched("wheel", t)
                elif d1 == 64: touched("button", t)
                elif d1 == 123: touched("note", t); touched("hold", t)
                elif 16 <= d1 < 16 + NPARAM: touched(("knob", d1 - 16), t)
                elif d1 == 99: kb_nrpn[0] = d2
                elif d1 == 98: kb_nrpn[1] = d2
                elif d1 == 6 and kb_nrpn[0] == 1 and kb_nrpn[1] < NPARAM: touched(("knob", kb_nrpn[1]), t)
            continue
        # the FM-1
        if st & 0xF0 in (0x80, 0x90) and len(b) == 3:        # its own keys
            midi(t, st, b[1], b[2]); touched("note", t)
            continue
        if st != 0xF0: continue
        s = fp.parse_state(b[1:-1])
        if s:
            c = cur["st"]
            if s["preset"] != c["preset"]:
                if not explained("pc", t): midi(t, 0xC0, s["preset"], 0)
                c = cur["st"] = dict(model_bank[s["preset"]])
            if s["octave"] != c["octave"]:
                for _ in range(abs(s["octave"] - c["octave"])):
                    btn(t, BTN_OCT_UP if s["octave"] > c["octave"] else BTN_OCT_DOWN); t += 15
            ch = [i for i in range(NPARAM) if s["n"][i] != c["n"][i]]
            sent_fine = False
            for i in ch:
                if explained(("knob", i), t): continue
                if not view0: goto(t, PAGE_OF[i])
                n = s["n"][i]
                midi(t, 0xB0, 16 + i, n // FINE)
                if n % FINE and not is_enum(i):
                    midi(t, 0xB0, 99, 1); midi(t, 0xB0, 98, i); midi(t, 0xB0, 6, n % FINE); sent_fine = True
            if sent_fine: midi(t, 0xB0, 99, 127); midi(t, 0xB0, 98, 127)
            if s["cab"] != c["cab"]:
                if not view0:
                    goto(t, PG_PATCH)
                    choose(t, next(k for k in range(NCABLE) if s["cab"][k] != c["cab"][k]))
                if nsx < 256:
                    data = fp.HEAD + [fp.CABLES, NSRC, NDST] + [j for cc in s["cab"] for j in cc]
                    out.append((t, "sysex " + " ".join("%02X" % x for x in [0xF0] + data + [0xF7]))); nsx += 1
                elif nsx == 256:
                    print("more than 256 cable changes: the host takes no more, the rest are left out"); nsx += 1
            if not c["edited"] and s["edited"] and not ch and s["cab"] == c["cab"]:   # (a turn against the end stop: only
                i = next(i for i in range(NPARAM) if s["n"][i] % FINE == 0)          # the SAVE lamp; a knob set to itself)
                midi(t, 0xB0, 16 + i, s["n"][i] // FINE)
            if c["edited"] and not s["edited"] and s["preset"] == c["preset"] and not ch and s["cab"] == c["cab"]:
                btn(t, BTN_SAVE)                           # (SAVE: the sound into the bank, the lamp out)
                model_bank[s["preset"]] = dict(s)
            cur["st"] = dict(s)
            continue
        v = parse_view(b)
        if v:
            goto(t, v["page"])
            choose(t, v["sel"])
            if v["fine"] != cur["fine"]:
                out.append((t, "%s %d" % ("btndown" if v["fine"] else "btnup", BTN_SEL))); cur["fine"] = v["fine"]
            continue
        l = parse_live(b)
        if l:
            if l["wheel"] != cur["wheel"]:
                if not explained("wheel", t): wheel(t, l["wheel"])
                cur["wheel"] = l["wheel"]
            if l["button"] != cur["button"]:
                if not explained("button", t): out.append((t, "%s %d" % ("btndown" if l["button"] else "btnup", BTN_REC)))
                cur["button"] = l["button"]
            # the key, when nothing sent as MIDI explains it (a keyboard on the TRS jack)
            want = l["note"] if l["gate"] and l["note"] < 127 else None
            if want != cur["note"] and not explained("note", t):
                if want is not None: midi(t, 0x90, want, 100)
                if cur["note"] is not None: midi(t, 0x80, cur["note"], 0)
            cur["note"] = want
    return out, blob, ts0, end

def add_hold(out, ev, ts0):
    """HOLD (PLAY) from STATE's flags bit 0: pressed when it changes and no all-notes-off explains it"""
    prev, kb123 = None, []
    for t_rec, src, b in ev:
        if t_rec < ts0: continue
        if src == "kbd" and len(b) == 3 and b[0] & 0xF0 == 0xB0 and b[1] == 123: kb123.append(t_rec)
        if src != "fm1" or b[0] != 0xF0: continue
        d = list(b[1:-1])
        if d[:5] != fp.HEAD or d[5] != fp.STATE: continue
        h = d[9 + 2 * NPARAM + 2 * NCABLE + 1] & 1
        if prev is not None and h != prev and not (not h and any(0 <= t_rec - k <= WINDOW for k in kb123)):
            out.append((T0 + int(round(t_rec - ts0)), "btn %d" % BTN_PLAY))
        if prev is None and h:
            out.append((500, "btn %d" % BTN_PLAY))
        prev = h

def replay(d, fps, say=print):
    """DIR/session.jsonl -> DIR/replay.txt, DIR/bank.bin, and the host's film of it in DIR/frames (f-NNNNN.ppm, a frame
    every 1/fps s from host ms 0; the recording starts at T0) and its sound (f.wav). Returns (frames prefix, the
    recording's first STATE on its own clock, the recording's meta lines)"""
    ev, meta = load(os.path.join(d, "session.jsonl"))
    sch = meta.get("fm1_record", {}).get("schema")
    if sch and sch != [NPARAM, NSRC, NDST]:
        raise SystemExit("recorded with a firmware of %s knobs/outputs/inputs; this tree has %s" % (sch, [NPARAM, NSRC, NDST]))
    out, blob, ts0, end = make_script(ev, meta)
    add_hold(out, ev, ts0)
    end_rec = max(end, meta.get("end", {}).get("t", end))
    end_ms = T0 + int(round(end_rec - ts0)) + 200
    out.sort(key=lambda x: x[0])
    script = os.path.join(d, "replay.txt")
    with open(script, "w") as f:
        f.write("# made by tools/fm1_record.py from session.jsonl: the recording starts at %d ms\n" % T0)
        for t, line in out: f.write("%d %s\n" % (t, line))
        f.write("%d end\n" % end_ms)
    blob_path = os.path.join(d, "bank.bin")
    open(blob_path, "wb").write(blob)
    say("%d events, %.1f s -> %s" % (len(out), (end_ms - T0) / 1000.0, script))

    # the firmware on this computer (as tests/run_host.sh builds it)
    work = os.path.join(d, "frames")
    shutil.rmtree(work, ignore_errors=True); os.makedirs(work)
    exe = os.path.join(work, "flat20")
    subprocess.run(["cc", "-O2", "-w", "-DDINGHY_HOST", "-DAPP_VER=\"rec\"", "-Ifirmware/hal", "-Ifirmware/src",
                    "-Ifirmware/gen", "-o", exe, "firmware/src/flat20.c"], cwd=ROOT, check=True)
    blob_run = os.path.join(work, "bank.bin")
    shutil.copy(blob_path, blob_run)                       # (a SAVE in the replay writes it)
    prefix = os.path.join(work, "f")
    say("replaying (a frame every 1/%d s) ..." % fps)
    with open(os.path.join(work, "host.log"), "w") as lg:
        subprocess.run([exe, prefix, script, str(fps)], check=True, stdout=lg,
                       env=dict(os.environ, DINGHY_BLOB0=blob_run))
    return prefix, ts0, meta

def render(a):
    d = a.dir
    prefix, ts0, meta = replay(d, a.fps)
    work = os.path.dirname(prefix)

    # the film from T0 (the setting up cut), and the sound from the same moment of the recording
    mp4 = os.path.join(d, "demo.mp4")
    skip = "%.3f" % (T0 / 1000.0)
    cmd = ["ffmpeg", "-y", "-loglevel", "error", "-framerate", str(a.fps), "-ss", skip, "-i", prefix + "-%05d.ppm"]
    aud = meta.get("audio")
    if a.host_audio or not aud or not os.path.exists(os.path.join(d, aud["file"])):
        if not a.host_audio: print("no recorded audio: the host's sound instead")
        cmd += ["-ss", skip, "-i", prefix + ".wav"]
    else:
        off = (aud["t"] - ts0) / 1000.0                   # the audio's start on the recording's clock
        cmd += (["-ss", "%.3f" % -off] if off < 0 else ["-itsoffset", "%.3f" % off]) + ["-i", os.path.join(d, aud["file"])]
    cmd += ["-map", "0:v", "-map", "1:a", "-vf", "scale=%d:%d:flags=neighbor" % (a.size, a.size),
            "-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "18", "-c:a", "aac", "-b:a", "256k", "-shortest", mp4]
    subprocess.run(cmd, check=True)
    if not a.keep_frames: shutil.rmtree(work)
    print("film -> %s" % mp4)

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ports", action="store_true", help="list the MIDI ports")
    sub = ap.add_subparsers(dest="cmd")
    r = sub.add_parser("record"); r.add_argument("dir"); r.add_argument("--port"); r.add_argument("--keyboard")
    r.add_argument("--no-audio", action="store_true")
    v = sub.add_parser("render"); v.add_argument("dir"); v.add_argument("--fps", type=int, default=30)
    v.add_argument("--size", type=int, default=720); v.add_argument("--host-audio", action="store_true")
    v.add_argument("--keep-frames", action="store_true")
    a = ap.parse_args()
    if a.ports:
        import mido
        print("in:  %s\nout: %s" % (mido.get_input_names(), mido.get_output_names())); return
    if a.cmd == "record": record(a)
    elif a.cmd == "render": render(a)
    else: ap.print_help()

if __name__ == "__main__":
    main()
