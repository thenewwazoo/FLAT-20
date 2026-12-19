#!/usr/bin/env python3
"""The panel link (firmware/src/ms20_link.h): run the host build on scripts, parse every SysEx it sends,
decode STATE / LIVE, and check content, timing, rate limits and echo safety."""
import os, re, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "build/host/flat20")
TMP = tempfile.mkdtemp()
fails = checks = 0

def check(name, cond, detail=""):
    global fails, checks
    checks += 1
    if not cond:
        fails += 1
    print(("ok   " if cond else "FAIL ") + name + ("" if cond else "  [" + str(detail) + "]"))

def enums():
    txt = open(os.path.join(ROOT, "firmware/src/ms20.h")).read()
    out = {}
    for m in re.finditer(r"enum\s*\{(.*?)\};", txt, re.S):
        body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
        names = [n.strip() for n in body.split(",") if n.strip()]
        if names and (names[0].startswith("P_") or names[0].startswith("SRC_") or names[0].startswith("DST_")):
            for i, n in enumerate(names):
                out[n] = i
    ncable = int(re.search(r"#define MS_NCABLE (\d+)", txt).group(1))
    return out, ncable

E, NCABLE = enums()
NPARAM, NSRC, NDST = E["MS_NPARAM"], E["MS_NSRC"], E["MS_NDST"]
NJACK = NSRC + NDST - 1
LINK_H = open(os.path.join(ROOT, "firmware/src/ms20_link.h")).read()
LINK_VER = int(re.search(r"#define LINK_VERSION (\d+)u", LINK_H).group(1))
CPU_BUDGET = int(re.search(r"#define LINK_CPU_BUDGET_US (\d+)u", LINK_H).group(1))
NHIST = int(re.search(r"#define LINK_NHIST (\d+)u", LINK_H).group(1))
HIST_BASE = int(re.search(r"#define LINK_HIST_BASE (\d+)u", LINK_H).group(1))
HIST_WIDTH = int(re.search(r"#define LINK_HIST_WIDTH (\d+)u", LINK_H).group(1))
FINE = int(re.search(r"#define MS_FINE (\d+)", open(os.path.join(ROOT, "firmware/src/ms20.h")).read()).group(1))
jout = lambda src: E[src]                      # MS_JACK_OUT
jin = lambda dst: NSRC - 1 + E[dst]            # MS_JACK_IN
SRC_NAMES = {v: k for k, v in E.items() if k.startswith("SRC_") and v < NSRC}
DST_NAMES = {v: k for k, v in E.items() if k.startswith("DST_") and v < NDST}
def jname(j):
    """a jack number as a name: output jacks -> SRC_*, input jacks -> DST_*"""
    if j == 0: return "-"
    if j < NSRC: return SRC_NAMES.get(j, "?out%d" % j)
    if j < NJACK: return DST_NAMES.get(j - NSRC + 1, "?in%d" % j)
    return "?%d" % j
def cname(c): return (jname(c[0]), jname(c[1]))
def plug_end(cab, c, end, e, bump=None):
    """model of plug_end() in flat20.c: cab is a list of [a, b]; returns a new list. bump: a dict carried from one
    call to the next while the same end keeps turning (the plug it last knocked out goes back in when it moves on)"""
    cab = [list(x) for x in cab]
    if bump is None: bump = {}
    b = bump.pop("b", None)
    if b and b[0] == c and b[1] == end and cab[c][end] == b[4] and not cab[b[2]][b[3]]:
        cab[b[2]][b[3]] = b[4]
    j = (cab[c][end] + e + 4 * NJACK) % NJACK
    if j and j == cab[c][end ^ 1]:
        j = (j + (1 if e > 0 else -1) + NJACK) % NJACK
    cab[c][end] = j
    for k in range(len(cab)):
        for m in range(2):
            if j and (k != c or m != end) and cab[k][m] == j:
                cab[k][m] = 0
                bump["b"] = (c, end, k, m, j)
    return [tuple(x) for x in cab]
STATE_LEN = 7 + 3 + 2 * NPARAM + 2 * NCABLE + 3 + 12 + 2 + 13 + 2 * NHIST + 1   # (the CPU report: cpu, then cmin .. h[])
LIVE_LEN = 14
VIEW_LEN = 11

def build():
    os.makedirs(os.path.dirname(BIN), exist_ok=True)
    subprocess.check_call(["cc", "-O2", "-Wall", "-Wno-unused-function", "-Wno-initializer-overrides", "-DDINGHY_HOST",
        "-DAPP_VER=\"dev\"", "-Ifirmware/hal", "-Ifirmware/src", "-Ifirmware/gen", "-o", BIN, "firmware/src/flat20.c"], cwd=ROOT)

def run(name, lines, env=None, fps=None):
    """run a script; returns (messages [(ms, bytes)], stdout, wav path). fps: a film too (prefix-log.txt: the LEDs)"""
    script = os.path.join(TMP, name + ".txt")
    open(script, "w").write("\n".join(lines) + "\n")
    prefix = os.path.join(TMP, name)
    e = dict(os.environ)
    e.pop("DINGHY_SYSEX_FULL", None)
    e.pop("DINGHY_BLOB0", None)
    e.update(env or {})
    r = subprocess.run([BIN, prefix, script] + ([str(fps)] if fps else []), cwd=ROOT, env=e, capture_output=True, text=True, timeout=300)
    msgs = []
    for ln in r.stdout.splitlines():
        m = re.match(r"\s*(\d+) ms\s+SysEx out ((?:[0-9A-Fa-f]{2} ?)+)", ln)
        if m:
            msgs.append((int(m.group(1)), bytes(int(x, 16) for x in m.group(2).split())))
    return msgs, r.stdout, prefix + ".wav"

def state(b):
    n = b[7:10]
    p = list(b[10:10 + NPARAM])
    f = list(b[10 + NPARAM:10 + 2 * NPARAM])
    o = 10 + 2 * NPARAM
    cab = [(b[o + 2 * i], b[o + 2 * i + 1]) for i in range(NCABLE)]
    o += 2 * NCABLE
    name = bytes(b[o + 3:o + 15]).split(b"\0")[0].decode()
    u14 = lambda k: b[k] << 7 | b[k + 1]
    c = o + 15
    return dict(counts=tuple(n), p=p, f=f, cab=cab, preset=b[o], flags=b[o + 1], oct=b[o + 2], name=name,
                cpu=u14(c), cmin=u14(c + 2), n=b[c + 4] << 14 | b[c + 5] << 7 | b[c + 6], irq=u14(c + 7), irqmin=u14(c + 9),
                base=u14(c + 11), width=u14(c + 13), hist=[u14(c + 15 + 2 * k) for k in range(NHIST)])

def live(b):
    return dict(gate=b[7], note=b[8], wheel=(b[9] << 7 | b[10]) - 127, button=b[11], lamps=b[12])

def view(b):
    return dict(page=b[7], cable=b[8], fine=b[9] & 1)

def views(msgs): return [(t, view(b)) for t, b in msgs if len(b) > 6 and b[6] == 4]
def states(msgs): return [(t, state(b)) for t, b in msgs if len(b) > 6 and b[6] == 1]
def lives(msgs): return [(t, live(b)) for t, b in msgs if len(b) > 6 and b[6] == 2]
def after(lst, t0, t1=10**9): return [(t, d) for t, d in lst if t0 <= t < t1]

def unpack7(data):   # ota_unpack7 from firmware/src/ota.c
    acc = nb = 0
    out = []
    for x in data:
        acc |= (x & 0x7F) << nb
        nb += 7
        if nb >= 8:
            out.append(acc & 0xFF)
            acc >>= 8
            nb -= 8
    return out

def turn(v, e):
    v += e * (4 if e > 2 or e < -2 else 2)
    return max(0, min(127, v))

def gaps_ok(lst, mn): return all(b[0] - a[0] >= mn for a, b in zip(lst, lst[1:]))

def main():
    build()
    all_msgs = []

    # --- idle run: boot state, heartbeat
    msgs, _, _ = run("idle", ["5000 end"])
    all_msgs += msgs
    S, L = states(msgs), lives(msgs)
    # 1. well formed
    bad = []
    for t, b in msgs:
        ok = (b[:5] == bytes([0xF0, 0x7D, 0x46, 0x32, 0x30]) and b[5] == LINK_VER and b[6] in (1, 2, 4) and b[-1] == 0xF7
              and len(b) == {1: STATE_LEN, 2: LIVE_LEN, 4: VIEW_LEN}[b[6]] and all(x < 0x80 for x in b[1:-1]))
        if not ok: bad.append((t, b.hex()))
    check("1 every SysEx is well formed (header, version, type, length, 7-bit)", msgs and not bad, bad[:1])
    check("1 LINK_VERSION %d in every message" % LINK_VER, msgs and all(b[5] == LINK_VER for _, b in msgs), [b[5] for _, b in msgs][:1])
    check("1 STATE counts equal ms20.h (%d/%d/%d)" % (NPARAM, NSRC, NDST), S and all(s["counts"] == (NPARAM, NSRC, NDST) for _, s in S))
    # 2. boot state
    first = [s for t, s in S if t <= 50]
    s = first[0] if first else {}
    exp_p = {"P_V1WAVE": 2 * 32 + 16, "P_V1SCALE": 16, "P_LP_PEAK": round(4.5 * 12.7)}
    check("2 a STATE within the first 50 ms", bool(first), [t for t, _ in S[:1]])
    check("2 boot params (V1WAVE, V1SCALE, LP_PEAK)", s and all(s["p"][E[k]] == v for k, v in exp_p.items()), s and [s["p"][E[k]] for k in exp_p])
    check("2 boot cables: 0 = EG2_REV jack <-> LP_CUT jack, rest (0,0)",
          s and s["cab"] == [(jout("SRC_EG2_REV"), jin("DST_LP_CUT"))] + [(0, 0)] * (NCABLE - 1), s and [cname(c) for c in s["cab"]])
    check("2 boot name FLAT BEAT, preset 1, flags 4 (takes CABLES), octave 3",
          s and (s["name"], s["preset"], s["flags"], s["oct"]) == ("FLAT BEAT", 1, 4, 3), s and (s["name"], s["preset"], s["flags"], s["oct"]))
    # 3. heartbeat
    def beats(lst): return all(b[0] - a[0] <= 1100 for a, b in zip(lst, lst[1:])) and lst[-1][0] >= 3900
    check("3 STATE at least every 1100 ms over 5 s", beats(S), [t for t, _ in S])
    check("3 LIVE at least every 1100 ms over 5 s", beats(L), [t for t, _ in L])
    check("3 no two STATEs closer than 25 ms", gaps_ok(S, 25))
    V = views(msgs)
    check("3 VIEW at least every 1100 ms over 5 s", beats(V), [t for t, _ in V])
    check("3 VIEW at boot: the low-pass page, cable 0, SEL up", V and V[0][0] <= 50 and V[0][1] == dict(page=4, cable=0, fine=0), V[:1])

    # 4. knob
    msgs, _, _ = run("knob", ["800 enc 2 -3", "2000 end"])
    all_msgs += msgs
    S = states(msgs)
    got = after(S, 800, 850)
    want = turn(127, -3)
    check("4 knob turn: STATE within 50 ms, LP_CUT %d, edited flag" % want,
          got and got[-1][1]["p"][E["P_LP_CUT"]] == want and got[-1][1]["flags"] & 2,
          got and (got[-1][1]["p"][E["P_LP_CUT"]], got[-1][1]["flags"]))

    # 5. program change
    msgs, _, _ = run("pc", ["300 midi 0xC0 6 0", "1500 end"])
    all_msgs += msgs
    S = [s for t, s in states(msgs) if t >= 300]
    s = S[0] if S else {}
    want = [(jout("SRC_WHITE"), jin("DST_SH_IN")), (jout("SRC_MG_RECT"), jin("DST_SH_CLOCK")), (jout("SRC_SH"), jin("DST_TOTAL"))]
    check("5 program change 6: preset, name, three cables",
          s and s["preset"] == 6 and s["name"] == "S&H RANDOM" and s["cab"] == want + [(0, 0)] * (NCABLE - 3),
          s and (s["preset"], s["name"], s["cab"]))

    # 6. patch editing (EDIT, then KNOB2/KNOB3 move a plug through all jacks; KNOB4 left unplugs both ends)
    msgs, _, _ = run("patch", ["300 btn 6", "600 enc 3 1", "900 enc 4 2", "1300 enc 5 -1", "2000 end"])
    all_msgs += msgs
    S = states(msgs)
    c0 = lambda lo, hi: [s["cab"][0] for t, s in after(S, lo, hi)]
    start = [(jout("SRC_EG2_REV"), jin("DST_LP_CUT"))] + [(0, 0)] * (NCABLE - 1)
    m1 = plug_end(start, 0, 0, 1)
    m2 = plug_end(m1, 0, 1, 2)
    check("6 KNOB2 +1 moves cable 0's first jack one on (%s)" % (cname(m1[0]),), c0(600, 800) and c0(600, 800)[-1] == m1[0], c0(600, 800))
    check("6 KNOB3 +2 moves cable 0's second jack two on (%s)" % (cname(m2[0]),), c0(900, 1200) and c0(900, 1200)[-1] == m2[0], c0(900, 1200))
    check("6 KNOB4 left unplugs both ends of cable 0", c0(1300, 1600) and c0(1300, 1600)[-1] == (0, 0), c0(1300, 1600))
    # wrap and steal: KNOB2 -1 from jack 0 wraps to the last jack; KNOB3 stepping onto a jack another end holds clears that end
    msgs, _, _ = run("patch2", ["300 btn 6", "600 enc 3 -1", "1000 enc 3 1", "1400 enc 5 1", "2000 end"])
    all_msgs += msgs
    S = states(msgs)
    w1 = plug_end(start, 0, 0, -1)
    check("6 KNOB2 -1 steps down one jack (%s)" % (cname(w1[0]),), c0(600, 900) and c0(600, 900)[-1] == w1[0], c0(600, 900))
    w2 = plug_end(w1, 0, 0, 1)
    check("6 KNOB2 +1 back again", c0(1000, 1300) and c0(1000, 1300)[-1] == w2[0] == start[0], c0(1000, 1300))
    check("6 KNOB4 right does nothing (cable 0 unchanged, no new STATE)", not c0(1400, 1900) or c0(1400, 1900)[-1] == start[0], c0(1400, 1900))
    # a plug stepped onto the other end's jack steps past it; moving onto another cable's jack takes it
    msgs, _, _ = run("patch3", ["300 midi 0xC0 6 0", "600 btn 6", "800 enc 4 1", "1200 enc 3 1", "2500 end"])
    all_msgs += msgs
    S = states(msgs)
    base = [(jout("SRC_WHITE"), jin("DST_SH_IN")), (jout("SRC_MG_RECT"), jin("DST_SH_CLOCK")), (jout("SRC_SH"), jin("DST_TOTAL"))] + [(0, 0)] * (NCABLE - 3)
    a = plug_end(base, 0, 1, 1)
    b = plug_end(a, 0, 0, 1)
    got = after(S, 800, 1100)
    check("6 KNOB3 +1 onto the next jack: cable 0 second end %s" % jname(a[0][1]), got and got[-1][1]["cab"] == a, got and got[-1][1]["cab"])
    got = after(S, 1200, 1500)
    check("6 KNOB2 +1 on preset 6: model of plug_end (steals, steps past)", got and got[-1][1]["cab"] == b, (got and got[-1][1]["cab"], b))
    other = lambda cab: sorted(j for c in cab for j in c if j)
    check("6 no jack ever has two plugs after editing", got and len(other(got[-1][1]["cab"])) == len(set(other(got[-1][1]["cab"]))), got and got[-1][1]["cab"])
    # scrolling KNOB 2 through a jack another cable holds: out while the plug is there, back in when it moves on
    d = (jout("SRC_MG_RECT") - jout("SRC_WHITE")) % NJACK
    msgs, _, _ = run("patch4", ["300 midi 0xC0 6 0", "600 btn 6", "800 enc 3 %d" % d, "1200 enc 3 1", "1600 enc 3 -1",
                                "2000 enc 2 1", "2200 enc 2 -1", "2400 btn 6", "2800 btn 6", "3200 enc 3 1", "3600 end"])
    all_msgs += msgs
    S = states(msgs)
    at = lambda t: ([d for tt, d in S if tt <= t] or [{}])[-1]
    bm = {}
    s1 = plug_end(base, 0, 0, d, bm)
    s2 = plug_end(s1, 0, 0, 1, bm)
    s3 = plug_end(s2, 0, 0, -1, bm)
    check("6 KNOB2 onto cable 1's jack (%s): cable 1's first end out" % jname(s1[0][0]),
          s1[0][0] == jout("SRC_MG_RECT") and s1[1][0] == 0 and at(1100).get("cab") == s1, (at(1100).get("cab"), s1))
    check("6 KNOB2 on past it: cable 1 back as it was", s2[1] == base[1] and at(1500).get("cab") == s2, (at(1500).get("cab"), s2))
    check("6 KNOB2 back onto it: cable 1 out again", s3[1][0] == 0 and at(1900).get("cab") == s3, (at(1900).get("cab"), s3))
    # (KNOB 1 to cable 1 and back, EDIT off the page and back: the bump stands; cable 0 then moves on)
    check("6 after KNOB 1 or leaving the page, the plug bumped stays out", at(3500).get("cab") == plug_end(s3, 0, 0, 1, {}),
          (at(3500).get("cab"), plug_end(s3, 0, 0, 1, {})))

    # 7. LIVE
    msgs, _, _ = run("live", ["500 keys 1", "900 keys 0", "1200 enc 1 1", "1600 enc 1 3", "2000 midi 0xB0 64 127", "2300 midi 0xB0 64 0", "3000 end"])
    all_msgs += msgs
    L = lives(msgs)
    d = after(L, 500, 540)
    check("7 key down: LIVE gate 1 note 53 within 40 ms", d and d[-1][1]["gate"] == 1 and d[-1][1]["note"] == 53, d)
    d = after(L, 900, 940)
    check("7 key up: gate 0, note still 53", d and d[-1][1]["gate"] == 0 and d[-1][1]["note"] == 53, d)
    w1, w2 = after(L, 1200, 1300), after(L, 1600, 1700)
    check("7 wheel 1 detent = +4", w1 and w1[-1][1]["wheel"] == 4, w1)
    check("7 wheel 3 detents = +24 more (28)", w2 and w2[-1][1]["wheel"] == 28, w2)
    on, off = after(L, 2000, 2100), after(L, 2300, 2400)
    check("7 MIDI CC 64 127 sets button, 0 clears", on and on[-1][1]["button"] == 1 and off and off[-1][1]["button"] == 0, (on, off))

    # the bender is the MS-20's wheel, all of it (the MS-20 has none: a bend is WHEEL patched to FREQ), not a pitch bend
    msgs, _, _ = run("bender", ["300 keys 1", "500 midi 0xE0 127 127", "800 midi 0xE0 0 0", "1100 midi 0xE0 0 64",
                                "1400 midi 0xE0 0 96", "1800 end"])
    all_msgs += msgs
    L = lives(msgs)
    for t, want, what in ((500, 127, "all the way up: +127 (+5 V)"), (800, -127, "all the way down: -127 (-5 V)"),
                          (1100, 0, "back to the middle (8192): 0 V"), (1400, 64, "three quarters up (0x3000): +64")):
        d = after(L, t, t + 100)
        check("7 bender %s" % what, d and d[-1][1]["wheel"] == want, d and d[-1][1]["wheel"])

    # 8. rate limit
    dirs = [-1] * 70 + [1] * 30          # 127 down to 0 (clamped), then up: the end value is not just a clamp
    ev = ["%d enc 2 %d" % (1000 + 5 * i, d) for i, d in enumerate(dirs)] + ["2500 end"]
    msgs, _, _ = run("rate", ev)
    all_msgs += msgs
    S = states(msgs)
    check("8 STATEs during a fast knob stream are >= 25 ms apart", gaps_ok(after(S, 900, 1700), 25), [t for t, _ in after(S, 900, 1700)])
    want = 127
    for d in dirs: want = turn(want, d)
    check("8 the last STATE reflects the final value (%d)" % want, S[-1][1]["p"][E["P_LP_CUT"]] == want, S[-1][1]["p"][E["P_LP_CUT"]])

    # 9. SysEx queue full
    msgs, out, wav = run("full", ["500 keys 1", "900 keys 0", "300 enc 2 1", "2500 end"], {"DINGHY_SYSEX_FULL": "1"})
    check("9 queue full: runs to the end, no SysEx, WAV written", not msgs and os.path.exists(wav) and os.path.getsize(wav) > 44, (len(msgs), os.path.exists(wav)))

    # 10. echo safety
    firsts = {unpack7(b[1:])[0] for _, b in all_msgs}
    check("10 echo safety: unpack7 of the bytes after F0 never starts with 0 (%d messages)" % len(all_msgs), all_msgs and 0 not in firsts, firsts)

    # 11. CABLES (computer -> FM-1)
    def hx(b): return " ".join("%02X" % x for x in b)
    def cables(pairs, ver=LINK_VER, nsrc=None, ndst=None, extra=0, cut=0):
        pairs = list(pairs) + [(0, 0)] * (NCABLE - len(pairs))
        b = [0xF0, 0x7D, 0x46, 0x32, 0x30, ver, 3, NSRC if nsrc is None else nsrc, NDST if ndst is None else ndst]
        for sd in pairs: b += list(sd)
        b += [0] * extra
        b = b[:len(b) - cut] if cut else b
        return b + [0xF7]
    def sysex(t, b): return "%d sysex %s" % (t, hx(b))
    def unclaimed(out): return [int(m.group(1)) for m in re.finditer(r"(\d+) ms\s+SysEx in, not the app's", out)]
    A, B = (jout("SRC_WHITE"), jin("DST_SH_IN")), (jout("SRC_MG_RECT"), jin("DST_SH_CLOCK"))
    pad = lambda l: l + [(0, 0)] * (NCABLE - len(l))

    msgs, out, _ = run("cab_ok", [sysex(300, cables([A, B])), "1500 end"])
    all_msgs += msgs
    S = states(msgs)
    check("11 every STATE has flag 4 (takes CABLES)", S and all(s["flags"] & 4 for _, s in S), [s["flags"] for _, s in S if not s["flags"] & 4][:1])
    got = after(S, 300, 350)
    check("11 valid CABLES: STATE within 50 ms with exactly those cables, edited flag",
          got and got[0][1]["cab"] == pad([A, B]) and got[0][1]["flags"] & 2, got and (got[0][1]["cab"], got[0][1]["flags"]))
    check("11 valid CABLES is claimed by the app", not unclaimed(out), unclaimed(out))

    I1, I2 = jin("DST_SH_IN"), jin("DST_LP_CUT")
    bads = [("two cables into one input", cables([A, (jout("SRC_MG_RECT"), I1)])),
            ("an output used by two cables", cables([A, (A[0], jin("DST_TOTAL"))])),
            ("an input used twice, in one cable and another", cables([A, (jin("DST_TOTAL"), A[1])])),
            ("both ends in one jack (input)", cables([A, B, (I2, I2)])),
            ("both ends in one jack (output)", cables([A, B, (3, 3)])),
            ("end >= MS_NJACK (first)", cables([A, B, (NJACK, 5)])),
            ("end >= MS_NJACK (second)", cables([A, B, (5, NJACK)])),
            ("end 127", cables([A, B, (5, 127)])),
            ("wrong version (1)", cables([(3, I2)], ver=1)),
            ("wrong version (2)", cables([(3, I2)], ver=2)),
            ("wrong version (%d)" % (LINK_VER + 1), cables([(3, I2)], ver=LINK_VER + 1)),
            ("wrong NSRC", cables([(3, I2)], nsrc=NSRC + 1)),
            ("wrong NDST", cables([(3, I2)], ndst=NDST + 1)),
            ("one byte too short", cables([(3, I2)], cut=1)),
            ("one byte too long", cables([(3, I2)], extra=1))]
    ev = [sysex(300, cables([A, B]))] + [sysex(1500 + 1500 * i, b) for i, (_, b) in enumerate(bads)] + ["%d end" % (1500 * len(bads) + 3000)]
    msgs, out, _ = run("cab_bad", ev)
    all_msgs += msgs
    S = states(msgs)
    base = after(S, 300, 350)
    base = base[0][1] if base else None
    for i, (name, _) in enumerate(bads):
        t = 1500 + 1500 * i
        w = after(S, t, t + 1400)
        check("11 invalid CABLES (%s): cables and flags unchanged, claimed" % name,
              base and w and all(s == base for _, s in w) and t not in [x for x in unclaimed(out)] and not [x for x in unclaimed(out) if t <= x < t + 1400],
              w and [(s["cab"], s["flags"]) for _, s in w][:1])

    # accepted: a dummy plug, input-to-input, output-to-output, mixed
    for nm, cl in [("dummy plug (input jack, 0)", [A, (I2, 0)]), ("dummy plug (0, output jack)", [A, (0, 3)]),
                   ("input-to-input cable", [A, (I2, jin("DST_TOTAL"))]),
                   ("output-to-output cable", [A, (jout("SRC_MG_RECT"), jout("SRC_SH"))])]:
        msgs, out, _ = run("cab_acc", [sysex(300, cables(cl)), "1500 end"])
        all_msgs += msgs
        got = after(states(msgs), 300, 350)
        check("11 %s is accepted: next STATE has exactly those cables (%s)" % (nm, [cname(c) for c in cl]),
              got and got[0][1]["cab"] == pad(cl) and got[0][1]["flags"] & 2 and not unclaimed(out),
              got and [cname(c) for c in got[0][1]["cab"]])

    msgs, out, _ = run("cab_zero", [sysex(300, cables([A, B])), sysex(1000, cables([])), "2000 end"])
    all_msgs += msgs
    got = after(states(msgs), 1000, 1050)
    check("11 all-zero CABLES unplugs everything", got and got[0][1]["cab"] == pad([]), got and got[0][1]["cab"])

    msgs, out, _ = run("cab_cap", ["1500 end"])
    cap = [b for _, b in msgs if len(b) > 6 and b[6] == 1][0]
    msgs, out, _ = run("cab_foreign", [sysex(300, cables([A, B])), sysex(1000, [0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7]),
                                       sysex(2000, list(cap)), "3000 end"])
    S = states(msgs)
    check("11 foreign SysEx (identity request) is not claimed", [x for x in unclaimed(out) if 1000 <= x < 1100], unclaimed(out))
    w = after(S, 1000, 1900)
    check("11 foreign SysEx changes nothing", w and all(s["cab"] == pad([A, B]) for _, s in w), w and w[0][1]["cab"])
    w = after(S, 2000, 2900)
    check("11 echoed STATE: not claimed, cables unchanged", [x for x in unclaimed(out) if 2000 <= x < 2100] and w and all(s["cab"] == pad([A, B]) for _, s in w),
          (unclaimed(out), w and w[0][1]["cab"]))

    # 12. SEL held: the knobs a sixteenth of a step a detent (FLAT BEAT on LOW PASS: CUTOFF 127, PEAK 57, MG 0)
    def last(S, t): x = [s for tt, s in S if tt <= t]; return x[-1] if x else {}
    def kf(s, k): return s and (s["p"][E[k]], s["f"][E[k]])
    SEL, HOME, EDIT, SAVE = 3, 8, 6, 9
    msgs, _, _ = run("fine", ["300 btndown %d" % SEL, "400 enc 3 5", "600 enc 3 -2", "700 enc 2 3", "750 enc 2 -1", "780 enc 4 -1",
                              "800 btnup %d" % SEL, "1000 enc 3 1", "1200 enc 3 -40", "2000 end"], fps=20)
    all_msgs += msgs
    S = states(msgs)
    check("12 SEL + KNOB 2 five detents: PEAK 57 and 5/16", kf(last(S, 550), "P_LP_PEAK") == (57, 5), kf(last(S, 550), "P_LP_PEAK"))
    check("12 and two back: 57 and 3/16, edited", kf(last(S, 650), "P_LP_PEAK") == (57, 3) and last(S, 650)["flags"] & 2, kf(last(S, 650), "P_LP_PEAK"))
    check("12 fine at the top: CUTOFF stays 127 (no sixteenths past it), one back is 126 and 15/16",
          kf(last(S, 740), "P_LP_CUT") == (127, 0) and kf(last(S, 790), "P_LP_CUT") == (126, 15), (kf(last(S, 740), "P_LP_CUT"), kf(last(S, 790), "P_LP_CUT")))
    check("12 fine at the bottom: MG stays 0", kf(last(S, 790), "P_LP_MG") == (0, 0), kf(last(S, 790), "P_LP_MG"))
    check("12 SEL let go: a coarse detent from 57 and 3/16 snaps to the next even step up (58 and 0/16)",
          kf(last(S, 1100), "P_LP_PEAK") == (58, 0), kf(last(S, 1100), "P_LP_PEAK"))
    check("12 turned all the way down coarse: 0 and 0/16", kf(last(S, 1500), "P_LP_PEAK") == (0, 0), kf(last(S, 1500), "P_LP_PEAK"))
    log = [list(map(int, l.split())) for l in open(os.path.join(TMP, "fine-log.txt"))]
    sel = lambda t0, t1: {l[3] >> SEL & 1 for l in log if t0 <= l[0] < t1}
    check("12 SEL's LED lit while it is held, dark before and after", sel(350, 800) == {1} and sel(0, 300) == {0} and sel(850, 2000) == {0},
          (sel(0, 300), sel(350, 800), sel(850, 2000)))
    msgs, _, _ = run("coarse", ["300 enc 3 1", "400 enc 3 3", "500 enc 3 -1", "900 end"])
    S = states(msgs)
    want = turn(turn(turn(57, 1), 3), -1)
    check("12 without SEL as ever: PEAK %d, no sixteenths anywhere" % want,
          kf(last(S, 800), "P_LP_PEAK") == (want, 0) and all(not any(s["f"]) for _, s in S), kf(last(S, 800), "P_LP_PEAK"))
    # the switches and the patch panel are not fine
    msgs, _, _ = run("fine_sw", ["200 btn %d" % HOME, "400 btndown %d" % SEL, "500 enc 2 1", "600 enc 3 1", "700 btnup %d" % SEL,
                                 "900 btn %d" % EDIT, "1200 btndown %d" % SEL, "1300 enc 3 1", "1400 btnup %d" % SEL,
                                 "2000 end"], fps=20)
    all_msgs += msgs
    S = states(msgs)
    check("12 SEL + a switch (VCO 1 WAVE FORM): one whole position (PULSE -> NOISE)", kf(last(S, 550), "P_V1WAVE") == (3 * 32 + 16, 0),
          kf(last(S, 550), "P_V1WAVE"))
    check("12 SEL + VCO 1 PW: 0 and 1/16", kf(last(S, 650), "P_V1PW") == (0, 1), kf(last(S, 650), "P_V1PW"))
    want = plug_end([(jout("SRC_EG2_REV"), jin("DST_LP_CUT"))] + [(0, 0)] * (NCABLE - 1), 0, 0, 1)[0]
    check("12 SEL on the patch panel: KNOB 2 moves a plug one jack, as without", last(S, 1350).get("cab", [0])[0] == want,
          last(S, 1350).get("cab"))
    log = [list(map(int, l.split())) for l in open(os.path.join(TMP, "fine_sw-log.txt"))]
    check("12 SEL's LED dark on the patch panel's page", {l[3] >> SEL & 1 for l in log if 1250 <= l[0] < 1400} == {0})

    # 12b. VCO 2's PITCH: a coarse detent a semitone (five steps), on the semitones from the middle, so turning lands on
    # intervals; a fast turn no faster; off one, the first detent goes to the next semitone that way; an octave at most
    msgs, _, _ = run("pitch", ["200 btn %d" % HOME, "300 btn %d" % HOME,      # (VOLTAGE CONTROLLED OSCILLATOR 2: PITCH, KNOB 2)
                               "500 enc 3 7",                                  # 64 -> a fifth up, 99
                               "700 btndown %d" % SEL, "800 enc 3 3", "900 btnup %d" % SEL,   # 99 and 3/16
                               "1100 enc 3 1",                                 # -> 104, the next semitone up
                               "1300 btndown %d" % SEL, "1400 enc 3 3", "1500 btnup %d" % SEL,   # 104 and 3/16
                               "1700 enc 3 -1",                                # -> 104, the semitone it was past
                               "1900 enc 3 20",                                # -> 124, an octave up, no further
                               "2100 enc 3 -30",                               # -> 4, an octave down, no further
                               "2400 end"])
    all_msgs += msgs
    S = states(msgs)
    for t, want, what in ((650, (99, 0), "7 detents up: 99, a fifth"), (1000, (99, 3), "SEL 3 detents: 99 and 3/16"),
                          (1250, (104, 0), "then a coarse detent up: 104, the next semitone"),
                          (1600, (104, 3), "SEL 3 more: 104 and 3/16"), (1850, (104, 0), "a coarse detent down: back to 104"),
                          (2050, (124, 0), "20 detents up: 124, the octave, no further"),
                          (2350, (4, 0), "30 down: 4, the octave below, no further")):
        check("12b PITCH: %s" % what, kf(last(S, t), "P_V2PITCH") == want, kf(last(S, t), "P_V2PITCH"))

    # 13. MIDI: CC 16..51 a whole step (the sixteenths to 0); NRPN 1 / knob the sixteenths
    cc = lambda t, n, v: "%d midi 0xB0 %d %d" % (t, n, v)
    PK = E["P_LP_PEAK"]
    msgs, _, _ = run("nrpn", ["300 btndown %d" % SEL, "350 enc 3 5", "400 btnup %d" % SEL, cc(500, 16 + PK, 64),
                              cc(700, 99, 1), cc(710, 98, PK), cc(720, 6, 9), cc(900, 6, 40),
                              cc(1100, 101, 0), cc(1110, 100, 0), cc(1120, 6, 2),
                              cc(1300, 99, 1), cc(1310, 98, E["P_V1WAVE"]), cc(1320, 6, 5),
                              cc(1500, 99, 0), cc(1510, 98, PK), cc(1520, 6, 3),
                              cc(1700, 16 + E["P_LP_CUT"], 127), cc(1710, 99, 1), cc(1720, 98, E["P_LP_CUT"]), cc(1730, 6, 7),
                              cc(1900, 16 + PK, 100), "2200 end"])
    all_msgs += msgs
    S = states(msgs)
    check("13 CC %d after a fine turn: PEAK 64 and 0/16" % (16 + PK), kf(last(S, 600), "P_LP_PEAK") == (64, 0), kf(last(S, 600), "P_LP_PEAK"))
    check("13 NRPN 1/%d, CC 6 9: PEAK 64 and 9/16, edited" % PK, kf(last(S, 850), "P_LP_PEAK") == (64, 9) and last(S, 850)["flags"] & 2,
          kf(last(S, 850), "P_LP_PEAK"))
    check("13 CC 6 past 15: 15/16", kf(last(S, 1050), "P_LP_PEAK") == (64, 15), kf(last(S, 1050), "P_LP_PEAK"))
    check("13 an RPN (bend range: 101/100 0, CC 6 2) lets go of the NRPN", kf(last(S, 1250), "P_LP_PEAK") == (64, 15), kf(last(S, 1250), "P_LP_PEAK"))
    check("13 NRPN on a switch (VCO 1 WAVE FORM) does nothing", kf(last(S, 1450), "P_V1WAVE") == (2 * 32 + 16, 0), kf(last(S, 1450), "P_V1WAVE"))
    check("13 NRPN 0/knob is not ours", kf(last(S, 1650), "P_LP_PEAK") == (64, 15), kf(last(S, 1650), "P_LP_PEAK"))
    check("13 NRPN on a knob at 127: no sixteenths past it", kf(last(S, 1850), "P_LP_CUT") == (127, 0), kf(last(S, 1850), "P_LP_CUT"))
    check("13 CC 16..51 as ever: 100 and 0/16", kf(last(S, 2100), "P_LP_PEAK") == (100, 0), kf(last(S, 2100), "P_LP_PEAK"))

    # 14. every factory preset is whole steps; INIT is the panel at rest. A bank (blob 0: the build's stamp, then 27
    # patches) loads only into the build that saved it (the host build's stamp is 0): any other stamp, an old format's
    # header among them, and the FM-1 starts from the factory presets
    msgs, _, _ = run("factory", ["%d midi 0xC0 %d 0" % (200 + 100 * i, i) for i in range(27)] + ["3100 end"])
    S = states(msgs)
    names = {s["name"] for _, s in S}
    check("14 all 27 factory presets: no sixteenths", len(names) == 27 and all(not any(s["f"]) for _, s in S), (len(names), [s["name"] for _, s in S if any(s["f"])]))
    init = [s for _, s in S if s["name"] == "INIT"][0]
    rest = {E["P_V1WAVE"]: 48, E["P_V1SCALE"]: 80, E["P_V2WAVE"]: 16, E["P_V2PITCH"]: 64, E["P_V2SCALE"]: 48, E["P_TUNE"]: 64,
            E["P_MIX1"]: 127, E["P_LP_CUT"]: 127, E["P_E2_SUS"]: 127, E["P_VOLUME"]: 127, E["P_ESP_CV"]: 64}
    check("14 INIT: every dial at 0 but VCO 1 LEVEL, LP CUTOFF, SUSTAIN and VOLUME; PITCH, MASTER TUNE, CV ADJUST centred; saws at 8'; no cables",
          init["p"] == [rest.get(k, 0) for k in range(NPARAM)] and all(c == (0, 0) for c in init["cab"]), init["p"])
    import struct
    def patch(p, cab, name, f=None): return bytes(p) + bytes(j for c in cab for j in c) + name.encode().ljust(12, b"\0") + bytes(f or [0] * NPARAM)
    mine = [(i * 7 + 3) % 128 for i in range(NPARAM)]
    cab1 = [(jout("SRC_EG2_REV"), jin("DST_LP_CUT")), (jout("SRC_WHITE"), jin("DST_SH_IN"))] + [(0, 0)] * (NCABLE - 2)
    fine = [0] * NPARAM; fine[PK] = 5
    blank = patch(init["p"], [(0, 0)] * NCABLE, "INIT")
    bank = lambda stamp: struct.pack("<I", stamp) + b"".join(patch(mine, cab1, "MINE", fine) if i == 1 else blank for i in range(27))
    path = os.path.join(TMP, "blob0.bin")
    for stamp, ours in ((0, True), (1, False), (6, False)):
        open(path, "wb").write(bank(stamp))
        msgs, out, _ = run("bank", ["300 midi 0xC0 1 0", "600 midi 0xC0 2 0", "4500 end"], {"DINGHY_BLOB0": path})
        S = states(msgs)
        s1, s2 = last(S, 450), last(S, 750)
        if ours:
            check("14 a bank this build saved: preset 2 as saved (knobs, sixteenths, cables, name)",
                  s1 and s1["p"] == mine and s1["f"] == fine and s1["cab"] == cab1 and s1["name"] == "MINE", s1 and (s1["name"], s1["p"]))
        else:
            check("14 a bank stamped %d (another build): gone, preset 2 is FLAT BEAT and 3 DA FUNK" % stamp,
                  s1 and s1["name"] == "FLAT BEAT" and s2 and s2["name"] == "DA FUNK", (s1 and s1["name"], s2 and s2["name"]))
    msgs, out, _ = run("save", ["300 midi 0xC0 4 0", "400 btndown %d" % SEL, "500 enc 3 3", "600 btnup %d" % SEL,
                                "700 btn %d" % SAVE, "4500 end"], {"DINGHY_BLOB0": path})
    check("14 SAVE: the stamp and 27 patches (4 + 27 x %d bytes)" % (64 + NPARAM), "blob 0 saved (%d B)" % (4 + 27 * (64 + NPARAM)) in out,
          [l for l in out.splitlines() if "saved" in l])
    blob = open(path, "rb").read()
    check("14 ... stamped 0, the host build's", blob[:4] == struct.pack("<I", 0), blob[:4])
    msgs, _, _ = run("save2", ["300 midi 0xC0 4 0", "600 end"], {"DINGHY_BLOB0": path})
    s4 = last(states(msgs), 450)
    check("14 ... and read again: the fine turn kept (PEAK and 3/16)", s4 and s4["f"][PK] == 3, s4 and s4["f"])

    # 15. VIEW: the page, the patch page's chosen cable, SEL held (what tools/fm1_record.py films the screen by)
    msgs, _, _ = run("view", ["500 btn 8", "800 btn 6", "1100 enc 2 3", "1400 btn 6", "1700 enc 0 -2", "2000 btndown 3",
                              "2300 btnup 3", "2600 btn 6", "2800 btndown 3", "2900 btnup 3", "3200 end"])
    V = views(msgs)
    for t, want, what in [(500, dict(page=0, cable=0, fine=0), "HOME: VCO 1's page"),
                          (800, dict(page=9, cable=0, fine=0), "EDIT: the patch panel"),
                          (1100, dict(page=9, cable=3, fine=0), "KNOB 1 three on: cable 3"),
                          (1400, dict(page=8, cable=3, fine=0), "EDIT again: the ESP's page"),
                          (1700, dict(page=6, cable=3, fine=0), "SELECT two back: EG 2's"),
                          (2000, dict(page=6, cable=3, fine=1), "SEL held"),
                          (2300, dict(page=6, cable=3, fine=0), "SEL let go"),
                          (2600, dict(page=9, cable=3, fine=0), "EDIT: the patch panel, the cable kept")]:
        d = after(V, t, t + 40)
        check("15 VIEW within 40 ms: %s" % what, d and d[-1][1] == want, d)
    check("15 SEL held on the patch page: not fine", not any(v["fine"] for _, v in after(V, 2600, 3200)), after(V, 2600, 3200))
    check("15 no two VIEWs closer than 30 ms", gaps_ok(V, 30), [t for t, _ in V])

    # 16. CPU: STATE's cpu, the render's peak in us since the computer's last CPU message (TYPE 5). The host build does not
    # time its render (0), so this is the wire: two 7-bit bytes after the name, CPU claimed and nothing else changed by it
    check("16 LINK_CPU_BUDGET_US is the 256 frames at 44.1 kHz the screen counts (5800)", CPU_BUDGET == 5800)
    cpu = lambda ver=LINK_VER, extra=[]: [0xF0, 0x7D, 0x46, 0x32, 0x30, ver, 5] + extra + [0xF7]
    msgs, out, _ = run("cpu", [sysex(300, cpu()), sysex(1300, cpu(LINK_VER - 1)), sysex(2300, cpu(extra=[0])),
                               sysex(2500, cpu(extra=[1000 >> 7, 1000 & 127, 0, 40])), "2800 enc 2 -3", "3800 end"])
    all_msgs += msgs
    S = states(msgs)
    check("16 every STATE's cpu is 0 on the host (no timer)", S and all(s["cpu"] == 0 for _, s in S), [s["cpu"] for _, s in S][:3])
    check("16 ... and its report after it: no block counted (n, cmin, irq, the histogram 0), the window as set",
          S and all(s["n"] == s["cmin"] == s["irq"] == s["irqmin"] == 0 and s["hist"] == [0] * NHIST and
                    s["width"] in (HIST_WIDTH, 40) and s["base"] in (HIST_BASE, 1000) for _, s in S),
          [(s["n"], s["cmin"], s["base"], s["width"]) for _, s in S][:4])
    check("16 CPU messages are claimed by the app (good or not: they are the link's)", not unclaimed(out), unclaimed(out))
    w = after(S, 300, 2790)
    check("16 CPU messages send no STATE and change nothing (not edited)", w and not after(S, 300, 330) and
          all(s == S[0][1] for _, s in w) and not w[-1][1]["flags"] & 2, w and w[-1][1]["flags"])
    w = after(S, 2800, 2850)
    check("16 a knob after them: STATE as ever", w and w[-1][1]["p"][E["P_LP_CUT"]] == turn(127, -3), w)
    check("16 STATE beats on through CPU messages (every 1100 ms)", all(b[0] - a[0] <= 1100 for a, b in zip(S, S[1:])) and S[-1][0] >= 2800,
          [t for t, _ in S])
    w = after(S, 2510)
    check("16 a CPU message with a window: STATE's histogram from then on base 1000 us, 40 us a bin", w and all(
          (s["base"], s["width"]) == (1000, 40) for _, s in w) and all((s["base"], s["width"]) == (HIST_BASE, HIST_WIDTH)
          for _, s in after(S, 0, 2490)), [(t, s["base"], s["width"]) for t, s in S])
    # the C encoder: the peak as two 7-bit bytes, held at 16383 (ms20_link.h link_state, compiled on its own)
    src = os.path.join(TMP, "cpu.c")
    open(src, "w").write('#include <stdio.h>\n#include "ms20_link.h"\nint main(void) { static ms20_patch_t p; link_meta_t m = {0, 0, 3};\n'
                         'static link_cpu_t c; uint8_t b[LINK_MAX]; uint32_t v[] = {0, 1, 127, 128, 5800, 16383, 16384, 99999}, i, k, n, w0, w1;\n'
                         'for (i = 0; i < 8; i++) { c.peak = v[i]; c.min = v[7 - i]; c.n = v[i] * 100u; c.irq_max = v[i] + 1u; c.irq_min = v[i] / 2u;\n'
                         '  c.base = v[i] / 3u; c.width = v[i] / 4u; for (k = 0; k < LINK_NHIST; k++) c.hist[k] = v[i] + k;\n'
                         '  n = link_state(b, &p, &m, &c); printf("%u", n); for (k = n - 80u; k < n; k++) printf(" %u", b[k]); printf("\\n"); }\n'
                         'b[0] = 0x7D; b[1] = 0x46; b[2] = 0x32; b[3] = 0x30; b[4] = LINK_VERSION; b[5] = LINK_CPU; b[6] = 7; b[7] = 104; b[8] = 0; b[9] = 40;\n'
                         'w0 = w1 = 9; int rc = link_cpu_take(b, 6, &w0, &w1); printf("%d %u %u ", rc, w0, w1); printf("%d ", link_cpu_take(b, 7, &w0, &w1));\n'
                         'rc = link_cpu_take(b, 10, &w0, &w1); printf("%d %u %u ", rc, w0, w1); b[9] = 0; rc = link_cpu_take(b, 10, &w0, &w1); printf("%d %u %u ", rc, w0, w1);\n'
                         'b[4] = LINK_VERSION + 1; printf("%d\\n", link_cpu_take(b, 6, &w0, &w1));\n'
                         'static link_lat_t l[3] = {{3, 514, 514, 1542}, {0, 999, 0, 0}, {2, 514, 900, 1414}};\n'
                         'n = link_diag(b, l, 4, 2, 51234, 300000, 17, 3, 35651584); printf("%u", n);\n'
                         'for (k = 0; k < n; k++) printf(" %u", b[k]); printf("\\n"); return 0; }\n')
    exe = os.path.join(TMP, "cpu")
    subprocess.check_call(["cc", "-O1", "-w", "-I" + os.path.join(ROOT, "firmware/src"), "-o", exe, src, "-lm"])
    got = subprocess.run([exe], capture_output=True, text=True).stdout.split("\n")
    u14 = lambda v: [min(v, 16383) >> 7, min(v, 16383) & 127]
    u21 = lambda v: [min(v, 2 ** 21 - 1) >> 14, min(v, 2 ** 21 - 1) >> 7 & 127, min(v, 2 ** 21 - 1) & 127]
    V = (0, 1, 127, 128, 5800, 16383, 16384, 99999)
    want = [" ".join(map(str, [STATE_LEN] + u14(v) + u14(V[7 - i]) + u21(v * 100) + u14(v + 1) + u14(v // 2) + u14(v // 3) + u14(v // 4)
                           + sum((u14(v + k) for k in range(NHIST)), []) + [247])) for i, v in enumerate(V)]
    check("16 link_state: cpu, cmin, n, irq, irqmin, base, width, h[] after the name, 14-bit (n 21) and held there",
          got[:8] == want, [(g, w) for g, w in zip(got, want) if g != w][:1])
    check("16 link_cpu_take: the CPU message, with a window or without (or width 0: the default); not one byte longer, "
          "not another version", got[8] == "0 %d %d -1 0 1000 40 0 %d %d -1" % (HIST_BASE, HIST_WIDTH, HIST_BASE, HIST_WIDTH), got[8:9])
    u28 = lambda v: [v >> 21 & 127, v >> 14 & 127, v >> 7 & 127, v & 127]
    check("16 link_diag: n, min, max, sum (frames) for the keys, MIDI and the main loop's (min 0 with none), the page, the "
          "saves and the longest, the halves, the late entries, the halves missed, the period",
          got[9] == " ".join(map(str, [60, 0xF0, 0x7D, 0x46, 0x32, 0x30, LINK_VER, 6, 0, 0, 3] + u14(514) + u14(514) + u28(1542)
                                      + [0, 0, 0, 0, 0, 0, 0] + u28(0) + [0, 0, 2] + u14(514) + u14(900) + u28(1414)
                                      + [4, 2, 51234 >> 14, 51234 >> 7 & 127, 51234 & 127] + u28(300000) + u28(17) + [0, 3] + u28(35651584)
                                      + [0xF7])),
          got[9:10])

    shutil.rmtree(TMP, ignore_errors=True)
    print("%d checks, %d failed" % (checks, fails))
    return 1 if fails else 0

sys.exit(main())
