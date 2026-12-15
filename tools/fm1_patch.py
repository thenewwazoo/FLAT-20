#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Read and write FLAT-20's sound on an FM-1 over USB MIDI: every knob (as its scale reads), the patch cables, the preset.

  fm1_patch.py read                         the sound now, section by section, in the words of the panel and the screen
  fm1_patch.py read -o sound.json           ... and kept as JSON (what write takes back)
  fm1_patch.py read --cpu-reset             the CPU peak of the next second only (STATE's cpu starts over first)
  fm1_patch.py write sound.json             set the FM-1 to it: only what differs is sent, then checked
  fm1_patch.py set highpass mg=4.5 "eg 2 hold time=0" "vco 1 wave form=saw"
                                            some knobs: a section and a knob as the panel names them (below)
  fm1_patch.py cables "s&h out > total" "mg out square > s&h clock"
                                            the whole patch panel, one cable each (none: every cable out)
  fm1_patch.py preset 7                     load a preset (1..27, as on the screen)
  fm1_patch.py names                        every knob and jack, by name
  fm1_patch.py diag --reset --seconds 60    a FLAT20_DIAG build: every event's way from its arrival (the key scan, USB,
                                            the TRS jack, the main loop) to the frame it was played at, in frames
  --port NAME (default: the first port with FM-1 in its name), --ports to list them

Names: a knob is its section's title and its own label, as on the panel and the FM-1's screen ("VOLTAGE CONTROLLED
HIGHPASS FILTER: MG/T.EXT"); a jack, as the patch page names it ("S&H CLOCK"). Any case, and enough of each word, in
order, to say which: "highpass mg", "eg 2 hold", "s&h cl". A section may also go by the panel's short form of it: VCO 1,
VCO 2, HP FILTER, LP FILTER, MG, EG 1, EG 2, ESP. Values: a dial 0..10, PITCH, MASTER TUNE and CV ADJUST -5..+5, a switch
by its mark (SAW, 8', ...). A value with one decimal or none ("7", "6.5") is a whole step, as the knob turns; with more
("6.998") it is to the sixteenth, as with SEL held.
Over MIDI: CC 16..51 (a knob's step), NRPN 1 / knob (its sixteenths), CABLES SysEx, program change; the FM-1's STATE
SysEx (firmware/src/ms20_link.h) to read, with the engine's CPU load (its longest 256-frame block since the last CPU
message, of the 5800 us there are: 100 % is a dropout). Nothing is saved to flash: press SAVE on the FM-1 to keep it in a preset."""
import argparse, json, os, re, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ---- the schema, from the firmware's own source: the knobs in the order the MIDI CCs count them, and the words the
# screen uses for each (flat20.c: LOOK, SECT, SRC_NAME, DST_NAME)
def _schema():
    h = open(os.path.join(ROOT, "firmware/src/ms20.h")).read()
    c = open(os.path.join(ROOT, "firmware/src/flat20.c")).read()
    block = lambda start: c[c.index(start):c.index("};", c.index(start))]
    body = re.sub(r"/\*.*?\*/", "", h[h.index("enum {\n    P_V1WAVE"):], count=0, flags=re.S)
    params = [n.strip() for n in body[body.index("{") + 1:body.index("MS_NPARAM")].split(",") if n.strip()]
    names = {k: re.findall(r'"([^"]*)"', v) for k, v in re.findall(r"static const char \*const (N_\w+)\[4\] = \{(.*?)\};", c)}
    kind = {p: (k, names.get(nm)) for p, k, nm in re.findall(r"\[(P_\w+)\] = \{(K_\w+), (\w+)\}", block("PINFO[MS_NPARAM]"))}
    label = {p: " ".join(x for x in (a, b) if x) for p, a, b in
             re.findall(r'\[(P_\w+)\] = \{"([^"]*)", (?:"([^"]*)"|0)', block("LOOK[MS_NPARAM]"))}
    pages = [re.findall(r"(P_\w+|0)", m) for m in re.findall(r"\{\{([^}]*)\}\}", block("PAGE[NPAGE]"))]
    sects = []
    for line in block("SECT[NPAGE][4]").splitlines()[1:]:
        sects.append([(" ".join(x for x in (a, b) if x), int(col), int(n)) for a, b, col, n in
                      re.findall(r'\{"([^"]*)", (?:"([^"]*)"|0), (\d+), (\d+)\}', line)])
    strings = lambda start: re.findall(r'"([^"]*)"', block(start))
    srcs, dsts = strings("SRC_NAME[MS_NSRC]"), strings("DST_NAME[MS_NDST]")
    ncable = int(re.search(r"#define MS_NCABLE (\d+)", h).group(1))
    fine = int(re.search(r"#define MS_FINE (\d+)u", h).group(1))
    npreset = int(re.search(r"#define NPRESET (\d+)u", c).group(1))
    knobs = []                                        # (section, label) for each knob, in CC order
    where = {}
    for pg, ps in enumerate(pages):
        for k, p_ in enumerate(ps):
            if p_ == "0": continue
            sect = next(t for t, col, n in sects[pg] if col <= k < col + n)
            sect = {"EG 1": "ENVELOPE GENERATOR 1", "EG 2": "ENVELOPE GENERATOR 2"}.get(sect, sect)   # (the panel's box)
            where[p_] = (sect, label[p_], pg)
    for p_ in params:
        knobs.append(where[p_])
    return params, srcs, dsts, kind, knobs, pages, sects, ncable, fine, npreset

PARAMS, SRCS, DSTS, KIND, KNOBS, PAGES, SECTS, NCABLE, FINE, NPRESET = _schema()
NPARAM, NSRC, NDST = len(PARAMS), len(SRCS), len(DSTS)
NJACK = NSRC + NDST - 1
KMAX = 127 * FINE
LINK_ID, LINK_VER, STATE, CABLES, CPU, DIAG = 0x7D, 3, 1, 3, 5, 6
CPU_BUDGET_US = 5800                                  # (ms20_link.h LINK_CPU_BUDGET_US: 256 frames at 44.1 kHz)
NHIST = 32                                            # (ms20_link.h LINK_NHIST: STATE's histogram of block times)
HEAD = [LINK_ID, 0x46, 0x32, 0x30, LINK_VER]

# the panel's own short forms of its sections' titles (its block diagram and its labels: VCO 1 LEVEL, HP FILTER, MG/T.EXT,
# EG 1 TRIG IN): taken as well as the titles, never shown
SHORT = {"VOLTAGE CONTROLLED OSCILLATOR 1": "VCO 1", "VOLTAGE CONTROLLED OSCILLATOR 2": "VCO 2",
         "VOLTAGE CONTROLLED HIGHPASS FILTER": "HP FILTER", "VOLTAGE CONTROLLED LOWPASS FILTER": "LP FILTER",
         "MODULATION GENERATOR": "MG", "ENVELOPE GENERATOR 1": "EG 1", "ENVELOPE GENERATOR 2": "EG 2",
         "EXTERNAL SIGNAL PROCESSOR": "ESP"}   # (ESP: the screen's lamp, and ESP TRIG OUT)

def knob_name(i):
    sect, label = KNOBS[i][0], KNOBS[i][1]
    return "%s: %s" % (sect, label) if sect and label else sect or label
def jack_name(j):
    return "-" if j == 0 else SRCS[j] if j < NSRC else DSTS[j - NSRC + 1]

_words = lambda s: re.findall(r"[A-Z0-9]+", s.upper().replace("&", " AND "))
def _match(query, names):
    """the one name (index) whose words the query's begin, in order; [] if none, several if it does not say"""
    q = _words(query)
    def fits(name):
        w, i = _words(name), 0
        for x in q:
            while i < len(w) and not w[i].startswith(x): i += 1
            if i == len(w): return False
            i += 1
        return True
    hits = sorted({k for k, forms in names for f in forms if fits(f)})
    exact = sorted({k for k, forms in names for f in forms if _words(f) == q})
    return exact or hits

def knob_index(query):
    forms = []
    for i in range(NPARAM):
        sect, label = KNOBS[i][0], KNOBS[i][1]
        forms.append((i, [knob_name(i)] + ([SHORT[sect] + " " + label] if sect in SHORT else [])))
    hits = _match(query, forms)
    if len(hits) == 1: return hits[0]
    if not hits: raise ValueError("no knob %r (fm1_patch.py names lists them)" % query)
    raise ValueError("%r could be %s: say more" % (query, ", or ".join(knob_name(i) for i in hits)))

def jack_id(query):
    if query.strip() in ("", "-"): return 0
    hits = _match(query, [(j, [jack_name(j).rstrip(" *")]) for j in range(1, NJACK)])
    if len(hits) == 1: return hits[0]
    if not hits: raise ValueError("no jack %r (fm1_patch.py names lists them)" % query)
    raise ValueError("%r could be %s: say more" % (query, ", or ".join(jack_name(j) for j in hits)))

# ---- a knob: n, in sixteenths 0..KMAX (p * FINE + f), and how the screen reads it (flat20.c value_text)
def reading(i, n):
    kind, names = KIND[PARAMS[i]]
    if kind == "K_ENUM": return names[(n // FINE) >> 5 & 3]
    fine = n % FINE != 0
    a = 1000 if fine else 10
    if kind == "K_BI":
        q, r = n - 64 * FINE, 63 * FINE
        x = (q * 5 * a + (-(r // 2) if q < 0 else r // 2))
        x = -(-x // r) if x < 0 else x // r            # (C's division toward 0)
        x = max(x, -5 * a)
        return ("-" if x < 0 else "+") + ("%d.%0*d" % (abs(x) // a, 3 if fine else 1, abs(x) % a))
    x = (n * 10 * a + KMAX // 2) // KMAX
    return "%d.%0*d" % (x // a, 3 if fine else 1, x % a)

def to_knob(i, v):
    """a value as written (a name, or a number as a string) -> n in sixteenths"""
    kind, names = KIND[PARAMS[i]]
    s = str(v).strip()
    if kind == "K_ENUM":
        up = [x.upper() for x in names]
        if s.upper() not in up: raise ValueError("%s is one of %s" % (knob_name(i), ", ".join(names)))
        return (up.index(s.upper()) * 32 + 16) * FINE
    x = float(s)
    lo, hi = (-5.0, 5.0) if kind == "K_BI" else (0.0, 10.0)
    if not lo - (0.08 if kind == "K_BI" else 0) <= x <= hi:    # (-5.079: all the way down, a little past -5)
        raise ValueError("%s goes %g .. %g" % (knob_name(i), lo, hi))
    exact = (x / 5.0 * 63 * FINE + 64 * FINE) if kind == "K_BI" else x / 10.0 * KMAX
    dec = len(s.split(".")[1]) if "." in s else 0
    if dec >= 2:                                      # to the sixteenth
        return max(0, min(KMAX, int(round(exact))))
    want = "%+.1f" % x if kind == "K_BI" else "%.1f" % x   # a whole step: the one the screen reads as it, nearest
    steps = sorted(range(128), key=lambda p: abs(p * FINE - exact))
    for p in steps[:3]:
        if reading(i, p * FINE) == want: return p * FINE
    return steps[0] * FINE

# ---- the wire
def parse_state(data):
    """a STATE SysEx (data: without F0 / F7) -> dict, or None"""
    d = list(data)
    if d[:5] != HEAD or len(d) < 6 or d[5] != STATE: return None
    # (an older firmware with fewer inputs is read as it is: inputs are added at the end, so every jack keeps its number;
    # LINE OUT * came so in 0.5.2)
    if d[6:8] != [NPARAM, NSRC] or not 1 <= d[8] <= NDST:
        raise SystemExit("the FM-1's firmware has %d knobs, %d outputs, %d inputs; this tree %d, %d, %d: update one"
                         % tuple(d[6:9] + [NPARAM, NSRC, NDST]))
    o = 9
    p, f = d[o:o + NPARAM], d[o + NPARAM:o + 2 * NPARAM]
    o += 2 * NPARAM
    cab = [(d[o + 2 * k], d[o + 2 * k + 1]) for k in range(NCABLE)]
    o += 2 * NCABLE
    preset, flags, octave = d[o], d[o + 1], d[o + 2] - 3
    name = bytes(x for x in d[o + 3:o + 15] if x).decode("ascii", "replace")
    cpu = d[o + 15] << 7 | d[o + 16] if len(d) >= o + 17 else None     # (the render's peak, us; None: not sent)
    st = {"n": [min(KMAX, p[i] * FINE + f[i]) for i in range(NPARAM)], "cab": cab, "preset": preset, "ndst": d[8],
          "edited": bool(flags & 2), "takes_cables": bool(flags & 4), "octave": octave, "name": name, "cpu_us": cpu,
          "cpu": None}
    c = o + 17
    if len(d) >= c + 13 + 2 * NHIST:                   # (the CPU report after it; None from a firmware before it)
        u14 = lambda k: d[k] << 7 | d[k + 1]
        st["cpu"] = {"max": cpu, "min": u14(c), "n": d[c + 2] << 14 | d[c + 3] << 7 | d[c + 4], "irq_max": u14(c + 5),
                     "irq_min": u14(c + 7), "base": u14(c + 9), "width": u14(c + 11),
                     "hist": [u14(c + 13 + 2 * k) for k in range(NHIST)]}
    return st

def parse_diag(data):
    """a DIAG SysEx (FLAT20_DIAG builds; data without F0 / F7) -> {"key": {n, min, max, mean}, "midi": ..., "main": ...
    (from an event's arrival to the frame it was played at, in frames: flat20.c EV_L unless late), "page", "saves",
    "save_us", "halves", "late" (the audio interrupt's entries late enough for its clock to carry on), "missed" (halves
    gone by unseen), "period" (the audio interrupt's, in TIMER4 ticks: 139264 if the I2S frame is 544 of them)}, or None"""
    d = list(data)
    if d[:5] != HEAD or len(d) < 58 or d[5] != DIAG: return None
    u = lambda b, k: sum(d[b + i] << 7 * (k - 1 - i) for i in range(k))
    out = {"page": d[39], "saves": d[40], "save_us": u(41, 3), "halves": u(44, 4), "late": u(48, 4), "missed": u(52, 2),
           "period": u(54, 4) / 256.0}
    for i, k in enumerate(("key", "midi", "main")):
        b = 6 + 11 * i
        n = u(b, 3)
        out[k] = {"n": n, "min": u(b + 3, 2), "max": u(b + 5, 2), "mean": u(b + 7, 4) / n if n else None}
    return out

def cpu_pct(st):
    """STATE's CPU peak in percent of the render's budget (None if it has none)"""
    return None if st.get("cpu_us") is None else 100.0 * st["cpu_us"] / CPU_BUDGET_US

def to_json(st):
    return {"name": st["name"], "preset": st["preset"] + 1,
            "knobs": {knob_name(i): reading(i, n) if KIND[PARAMS[i]][0] == "K_ENUM" else _exact(i, n)
                      for i, n in enumerate(st["n"])},
            "cables": [[jack_name(a), jack_name(b)] for a, b in st["cab"] if a or b]}
def _exact(i, n):
    """n as a number that to_knob takes back to exactly n (three decimals: to the sixteenth)"""
    return round((n - 64 * FINE) * 5.0 / (63 * FINE), 3) if KIND[PARAMS[i]][0] == "K_BI" else round(n * 10.0 / KMAX, 3)

def from_json(j):
    """JSON -> (knobs {i: n}, cables [(a, b)] or None)"""
    knobs = {knob_index(k): to_knob(knob_index(k), ("%.3f" % v) if isinstance(v, float) else v)
             for k, v in j.get("knobs", {}).items()}
    cab = None
    if "cables" in j:
        cab = [(jack_id(a), jack_id(b)) for a, b in j["cables"]]
        check_cables(cab)
    return knobs, cab

def check_cables(cab):
    if len(cab) > NCABLE: raise ValueError("%d cables: the panel has %d" % (len(cab), NCABLE))
    used = [j for c in cab for j in c if j]
    if len(used) != len(set(used)): raise ValueError("a jack takes one plug: %s" % sorted(jack_name(j) for j in used if used.count(j) > 1))
    if any(a and a == b for a, b in cab): raise ValueError("a cable from a jack to itself")

def messages(cur, knobs=None, cab=None, preset=None):
    """what to send: ('pc', n) / ('cc', ctl, val) / ('sysex', data), only what differs from cur (a STATE dict)"""
    out = []
    if preset is not None:
        out.append(("pc", preset))
    for i, n in sorted((knobs or {}).items()):
        if cur is None or preset is not None or cur["n"][i] != n:
            p, f = n // FINE, n % FINE
            out.append(("cc", 16 + i, p))
            if f and KIND[PARAMS[i]][0] != "K_ENUM":
                out += [("cc", 99, 1), ("cc", 98, i), ("cc", 6, f)]
    if any(m[0] == "cc" and m[1] == 6 for m in out):
        out += [("cc", 99, 127), ("cc", 98, 127)]      # (the NRPN let go: CC 6 from elsewhere is not a knob's)
    if cab is not None:
        full = list(cab) + [(0, 0)] * (NCABLE - len(cab))
        ndst = cur.get("ndst", NDST) if cur else NDST       # (the inputs the FM-1's firmware has: it takes no other count)
        late = sorted({jack_name(j) for c in full for j in c if j >= NSRC + ndst - 1})
        if late: raise ValueError("the FM-1's firmware has no %s: update it" % ", ".join(late))
        if cur is None or preset is not None or full != cur["cab"]:
            out.append(("sysex", HEAD + [CABLES, NSRC, ndst] + [j for c in full for j in c]))
    return out

# ---- the FM-1
class FM1:
    def __init__(self, name=None):
        import mido
        self.mido = mido
        ins, outs = mido.get_input_names(), mido.get_output_names()
        pick = lambda names: next((n for n in names if (name or "FM-1") in n), None)
        i, o = pick(ins), pick(outs)
        if not i or not o:
            raise SystemExit("no FM-1 among the MIDI ports (--ports lists them; --port picks one)\n  in:  %s\n  out: %s"
                             % (ins, outs))
        self.inp, self.out = mido.open_input(i), mido.open_output(o)

    def state(self, timeout=2.5, newer=None):
        """the next STATE (it comes on a change and every second); newer: a time it must arrive after"""
        t_end = time.time() + timeout
        if newer is None:
            for _ in self.inp.iter_pending(): pass         # (not one from before)
        while time.time() < t_end:
            m = self.inp.poll()
            if m is None: time.sleep(0.005); continue
            if m.type == "sysex":
                st = parse_state(m.data)
                if st: return st
        raise SystemExit("no STATE from the FM-1 in %.1f s: is FLAT-20 running, and is the port its USB MIDI?" % timeout)

    def cpu_reset(self, base=None, width=None):
        """STATE's CPU report starts over: the next STATEs carry the peak (and the rest) from now; base, width: the
        histogram's window, us (none: the firmware's, 0 .. 6400 us in 200 us bins)"""
        win = [] if width is None else [min(base, 16383) >> 7, min(base, 16383) & 127, min(width, 16383) >> 7, min(width, 16383) & 127]
        self.send([("sysex", HEAD + [CPU] + win)])

    def send(self, msgs):
        M = self.mido.Message
        for m in msgs:
            if m[0] == "pc": self.out.send(M("program_change", program=m[1]))
            elif m[0] == "cc": self.out.send(M("control_change", control=m[1], value=m[2]))
            else: self.out.send(M("sysex", data=m[1]))
            time.sleep(0.002)

    def apply(self, knobs=None, cab=None, preset=None):
        cur = self.state() if preset is None else None
        if cab is not None and cur and not cur["takes_cables"]:
            raise SystemExit("this firmware does not take cables over MIDI")
        msgs = messages(cur, knobs, cab, preset)
        if not msgs:
            print("already so: nothing sent"); return cur
        self.send(msgs)
        t_end = time.time() + 3.0
        while True:                                        # (the FM-1 says what it has, within 30 ms of a change)
            st = self.state(timeout=max(0.1, t_end - time.time()), newer=True)
            ok = all(st["n"][i] == n for i, n in (knobs or {}).items()) and \
                 (cab is None or st["cab"] == list(cab) + [(0, 0)] * (NCABLE - len(cab))) and \
                 (preset is None or st["preset"] == preset)
            if ok or time.time() >= t_end: break
        if not ok:
            raise SystemExit("sent %d messages, but the FM-1 does not show it all (see fm1_patch.py read)" % len(msgs))
        print("sent %d messages; the FM-1 has it (not saved: SAVE on the FM-1 keeps it)" % len(msgs))
        return st

# ---- printing: each page of the screen, a line for each of its sections, the knobs as the screen labels and reads them
def show(st):
    print("%02d %s%s   OCT %+d" % (st["preset"] + 1, st["name"], " *" if st["edited"] else "", st["octave"]))
    if st.get("cpu_us") is not None:
        print("  %-36s %.1f %%  (%d us of %d, the longest block)" % ("CPU", cpu_pct(st), st["cpu_us"], CPU_BUDGET_US))
    if st.get("cpu") and st["cpu"]["n"]:
        c = st["cpu"]
        print("  %-36s %.1f %%  (%d us; %d blocks; the whole audio interrupt %d .. %d us)" % (
              "CPU, the shortest block", 100.0 * c["min"] / CPU_BUDGET_US, c["min"], c["n"], c["irq_min"], c["irq_max"]))
    for pg, ps in enumerate(PAGES):
        for sect, col, n in SECTS[pg]:
            ks = [PARAMS.index(p) for p in ps[col:col + n] if p != "0"]
            if not ks: continue
            cells = ["%s %s" % (KNOBS[i][1], reading(i, st["n"][i])) if KNOBS[i][1] else reading(i, st["n"][i]) for i in ks]
            print("  %-36s %s" % (sect or KNOBS[ks[0]][1], "   ".join(c for c in cells if c != KNOBS[ks[0]][1] + " ")
                                  if sect else reading(ks[0], st["n"][ks[0]])))
    cab = [(a, b) for a, b in st["cab"] if a or b]
    print("  %-36s %s" % ("PATCH PANEL", "no cables" if not cab else ""))
    for k, (a, b) in enumerate(st["cab"]):
        if a or b:
            print("    %d  %s > %s" % (k + 1, jack_name(a) if a else "LOOSE", jack_name(b) if b else "LOOSE"))

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter,
                                 epilog="\n".join(__doc__.split("\n")[1:]))
    ap.add_argument("--port"); ap.add_argument("--ports", action="store_true")
    sub = ap.add_subparsers(dest="cmd")
    r = sub.add_parser("read"); r.add_argument("-o", "--out"); r.add_argument("--json", action="store_true")
    r.add_argument("--cpu-reset", action="store_true", help="the CPU peak of the next second only")
    w = sub.add_parser("write"); w.add_argument("file")
    s = sub.add_parser("set"); s.add_argument("kv", nargs="+")
    c = sub.add_parser("cables"); c.add_argument("pairs", nargs="*")
    p = sub.add_parser("preset"); p.add_argument("n", type=int)
    sub.add_parser("names")
    dg = sub.add_parser("diag", help="a FLAT20_DIAG build's DIAG: each event's arrival to the frame it was played at")
    dg.add_argument("--seconds", type=float, default=30.0); dg.add_argument("--reset", action="store_true",
                                                                           help="from now (a CPU message starts it over)")
    a = ap.parse_args()
    try:
        if a.ports:
            import mido
            print("in:  %s\nout: %s" % (mido.get_input_names(), mido.get_output_names())); return
        if a.cmd == "names":
            for i in range(NPARAM):
                kind, names = KIND[PARAMS[i]]
                print("  %-52s %s" % (knob_name(i), " ".join(names) if names else "-5..+5" if kind == "K_BI" else "0..10"))
            print("  jacks: " + ", ".join(jack_name(j) for j in range(1, NJACK)) + "  (*: the FM-1's, not on an MS-20)")
            return
        if not a.cmd: ap.print_help(); return
        # (everything checked before the port is opened)
        if a.cmd == "write": knobs, cab = from_json(json.load(open(a.file)))
        elif a.cmd == "set":                         # words up to one with = in it: a knob's name, then its value
            knobs, cab, words = {}, None, []
            for w in a.kv:
                words.append(w)
                if "=" in w:
                    k, _, v = " ".join(words).partition("=")
                    knobs[knob_index(k)] = to_knob(knob_index(k), v); words = []
            if words: raise ValueError("%r: say KNOB=VALUE" % " ".join(words))
        elif a.cmd == "cables":
            knobs, cab = None, []
            for pr in a.pairs:
                x, sep, y = pr.replace("->", ">").partition(">")
                if not sep: raise ValueError("%r: say FROM > TO" % pr)
                cab.append((jack_id(x), jack_id(y)))
            check_cables(cab)
        elif a.cmd == "preset" and not 1 <= a.n <= NPRESET: raise ValueError("presets 1..%d" % NPRESET)
        elif a.cmd == "diag": knobs = cab = None
    except ValueError as e:
        raise SystemExit("fm1_patch.py: %s" % e)
    fm = FM1(a.port)
    if a.cmd == "read":
        if a.cpu_reset:
            time.sleep(0.5); fm.cpu_reset(); time.sleep(1.0)   # (a message sent as the port opens may be lost)
        st = fm.state()
        j = to_json(st)
        if st.get("cpu_us") is not None:                   # (the load when it was read: write leaves it be)
            j["cpu"] = {"peak_us": st["cpu_us"], "percent": round(cpu_pct(st), 1)}
            if st.get("cpu"):
                j["cpu"].update({k: st["cpu"][k] for k in ("min", "n", "irq_min", "irq_max", "base", "width", "hist")})
        if a.json: print(json.dumps(j, indent=1))
        else: show(st)
        if a.out:
            open(a.out, "w").write(json.dumps(j, indent=1) + "\n"); print("kept in %s" % a.out)
    elif a.cmd == "preset": show(fm.apply(preset=a.n - 1))
    elif a.cmd == "diag":
        if a.reset:
            time.sleep(0.5); fm.cpu_reset()                # (a message sent as the port opens may be lost)
        t_end, last = time.time() + a.seconds, None
        print("listening %.0f s for DIAG (a FLAT20_DIAG build sends it every second): play the keys, send MIDI" % a.seconds)
        while time.time() < t_end:
            m = fm.inp.poll()
            if m is None: time.sleep(0.01); continue
            d = parse_diag(m.data) if m.type == "sysex" else None
            if not d or d == last: continue
            last = d
            print("  " + "   ".join("%s n %d frames %s" % (k, d[k]["n"], ("%d .. %d" % (d[k]["min"], d[k]["max"])) if d[k]["n"] else "-")
                                    for k in ("key", "midi", "main")) + "   halves %d late %d missed %d period %.2f ticks" % (d["halves"], d["late"], d["missed"], d["period"]))
        if last is None: raise SystemExit("no DIAG from the FM-1: is it a FLAT20_DIAG build (FLAT20_DEFS=-DFLAT20_DIAG ./build.sh)?")

if __name__ == "__main__":
    main()
