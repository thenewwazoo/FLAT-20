#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""ms20.h's MS20_LW: L(t) = ln W(e^t), W Lambert's function (w + ln w = t), as cubics a piece, for ms_d1555t (a 1S1555 in
series with a resistance: the diode's volts are nVT (L(t) - ln rho), t = a / nVT + ln rho + rho, rho = r Is / nVT).

    python3 tools/gen_d1555.py           the table, as ms20.h has it
    python3 tools/gen_d1555.py --check   ms20.h's table is this one, and within 7.6e-6 of L, float as the FM-1 works it

Pieces: t from -16 to 32 a half apart, 32 to 384 four apart (q = 2 t + 32, or t / 4 + 88: piece floor(q), s = q - its
floor). Each is the Hermite cubic through L and L' = 1 / (1 + W) at its ends, c0 + s (c1 + s (c2 + s c3)): within
h^4 max|L''''| / 384 of L (|L''''| is 0.04 at the most, at t near 0), and continuous with its slope."""
import math
import os
import re
import struct
import sys

T0, T1, T2 = -16.0, 32.0, 384.0
H1, H2 = 0.5, 4.0
N1, N2 = int((T1 - T0) / H1), int((T2 - T1) / H2)


def L(t):
    """ln W(e^t) = y, y + e^y = t: Newton, from the right of the root (the function is convex and rising, so it comes down
    to it monotonically), in double"""
    y = t if t < 1 else math.log(t)
    for _ in range(200):
        d = (y + math.exp(y) - t) / (1 + math.exp(y))
        y -= d
        if abs(d) <= 1e-16 * max(1.0, abs(y)):
            break
    return y


def dL(t):
    return 1 / (1 + math.exp(L(t)))


def f32(x):
    return struct.unpack('f', struct.pack('f', x))[0]


def pieces():
    out = []
    for k in range(N1 + N2):
        a, h = (T0 + k * H1, H1) if k < N1 else (T1 + (k - N1) * H2, H2)
        y0, y1, d0, d1 = L(a), L(a + h), dL(a) * h, dL(a + h) * h
        out.append((y0, d0, 3 * (y1 - y0) - 2 * d0 - d1, 2 * (y0 - y1) + d0 + d1))
    return [tuple(f32(c) for c in p) for p in out]


def table():
    p = pieces()
    nums = ['%.8ef' % c for row in p for c in row]
    nums = [re.sub(r'e([+-])0?(\d)', r'e\1\2', n) for n in nums]
    lines, cur = [], '   '
    for n in nums:
        if len(cur) + len(n) + 2 > 120:
            lines.append(cur.rstrip())
            cur = '   '
        cur += ' ' + n + ','
    lines.append(cur.rstrip().rstrip(','))
    return 'static FM1_HOTDATA const float MS20_LW[%d] = {    /* ln W(e^t): t = -16 + k / 2 (k < 96), 32 + 4 (k - 96); c0 + s (c1 + s (c2 + s c3)) */\n%s};' % (4 * len(p), '\n'.join(lines))


def evaluate(p, t):
    """the C's arithmetic, a float a step"""
    t = f32(t)
    q = f32(f32(t * 2.0) + 32.0) if t < T1 else f32(f32(t * 0.25) + 88.0)
    k = int(q)
    s = f32(q - k)
    c = p[k]
    return f32(c[0] + f32(s * f32(c[1] + f32(s * f32(c[2] + f32(s * c[3]))))))


if __name__ == '__main__':
    if '--check' not in sys.argv:
        print(table())
        sys.exit(0)
    src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'firmware', 'src', 'ms20.h')).read()
    ok = table() in src
    print('ms20.h MS20_LW: %s' % ('as generated' if ok else 'NOT the generated table'))
    p = pieces()
    worst, wt = 0.0, 0.0
    n = 200000
    for i in range(n):
        t = T0 + (T2 - T0) * (i + 0.5) / n
        e = abs(evaluate(p, t) - L(f32(t)))
        if e > worst:
            worst, wt = e, t
    print('L(t) from the table, -16 <= t < 384: within %.2e of ln W(e^t) (at t = %.3f): %.2e V of a 1S1555\'s volts'
          % (worst, wt, worst * 1.739 * 0.02569))
    sys.exit(0 if ok and worst < 7.6e-6 else 1)     # (ms20.h says 7.6e-6)
