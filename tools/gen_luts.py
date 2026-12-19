#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Generate and verify ms20.h's precomputed lookup tables and derived circuit constants:
  - MS20_CUT[512] + MS_CUT_*  : tan(pi * g(f) / MS_FS) on [MS_CUT_LO, MS_CUT_HI] (128 Hermite cubics)
  - MS20_MVCA[256]            : Hamamatsu P873-G35-201B photocell gain on [0, 0.06] + [0.06, 1.50] (64 Hermite cubics)
  - VCA_LRHO, VCA_TR          : Lambert-W parameters for Q19's base equation (solved via MS20_LW)
  - NZ_GP, NZ_G8, NZ_G6, NZ_G, NZ_GK : noise generator pole coefficients from NZ_* circuit values in ms20.h

    python3 tools/gen_luts.py           print the generated tables and defines
    python3 tools/gen_luts.py --check   verify ms20.h matches this generator and error bounds hold
"""
import math
import os
import re
import struct
import sys

FS = 88200.0


def f32(x):
    return struct.unpack('f', struct.pack('f', x))[0]


def fmt_arr(name, comment, pieces):
    nums = [re.sub(r'e([+-])0?(\d)', r'e\1\2', '%.8ef' % c) for row in pieces for c in row]
    lines, cur = [], '   '
    for n in nums:
        if len(cur) + len(n) + 2 > 120:
            lines.append(cur.rstrip())
            cur = '   '
        cur += ' ' + n + ','
    lines.append(cur.rstrip().rstrip(','))
    return f'static FM1_HOTDATA const float {name}[{4 * len(pieces)}] = {{ /* {comment} */\n' + '\n'.join(lines) + '};'


def d_num(fn, x, eps=1e-6):
    return (fn(x + eps) - fn(x - eps)) / (2.0 * eps)


# ---- 1. Filter cutoff: tan(pi * g(f) / MS_FS), g(f) = 500 * 2^f / (1 + 500 * 2^f / 75e3)
def cut_tan(f):
    g = 500.0 * (2.0 ** f)
    g = g / (1.0 + g / 75000.0)
    return math.tan(g * math.pi / FS)


def cut_params():
    g_lo = 0.0002 * FS / math.pi
    g_hi = 1.2 * FS / math.pi
    f_lo = math.log2((g_lo / (1.0 - g_lo / 75000.0)) / 500.0)
    f_hi = math.log2((g_hi / (1.0 - g_hi / 75000.0)) / 500.0)
    return f_lo, f_hi, 128.0 / (f_hi - f_lo), math.tan(0.0002), math.tan(1.2)


def cut_pieces():
    f_lo, f_hi, _, _, _ = cut_params()
    n = 128
    h = (f_hi - f_lo) / n
    out = []
    for k in range(n):
        a = f_lo + k * h
        y0, y1 = cut_tan(a), cut_tan(a + h)
        d0, d1 = d_num(cut_tan, a) * h, d_num(cut_tan, a + h) * h
        out.append(tuple(f32(c) for c in (y0, d0, 3 * (y1 - y0) - 2 * d0 - d1, 2 * (y0 - y1) + d0 + d1)))
    return out


def cut_eval(p, f):
    f_lo, f_hi, sc, t_lo, t_hi = cut_params()
    f = f32(f)
    if f <= f32(f_lo):
        return f32(t_lo)
    if f >= f32(f_hi):
        return f32(t_hi)
    q = f32(f32(f - f32(f_lo)) * f32(sc))
    k = int(q)
    s = f32(q - k)
    c = p[k]
    return f32(c[0] + f32(s * f32(c[1] + f32(s * f32(c[2] + f32(s * c[3]))))))


# ---- 2. Modulation VCA photocell: 2^(l * (0.8322 - 0.04434 * l)), l = log2(c)
def mvca_exact(c):
    if c <= 1e-6:
        return 0.0
    l = math.log2(c)
    return 2.0 ** (l * (0.8322 - 0.04434 * l))


def mvca_pieces():
    n1, n2, x1, x2 = 32, 32, 0.06, 1.50
    h1, h2 = x1 / n1, (x2 - x1) / n2

    def dm(x):
        if x <= 1e-6:
            return (mvca_exact(1e-5) - 0.0) / 1e-5
        l = math.log2(x)
        return mvca_exact(x) * (0.8322 - 2.0 * 0.04434 * l) / x

    out = []
    for k in range(n1 + n2):
        a, hh = (k * h1, h1) if k < n1 else (x1 + (k - n1) * h2, h2)
        y0, y1 = mvca_exact(a), mvca_exact(a + hh)
        d0 = (y1 - y0) if a == 0.0 else dm(a) * hh
        d1 = dm(a + hh) * hh
        out.append(tuple(f32(c) for c in (y0, d0, 3 * (y1 - y0) - 2 * d0 - d1, 2 * (y0 - y1) + d0 + d1)))
    return out


def mvca_eval(p, x):
    x = f32(x)
    if x <= f32(1e-6):
        return 0.0
    q = f32(x * f32(32.0 / 0.06)) if x < f32(0.06) else f32(32.0 + f32(f32(x - f32(0.06)) * f32(32.0 / 1.44)))
    k = int(q)
    s = f32(q - k)
    c = p[k]
    return f32(c[0] + f32(s * f32(c[1] + f32(s * f32(c[2] + f32(s * c[3]))))))


# ---- 3. VCA Lambert-W & noise pole constants derived from ms20.h #defines
def parse_define(src, name):
    m = re.search(rf'^#define\s+{name}\s+([^\n]+)', src, re.M)
    assert m, f'missing #define {name} in ms20.h'
    expr = re.sub(r'/\*.*?\*/', '', m.group(1)).strip()
    expr = re.sub(r'(\d)f\b', r'\1', expr)
    expr = re.sub(r'\.f\b', '.0', expr)
    return float(eval(expr, {'__builtins__': {}}))


def derived_constants(src):
    # VCA (Q19 2SC945)
    bf = parse_define(src, 'VCA_BF')
    br = parse_define(src, 'VCA_BR')
    rb = parse_define(src, 'VCA_RB')
    rth = parse_define(src, 'VCA_RTH')
    m_vca = bf * br / (bf + br + 1.0)
    rho = (rb + rth) * (2e-14 / m_vca) / 0.02585
    lrho = math.log(rho)
    tr = lrho + rho

    # Noise generator (TR2 2SC1685S + C8 + C6 + pink R28/C2)
    r32 = parse_define(src, 'NZ_R32')
    c6 = parse_define(src, 'NZ_C6')
    r33 = parse_define(src, 'NZ_R33')
    c7 = parse_define(src, 'NZ_C7')
    r34 = parse_define(src, 'NZ_R34')
    c8 = parse_define(src, 'NZ_C8')
    r36 = parse_define(src, 'NZ_R36')
    h = parse_define(src, 'NZ_H')
    ft = parse_define(src, 'NZ_FT')
    cob = parse_define(src, 'NZ_COB')
    vbe = parse_define(src, 'NZ_VBE')
    r28 = parse_define(src, 'NZ_R28')
    c2 = parse_define(src, 'NZ_C2')
    vc = (15.0 * r33 + (h + 1.0) * r34 * vbe) / (r33 + (h + 1.0) * r34)
    gm = h * (vc - vbe) / r33 / 0.02585
    gpi = gm / h
    cpi = gm / (2.0 * math.pi * ft) - cob
    gp = gpi + 1.0 / r32
    gl = 1.0 / r34 + 1.0 / r36
    rp = 1.0 / gp
    rl = 1.0 / gl
    c0 = (gl + gp + gm) / r33 + gl * gp
    c1 = (c7 + cob) * (gl + gp + gm) + cpi * (1.0 / r33 + gl)
    zo = 1.0 / (1.0 / r34 + (1.0 + gm * rp) / (r33 + rp))
    zi = 1.0 / (gpi + (1.0 + gm * rl) / (r33 + rl))
    k = math.tan(c0 / c1 * (0.5 / FS))
    k8 = math.tan(0.5 / (FS * c8 * (r36 + zo)))
    k6 = math.tan(0.5 / (FS * c6 * (r32 + zi)))
    kp = math.tan(0.5 / (FS * r28 * c2))
    return {
        'VCA_LRHO': lrho,
        'VCA_TR': tr,
        'NZ_GP': k / (1.0 + k),
        'NZ_G8': k8 / (1.0 + k8),
        'NZ_G6': k6 / (1.0 + k6),
        'NZ_G': 1.25 * math.sqrt((1.0 + k) / k),
        'NZ_GK': kp / (1.0 + kp),
    }


def main():
    ms20_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'firmware', 'src', 'ms20.h')
    src = open(ms20_path).read()
    cut_p = cut_pieces()
    mv_p = mvca_pieces()
    cut_str = fmt_arr('MS20_CUT', 'tan(pi*g(f)/fs) on [MS_CUT_LO, MS_CUT_HI], 128 Hermite cubics', cut_p)
    mv_str = fmt_arr('MS20_MVCA', 'photocell gain on [0, 0.06] (32) + [0.06, 1.50] (32) Hermite cubics', mv_p)
    f_lo, f_hi, sc, t_lo, t_hi = cut_params()
    consts = derived_constants(src)

    if '--check' not in sys.argv:
        print(f'#define MS_CUT_LO {f_lo:.8f}f')
        print(f'#define MS_CUT_HI {f_hi:.8f}f')
        print(f'#define MS_CUT_SC {sc:.8f}f')
        print(f'#define MS_CUT_TLO {t_lo:.8e}f')
        print(f'#define MS_CUT_THI {t_hi:.8f}f')
        print(cut_str)
        print(mv_str)
        for k, v in consts.items():
            print(f'#define {k} {v:.8e}f')
        return

    # Verify tables match generated coefficients within float32 rounding tolerance (cross-platform libm safe)
    parsed = {}
    for name, pieces in (('MS20_CUT', cut_p), ('MS20_MVCA', mv_p)):
        m = re.search(rf'static FM1_HOTDATA const float {name}\[(\d+)\] = \{{([^;]+)\}};', src)
        if not m:
            sys.exit(f'ms20.h missing {name}')
        got_vals = [float(x.rstrip('f')) for x in re.findall(r'[-+]?\d+(?:\.\d+)?(?:e[+-]?\d+)?f', m.group(2))]
        want_vals = [c for row in pieces for c in row]
        if len(got_vals) != int(m.group(1)) or len(got_vals) != len(want_vals):
            sys.exit(f'ms20.h {name} length {len(got_vals)} != {len(want_vals)}')
        for i, (got, want) in enumerate(zip(got_vals, want_vals)):
            if abs(got - want) > 2e-6 * abs(want) + 1e-12:
                sys.exit(f'ms20.h {name}[{i}] = {got:.8e}, expected {want:.8e}')
        parsed[name] = [tuple(got_vals[i:i + 4]) for i in range(0, len(got_vals), 4)]

    # Verify derived defines match within 1e-6 relative error
    want_defs = {
        'MS_CUT_LO': f_lo, 'MS_CUT_HI': f_hi, 'MS_CUT_SC': sc, 'MS_CUT_TLO': t_lo, 'MS_CUT_THI': t_hi,
        **consts,
    }
    for name, want in want_defs.items():
        got = parse_define(src, name)
        if abs(got - want) > 1e-6 * max(1.0, abs(want)):
            sys.exit(f'ms20.h {name} = {got:.8e}, expected {want:.8e}')

    # Verify error bounds in float32 using the actual table from ms20.h
    max_cut_rel = 0.0
    for i in range(20001):
        f = f_lo + (f_hi - f_lo) * i / 20000.0
        y = cut_eval(parsed['MS20_CUT'], f)
        ref = cut_tan(f)
        max_cut_rel = max(max_cut_rel, abs(y - ref) / ref)
    if max_cut_rel > 2e-5:
        sys.exit(f'MS20_CUT max rel error {max_cut_rel:.3e} > 2e-5')

    max_mv_abs = 0.0
    for i in range(1, 20000):
        c = 1.49 * i / 20000.0
        y = mvca_eval(parsed['MS20_MVCA'], c)
        max_mv_abs = max(max_mv_abs, abs(y - mvca_exact(c)))
    if max_mv_abs > 6e-5:
        sys.exit(f'MS20_MVCA max abs error {max_mv_abs:.3e} > 6e-5')

    print(f'ms20.h LUTs and derived constants: as generated (MS20_CUT rel {max_cut_rel:.2e}, MS20_MVCA abs {max_mv_abs:.2e})')


if __name__ == '__main__':
    main()
