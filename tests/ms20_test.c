/* SPDX-License-Identifier: GPL-3.0-only */
/* Unit tests for firmware/src/ms20.h: Hz/V pitch, S-trig inputs, filter slopes and self-oscillation,
 * envelope voltages/times, patch panel network behavior, and randomized stability checks.
 *   cc -O2 -Wall -Ifirmware/src -o build/host/ms20_test tests/ms20_test.c -lm && build/host/ms20_test */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ms20.h"

#define W(i) ((i) * 32 + 16)
#define K(x) ((uint8_t)((x) * 12.7f + 0.5f))
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static ms20_t syn;
static ms20_ctl_t ctl;
static float buf[1 << 19], tap[1 << 19];
static int tap_src;
static uint32_t blk = 32;                        /* frames a call (1: a jack's voltage sample by sample; slow) */

static ms20_patch_t init_patch(void)             /* one sawtooth at 8', everything open, EG2 an organ's */
{
    ms20_patch_t p;
    memset(&p, 0, sizeof p);
    p.p[P_V1WAVE] = W(1); p.p[P_V1SCALE] = W(2); p.p[P_V2PITCH] = 64; p.p[P_V2SCALE] = W(1); p.p[P_TUNE] = 64;
    p.p[P_MIX1] = 127; p.p[P_LP_CUT] = 127; p.p[P_MG_WAVE] = 64; p.p[P_MG_RATE] = 64; p.p[P_E2_SUS] = 127; p.p[P_VOLUME] = 127;
    return p;
}
static void cable(ms20_patch_t *p, int i, int src, int dst) { p->cable[i][0] = MS_JACK_OUT(src); p->cable[i][1] = MS_JACK_IN(dst); }
static void join(ms20_patch_t *p, int i, int a, int b) { p->cable[i][0] = (uint8_t)a; p->cable[i][1] = (uint8_t)b; }   /* any two jacks; 0: a loose end */
/* what a jack joined to a source settles at: the source behind rs, the input's own termination (ms20.h's MS_TERM) */
static double loaded_to(double v, double rs, double vt, double rt) { double g = 1 / rs, gt = 1 / rt; return (v * g + vt * gt) / (g + gt); }
static double loaded(double v, double rs, int dst) { return loaded_to(v, rs, MS_TERM[dst][0], MS_TERM[dst][1]); }
/* the wheel's resistance at v volts: a 10 k pot across +-15 V, its middle tap on ground (the KLM-128's CONTROL WHEEL) */
static double wheel_r(double v) { double u = fabs(v) / 15; return 5000 * u * (1 - u); }
/* the photocoupler's cell (Hamamatsu P873-G35-201B, data sheet figure 5): log10 of its resistance in k at i mA */
static double p873_log10r(double i) { double l = log10(i); return 1.284 - 1.0252 * l + 0.1473 * l * l; }
/* the keyboard's trigger reaches the EGs C17 (R85 || (R84 + R83)) ln 2.5 after the key, and leaves them as long after
 * it is let go (KLM-127: IC13, R85 1 M, C17 0.01 uF, R84 1 M, R83 10 M, IC18; test_kbd_trigger): every EG time counted
 * from the key has it in */
#define KT_DELAY (0.01e-6 * (1e6 * 11e6 / 12e6) * log(2.5))
static void fresh(void) { ms20_init(&syn); memset(&ctl, 0, sizeof ctl); ctl.note = 60 * 256; tap_src = 0; blk = 32; }
static void render(const ms20_patch_t *p, uint32_t n)   /* into buf (SIGNAL OUT, volts) and tap (a jack's volts) */
{
    uint32_t i, k;
    for (i = 0; i < n; i += blk) {
        ms20_render(&syn, p, &ctl, buf + i, blk);
        for (k = 0; k < blk; k++) { buf[i + k] *= MS_VFS; tap[i + k] = syn.sv[tap_src]; }
    }
}
static void run(const ms20_patch_t *p, double s) { render(p, (uint32_t)(s * MS_OUT_FS) & ~31u); }
#define N(s) ((uint32_t)((s) * MS_OUT_FS) & ~31u)

static double pitch(const float *x, uint32_t n)  /* rising zero crossings, interpolated */
{
    double first = -1, last = 0, mean = 0;
    uint32_t i, c = 0;
    for (i = 0; i < n; i++) mean += x[i];
    mean /= n;
    for (i = 1; i < n; i++)
        if (x[i - 1] - mean < 0 && x[i] - mean >= 0) {
            double t = i - 1 + (mean - x[i - 1]) / (x[i] - x[i - 1]);
            if (first < 0) first = t;
            last = t;
            c++;
        }
    return c > 1 ? MS_OUT_FS * (c - 1) / (last - first) : 0;
}
static double rms(const float *x, uint32_t n)
{
    double a = 0;
    uint32_t i;
    for (i = 0; i < n; i++) a += (double)x[i] * x[i];
    return sqrt(a / n);
}
static double level_at(const float *x, uint32_t n, double f)   /* the amplitude of one frequency */
{
    double re = 0, im = 0;
    uint32_t i;
    for (i = 0; i < n; i++) {
        double w = 0.5 - 0.5 * cos(2 * M_PI * i / n);
        re += x[i] * w * cos(2 * M_PI * f * i / MS_OUT_FS);
        im += x[i] * w * sin(2 * M_PI * f * i / MS_OUT_FS);
    }
    return 4 * sqrt(re * re + im * im) / n;
}
static double dB(double a) { return 20 * log10(a + 1e-12); }
static double cents(double f, double ref) { return 1200 * log2(f / ref); }
static double peak(const float *x, uint32_t n) { double m = 0; uint32_t i; for (i = 0; i < n; i++) if (fabs(x[i]) > m) m = fabs(x[i]); return m; }

/* The noise generator (KLM-128): TR3's junction, TR2 (2SC1685S: the parts list's rank, hFE 290 .. 460, 365 taken) with R33 2.2 M || C7 47 p from collector to base and
 * R34 4.7 k, C8 into R36 10 k and IC4 (ms20_noise_init). The circuit's answer, worked out here again from the parts:
 * TR2's bias, then the pole of Vc / i = (Yf - gm) / (Yf (GL + g_pi + gm) + GL g_pi), c0 / (2 pi c1) */
static double noise_pole(void)
{
    const double h = 365, r32 = 1e6, r33 = 2.2e6, c7 = 47e-12, cob = 3.5e-12, r34 = 4.7e3, r36 = 10e3, vbe = 0.65;
    double vc = (15 * r33 + (h + 1) * r34 * vbe) / (r33 + (h + 1) * r34), gm = h * (vc - vbe) / r33 / 0.02585;
    double gp = gm / h + 1 / r32, gl = 1 / r34 + 1 / r36, cpi = gm / (2 * M_PI * 150e6) - cob;
    return ((gl + gp + gm) / r33 + gl * gp) / (2 * M_PI * ((c7 + cob) * (gl + gp + gm) + cpi * (1 / r33 + gl)));
}
static void test_pitch(void)
{
    ms20_patch_t p = init_patch();
    static const int note[] = {48, 57, 69, 84};
    static const double hz[] = {130.8128, 220.0, 440.0, 1046.502};
    int i;
    for (i = 0; i < 4; i++) {
        fresh(); ctl.note = note[i] * 256; ctl.gate = 1;
        run(&p, 0.8);
        CHECK(fabs(cents(pitch(buf + N(0.3), N(0.5)), hz[i])) < 1.5, "8', note %d: %.2f Hz, not %.2f", note[i], pitch(buf + N(0.3), N(0.5)), hz[i]);
    }
    for (i = 0; i < 4; i++) {                      /* SCALE: an octave a step, 32' two below 8'; tuned at 8' (the
                                                      adjustment procedure, 7-2: +-2 cents there, +-10 at the others) */
        fresh(); ctl.note = 69 * 256; ctl.gate = 1; p.p[P_V1SCALE] = (uint8_t)W(i);
        run(&p, 0.8);
        CHECK(fabs(cents(pitch(buf + N(0.3), N(0.5)), 110.0 * (1 << i))) < (i == 2 ? 1.5 : 10), "VCO 1 scale %d: %.2f Hz", i, pitch(buf + N(0.3), N(0.5)));
    }
    fresh(); ctl.note = 48 * 256; ctl.gate = 1; p.p[P_V1SCALE] = W(0);   /* R202's trickle, not trimmed out at 32' */
    run(&p, 0.8);
    CHECK(cents(pitch(buf + N(0.3), N(0.5)), 32.7032) > 4 && cents(pitch(buf + N(0.3), N(0.5)), 32.7032) < 10,
          "VCO 1 at 32', the lowest C a few cents sharp (R202 off 8'): %+.1f cents", cents(pitch(buf + N(0.3), N(0.5)), 32.7032));
    p.p[P_V1SCALE] = W(2);
    p = init_patch(); p.p[P_MIX1] = 0; p.p[P_MIX2] = 127;
    for (i = 0; i < 4; i++) {                      /* VCO 2: 16' 8' 4' 2' */
        fresh(); ctl.note = 57 * 256; ctl.gate = 1; p.p[P_V2SCALE] = (uint8_t)W(i);
        run(&p, 0.8);
        CHECK(fabs(cents(pitch(buf + N(0.3), N(0.5)), 110.0 * (1 << i))) < (i == 1 ? 1.5 : 10), "VCO 2 scale %d: %.2f Hz", i, pitch(buf + N(0.3), N(0.5)));
    }
    /* PITCH: 20 cents a step, 63 steps up at +5 (the circuit's R55 75 k onto R47 100 would be +-1.115 octave: ms20.h);
     * MASTER TUNE: +-0.177 */
    fresh(); ctl.note = 57 * 256; ctl.gate = 1; p.p[P_V2SCALE] = W(1); p.p[P_V2PITCH] = 127;
    run(&p, 0.8);
    CHECK(fabs(cents(pitch(buf + N(0.3), N(0.5)), 220.0) - 63 * 20.0) < 15, "PITCH at +5: %+.0f cents", cents(pitch(buf + N(0.3), N(0.5)), 220.0));
    p = init_patch(); p.p[P_TUNE] = 127;
    fresh(); ctl.note = 69 * 256; ctl.gate = 1;
    run(&p, 0.8);
    CHECK(fabs(cents(pitch(buf + N(0.3), N(0.5)), 440.0) - 210.5) < 4, "MASTER TUNE at +5: %+.0f cents", cents(pitch(buf + N(0.3), N(0.5)), 440.0));
}

/* switched on, no key yet: the keyboard's hold capacitor C6 at 0 V, and the VCOs with only R202's trickle, trimmed out
 * at 8' (7-2) but not at 32' */
static double creep(ms20_patch_t *p)              /* VCO 1's cycles a second over 2 s with no key */
{
    uint32_t a;
    fresh();
    run(p, 0.1);
    a = syn.ph1;
    run(p, 2.0);
    return (double)(uint32_t)(syn.ph1 - a) / 4294967296.0 / ((double)N(2.0) / MS_OUT_FS);
}
static void test_power_on(void)
{
    ms20_patch_t p = init_patch();
    double hz = creep(&p);
    CHECK(syn.sv[SRC_KBD_CV] == 0.f, "no key since switching on: KBD CV OUT %.3f V, not 0 (C6 discharged)", syn.sv[SRC_KBD_CV]);
    CHECK(hz < 0.01, "and VCO 1 at 8' stands (%.4f Hz): the offset null cancels R202 there", hz);
    p.p[P_V1SCALE] = W(0);
    hz = creep(&p);
    CHECK(hz > 0.11 && hz < 0.15, "at 32' it creeps on R202's 6.8 nA: %.3f Hz (0.13)", hz);
}

static void test_hz_per_volt(void)
{
    /* VCO 1 + 2 CV IN is linear: the wheel's volts are the frequency. 130.81 Hz a volt at 8'; at 0 V and below, silence */
    ms20_patch_t p = init_patch();
    cable(&p, 0, SRC_WHEEL, DST_VCO_CV);
    fresh(); ctl.gate = 1; ctl.wheel = 51;           /* 2.008 V */
    run(&p, 1.0);
    /* (the wheel, 0.89 k at 2 V, into the VCO's ~400 k input: 0.2 % lower than its own voltage, as on the instrument) */
    CHECK(fabs(cents(pitch(buf + N(0.5), N(0.5)), 130.8128 * loaded(51 * 5.0 / 127, wheel_r(51 * 5.0 / 127), DST_VCO_CV))) < 3, "wheel at 2 V into VCO CV: %.2f Hz", pitch(buf + N(0.5), N(0.5)));
    ctl.wheel = 102;
    run(&p, 1.0);
    CHECK(fabs(cents(pitch(buf + N(0.5), N(0.5)), 130.8128 * loaded(102 * 5.0 / 127, wheel_r(102 * 5.0 / 127), DST_VCO_CV))) < 3, "wheel at 4 V: %.2f Hz (twice the volts, twice the hertz)", pitch(buf + N(0.5), N(0.5)));
    ctl.wheel = -60;
    run(&p, 1.0);
    CHECK(rms(buf + N(0.5), N(0.5)) < 0.005, "a negative CV stops the VCO: rms %.4f V", rms(buf + N(0.5), N(0.5)));
    /* the keyboard's own voltage: 1 V at the lowest C, doubling an octave */
    p = init_patch(); fresh(); tap_src = SRC_KBD_CV; ctl.gate = 1; ctl.note = 48 * 256;
    run(&p, 0.2); CHECK(fabs(tap[N(0.19)] - 1.0) < 1e-3, "KBD CV at C3: %.4f V", tap[N(0.19)]);
    ctl.note = 84 * 256;
    run(&p, 0.2); CHECK(fabs(tap[N(0.19)] - 8.0) < 1e-2, "KBD CV at C6: %.4f V", tap[N(0.19)]);
    /* FM is exponential on top of that: 1.178 octaves a volt with the knob at 10. EG1 reaches the VCOs as -5 V at
     * rest: with EG1 / EXT up, the pitch sits 5.9 octaves low until the envelope has risen */
    p = init_patch(); p.p[P_FM_EG] = 127; p.p[P_E1_ATK] = 0;
    cable(&p, 0, SRC_WHEEL, DST_FREQ);
    fresh(); ctl.note = 69 * 256; ctl.gate = 1; ctl.wheel = -25;       /* -0.984 V */
    run(&p, 1.0);
    /* (FREQ at 10: the top of EG1 / EXT, 100 k A, its wiper on 100 k: 50 k) */
    CHECK(fabs(cents(pitch(buf + N(0.5), N(0.5)), 440.0) - 1200 * 1.178 * loaded_to(-25 * 5.0 / 127, wheel_r(-25 * 5.0 / 127), 0, 50e3)) < 6, "FREQ at -0.98 V, knob 10: %+.0f cents", cents(pitch(buf + N(0.5), N(0.5)), 440.0));
}

static void test_levels(void)
{
    /* one sawtooth at 10 through open filters: 7.5 V p-p at the VCO, a third of it past R4 and the level pot's load,
     * 1 / 427 into the high-pass ... about 1.1 V p-p at SIGNAL OUT ("2 V p-p max") */
    ms20_patch_t p = init_patch();
    double a, b;
    fresh(); ctl.note = 60 * 256; ctl.gate = 1;
    run(&p, 1.0);
    a = peak(buf + N(0.5), N(0.5));
    CHECK(a > 0.4 && a < 0.8, "a sawtooth at SIGNAL OUT: %.2f V peak", a);
    tap_src = SRC_VCO1; run(&p, 0.2);
    CHECK(fabs(peak(tap, N(0.2)) - 3.75) < 0.4, "the sawtooth itself: %.2f V peak", peak(tap, N(0.2)));
    /* both sawtooths are as loud as each other (an MS-20 mini's are within 1 dB) */
    p.p[P_MIX1] = 0; p.p[P_MIX2] = 127; fresh(); ctl.gate = 1; run(&p, 1.0); b = rms(buf + N(0.5), N(0.5));
    p = init_patch(); fresh(); ctl.gate = 1; run(&p, 1.0); a = rms(buf + N(0.5), N(0.5));
    CHECK(fabs(dB(a / b)) < 1.0, "VCO 1's sawtooth against VCO 2's: %+.1f dB", dB(a / b));
    /* the triangle has almost no even harmonics and its third is 15 dB or more down (a flattened tip: more than an ideal triangle's 19) */
    p.p[P_V1WAVE] = W(0); fresh(); ctl.note = 57 * 256; ctl.gate = 1; run(&p, 1.5);
    a = dB(level_at(buf + N(0.5), N(1.0), 660) / level_at(buf + N(0.5), N(1.0), 220));
    CHECK(a < -14 && a > -30, "the triangle's third harmonic: %.1f dB", a);
    /* its table: D2 / D3 (1S1555s) into 100 k, v + nVT ln(1 + v / (100 k Is)) = |saw| (Toshiba's curve) */
    {
        double worst = 0;
        int k;
        for (k = 0; k <= 64; k++) {
            double lo = 0, hi = k * 3.84 / 64, v = 0;
            int j;
            for (j = 0; j < 60; j++) {
                v = 0.5 * (lo + hi);
                if (v + 1.739 * 0.02569 * log(1 + v / (1e5 * 3.11e-9)) > k * 3.84 / 64) hi = v; else lo = v;
            }
            if (fabs(MS20_TRI[k] - v) > worst) worst = fabs(MS20_TRI[k] - v);
        }
        CHECK(worst < 2e-4, "VCO 1's triangle table is the 1S1555's: within %.5f V", worst);
    }
    /* PW: half the cycle at 0, a sliver at 10 (the fundamental falls by more than 12 dB) */
    p.p[P_V1WAVE] = W(2); p.p[P_V1PW] = 0; fresh(); ctl.note = 57 * 256; ctl.gate = 1; run(&p, 1.0); a = level_at(buf + N(0.5), N(0.5), 220);
    b = dB(level_at(buf + N(0.5), N(0.5), 440) / a);
    CHECK(b < -30, "a square has no second harmonic: %.1f dB", b);
    p.p[P_V1PW] = 127; fresh(); ctl.note = 57 * 256; ctl.gate = 1; run(&p, 1.0);
    CHECK(dB(level_at(buf + N(0.5), N(0.5), 220) / a) < -12, "PW at 10 thins the pulse: %.1f dB", dB(level_at(buf + N(0.5), N(0.5), 220) / a));
}

static void test_filters(void)
{
    ms20_patch_t p = init_patch();
    double f, a, b;
    int i;
    /* the adjustment procedure: PEAK at 10, CUTOFF at 5: 500 Hz, both filters */
    p.p[P_MIX1] = 0; p.p[P_LP_CUT] = K(5); p.p[P_LP_PEAK] = 127;
    fresh(); ctl.gate = 1; run(&p, 2.0); f = pitch(buf + N(1.0), N(1.0));
    CHECK(fabs(cents(f, 500)) < 25, "the low-pass sings at %.1f Hz with CUTOFF at 5", f);
    p = init_patch(); p.p[P_MIX1] = 0; p.p[P_HP_CUT] = K(5); p.p[P_HP_PEAK] = 127;
    fresh(); ctl.gate = 1; run(&p, 2.0); f = pitch(buf + N(1.0), N(1.0));
    CHECK(fabs(cents(f, 500)) < 25, "the high-pass sings at %.1f Hz with CUTOFF at 5", f);
    /* from one stop to the other: 13 Hz .. 15.3 kHz on a vintage MS-20 */
    p = init_patch(); p.p[P_MIX1] = 0; p.p[P_LP_PEAK] = 127; p.p[P_LP_CUT] = 0;
    fresh(); ctl.gate = 1; run(&p, 4.0); f = pitch(buf + N(2.0), N(2.0));
    CHECK(f > 10 && f < 16, "CUTOFF at 0: %.1f Hz", f);
    /* ... and goes on singing (solved in floats for vB's step, not vB: the filter froze within seconds) */
    run(&p, 4.0); a = rms(buf + N(2.0), N(2.0));
    CHECK(a > 0.05, "CUTOFF at 0, 6 .. 8 s on: still singing, %.3f V", a);
    p.p[P_LP_CUT] = 127; fresh(); ctl.gate = 1; run(&p, 1.0); f = pitch(buf + N(0.5), N(0.5));
    CHECK(f > 13500 && f < 17000, "CUTOFF at 10: %.0f Hz", f);
    /* where PEAK starts it: not at 8 (the Da Funk patch has both at 8 and no whistle), by 9 */
    for (i = 0; i < 2; i++) {
        p = init_patch(); p.p[P_MIX1] = 0;
        p.p[i ? P_HP_CUT : P_LP_CUT] = K(5); p.p[i ? P_HP_PEAK : P_LP_PEAK] = K(8);
        fresh(); ctl.gate = 1; run(&p, 3.0);
        CHECK(rms(buf + N(2.0), N(1.0)) < 0.01, "%s PEAK 8 does not sing: %.4f V", i ? "high-pass" : "low-pass", rms(buf + N(2.0), N(1.0)));
        p.p[i ? P_HP_PEAK : P_LP_PEAK] = K(9.2);
        fresh(); ctl.gate = 1; run(&p, 3.0);
        CHECK(rms(buf + N(2.0), N(1.0)) > 0.05, "%s PEAK 9.2 sings: %.4f V", i ? "high-pass" : "low-pass", rms(buf + N(2.0), N(1.0)));
    }
    /* slopes, with white noise through each filter at CUTOFF 5 (500 Hz), PEAK 0: the low-pass 12 dB an octave, the
     * high-pass 6 (Stinchcombe 2006, section 7; Doepfer) */
    /* (quietly: at a normal level the amplifier's diodes, which come after the filtering, fill the stop band with
     * what they make of the pass band, and the slope measures shallower) */
    p = init_patch(); p.p[P_V1WAVE] = W(3); p.p[P_MIX1] = K(1.5);
    fresh(); ctl.gate = 1; run(&p, 11.0);
    {
        static float ref[1 << 19];
        uint32_t n = N(10.0), k;
        double lo4 = 0, lo8 = 0, lo2 = 0, hi1 = 0, hi2 = 0, r4 = 0, r8 = 0, r2 = 0, r1 = 0, rq = 0;
        memcpy(ref, buf + N(1.0), n * sizeof(float));
        p.p[P_LP_CUT] = K(5);
        fresh(); ctl.gate = 1; run(&p, 11.0);
        /* band powers by a bank of narrow probes around each centre (the noise is the same sequence each run) */
        for (k = 0; k < 40; k++) {
            double d = pow(2.0, ((int)k - 20) / 80.0);
            lo2 += pow(level_at(buf + N(1.0), n, 2000 * d), 2); r2 += pow(level_at(ref, n, 2000 * d), 2);
            lo4 += pow(level_at(buf + N(1.0), n, 4000 * d), 2); r4 += pow(level_at(ref, n, 4000 * d), 2);
            lo8 += pow(level_at(buf + N(1.0), n, 8000 * d), 2); r8 += pow(level_at(ref, n, 8000 * d), 2);
        }
        /* against the circuit's own answer: two real poles (3300 p against 1000 p, R2 = 1.5 R1: the s term is 2.607),
         * at 500 Hz, over the same with CUTOFF at 10 (15.35 kHz), which the reference went through */
        {
            static const double fq[3] = {2000, 4000, 8000};
            double got[3], want[3];
            int j;
            got[0] = 10 * log10(lo2 / r2); got[1] = 10 * log10(lo4 / r4); got[2] = 10 * log10(lo8 / r8);
            for (j = 0; j < 3; j++) {
                double x = fq[j] / 498.8, y = fq[j] / 15350.0;
                want[j] = -10 * log10(pow(1 - x * x, 2) + pow(2.607 * x, 2)) + 10 * log10(pow(1 - y * y, 2) + pow(2.607 * y, 2));
                CHECK(fabs(got[j] - want[j]) < 1.0, "low-pass at %.0f Hz: %.1f dB, the circuit's %.1f", fq[j], got[j], want[j]);
            }
            a = got[1] - got[0]; b = got[2] - got[1];
            CHECK(a < -9.5 && b < -9.0, "low-pass slope against the open filter: %.1f and %.1f dB an octave", a, b);
        }
        p.p[P_LP_CUT] = 127; p.p[P_HP_CUT] = K(8.5);                     /* 6.4 kHz */
        fresh(); ctl.gate = 1; run(&p, 11.0);
        for (k = 0; k < 40; k++) {
            double d = pow(2.0, ((int)k - 20) / 80.0);
            hi1 += pow(level_at(buf + N(1.0), n, 400 * d), 2); r1 += pow(level_at(ref, n, 400 * d), 2);
            hi2 += pow(level_at(buf + N(1.0), n, 800 * d), 2); rq += pow(level_at(ref, n, 800 * d), 2);
        }
        a = 10 * log10(hi2 / rq) - 10 * log10(hi1 / r1);
        CHECK(a > 4.8 && a < 7.2, "high-pass slope: %.1f dB an octave", a);
    }
    /* the diodes are in the signal's way: a louder input comes out with less than its share (the mixer's two VCOs
     * against one), even with no PEAK at all */
    p = init_patch(); p.p[P_V1WAVE] = W(2); p.p[P_V2WAVE] = W(1); p.p[P_MIX1] = K(6);
    fresh(); ctl.note = 45 * 256; ctl.gate = 1; run(&p, 1.0); a = level_at(buf + N(0.5), N(0.5), 110);
    p.p[P_MIX1] = 127; p.p[P_MIX2] = 127;                            /* the same pulse twice, in step: 2 x, and louder still by the knob */
    fresh(); ctl.note = 45 * 256; ctl.gate = 1; run(&p, 1.0); b = level_at(buf + N(0.5), N(0.5), 110);
    {
        double want = dB(2 * ms_level(1.f, 0.0637f) / ms_level(K(6) / 127.f, 0.0637f));
        CHECK(dB(b / a) < want - 1.0 && dB(b / a) > want - 9.0, "the filters squash: %.1f dB louder in, %.1f dB louder out", want, dB(b / a));
    }
}

/* The envelope generators (KLM-127), worked out here again from the parts. The CMOS switches (CD4007's channels, the
 * CD4069's outputs): the data sheet's volts over milliamps at the row with that gate drive, 0.4 / 1 (5 V), 0.5 / 2.6 (10),
 * 1.5 / 6.8 (15), linear in conductance between; a CMOS input turns at 7.5 V; R166 / R167 and R188 / R190 make Schmitt
 * triggers of 8.25 V up, 6.75 V down; a 1S1555 is Is 3.11 nA, n 1.739 */
static double ron(double vgs)
{
    return 1.0 / (vgs < 10 ? 1 / 400.0 + (vgs - 5) * (2.6e-3 / 0.5 - 1 / 400.0) / 5 : 2.6e-3 / 0.5 + (vgs - 10) * (6.8e-3 / 1.5 - 2.6e-3 / 0.5) / 5);
}
static double tap01(double k) { return ms_taper((float)(k / 127.0)); }
/* the edge pulse (C43 .022 uF, R185 10 k, R191 / R192 1 M, D28): pin 13 = E - D28's drop, held off until it falls to
 * 7.5 V; D28's drop as at the 7.5 uA it carries then. E = (15 - C43 + R185 Vd / R192) / (1 + R185 (2 / 1 M)) decays toward
 * Vd R191 / (R191 + R192) with tau C43 (R185 + 500 k): EG2's gate opens this long after its input is triggered */
static double t_pulse(void)
{
    const double vd = 1.739 * 0.02569 * log(1 + 7.5e-6 / 3.11e-9), e0 = (15 + 10e3 * vd / 1e6) / 1.02, ei = vd / 2;
    return 0.022e-6 * (10e3 + 0.5e6) * log((e0 - ei) / (7.5 + vd - ei));
}
static void test_envelopes(void)
{
    ms20_patch_t p = init_patch();
    uint32_t i, j;
    double t, t4, a, b;
    /* EG1's jacks: OUT 0 V at rest and +5 V at the top, REV OUT +5 V and 0 V (IC18b x -0.75: R163 20 k, R162 15 k;
     * KLM-128's R19 1 k / R18 2 k to +15 V; IC18a, R164 / R165) */
    p.p[P_E1_ATK] = K(3); p.p[P_E1_REL] = K(3);
    fresh(); tap_src = SRC_EG1;
    run(&p, 0.1); CHECK(fabs(tap[N(0.09)]) < 0.01, "EG1 OUT at rest: %.2f V", tap[N(0.09)]);
    ctl.gate = 1; run(&p, 3.0); CHECK(fabs(tap[N(2.9)] - 5.0) < 0.05, "EG1 OUT, key held: %.2f V", tap[N(2.9)]);
    for (i = 0; i < N(3.0) && tap[i] < 5.0 * (1 - exp(-1.0)); i++) ;
    t = i / MS_OUT_FS - KT_DELAY;                    /* ATTACK at 3: 2 M x taper + the N-channel (gate at 15 V), 3.3 uF */
    a = (tap01(K(3)) * 2e6 + ron(15)) * 3.3e-6;
    CHECK(fabs(t / a - 1) < 0.02, "EG1 ATTACK at 3: %.3f s to 63 %% (%.3f)", t, a);
    ctl.gate = 0; run(&p, 3.0);
    for (i = 0; i < N(3.0) && tap[i] > 5.0 * exp(-1.0); i++) ;
    t = i / MS_OUT_FS - KT_DELAY;                    /* RELEASE at 3: + R159 / R160 (667) + the P-channel (gate 10 V under its source) */
    a = (tap01(K(3)) * 2e6 + 2e3 / 3 + ron(10)) * 3.3e-6;
    CHECK(fabs(t / a - 1) < 0.02, "EG1 RELEASE at 3: %.3f s to 37 %% (%.3f)", t, a);
    fresh(); tap_src = SRC_EG1_REV;
    run(&p, 0.1); CHECK(fabs(tap[N(0.09)] - 5.0) < 0.01, "EG1 REV OUT at rest: %.2f V", tap[N(0.09)]);
    /* DELAY 0 is none: with Q20 off, Y = C39 + (15 - C39) R194 / (R155 + R194) = 9.0 V, over the Schmitt's 8.25 V */
    p.p[P_E1_ATK] = 0; fresh(); blk = 1; ctl.gate = 1;
    for (i = 0, j = 0; i < N(0.03); i++) { ms20_render(&syn, &p, &ctl, buf, 1); if (syn.gate1 && !syn.e1g) j++; }
    CHECK(syn.gate1 && syn.e1g && j == 0, "EG1 DELAY at 0: the attack starts with the trigger (%u frames between)", j);
    /* DELAY: C39 6.8 uF through R155 2.2 k + VR27 + R194 3.3 k from Q20's collector, the Schmitt reads Y (R194 over C39)
     * loaded by 11 M: Y = 8.25 V at C39 = R194 (8.25 G - 15 / Ra), toward 15 x 11 M / (11 M + Ra), tau C39 (R194 + Ra || 11 M) */
    p.p[P_E1_DELAY] = K(4); fresh(); tap_src = SRC_EG1; ctl.gate = 1; run(&p, 3.0);
    for (i = 0; i < N(3.0) && tap[i] < 2.5; i++) {}
    {
        double ra = 2.2e3 + tap01(K(4)) * 2e6, g = 1 / ra + 1 / 3.3e3 + 1 / 11e6, vi = 15 * 11e6 / (11e6 + ra), vc = 3.3e3 * (8.25 * g - 15 / ra);
        t = 6.8e-6 * (3.3e3 + ra * 11e6 / (ra + 11e6)) * log(vi / (vi - vc)) + KT_DELAY + ron(15) * 3.3e-6 * log(2.0);
    }
    CHECK(fabs(i / MS_OUT_FS / t - 1) < 0.01, "EG1 DELAY at 4: %.3f s (%.3f)", i / MS_OUT_FS, t);
    t4 = t;
    /* ... and DELAY at 10: 12.1 s (the old 0.69 RC gave 9.4) */
    p.p[P_E1_DELAY] = 127; fresh(); ctl.gate = 1;
    for (i = 0; i < N(13.0) && syn.sv[SRC_EG1] < 2.5f; i += 32) ms20_render(&syn, &p, &ctl, buf, 32);
    {
        double ra = 2.2e3 + 2e6, g = 1 / ra + 1 / 3.3e3 + 1 / 11e6, vi = 15 * 11e6 / (11e6 + ra), vc = 3.3e3 * (8.25 * g - 15 / ra);
        t = 6.8e-6 * (3.3e3 + ra * 11e6 / (ra + 11e6)) * log(vi / (vi - vc)) + KT_DELAY;
    }
    CHECK(fabs(i / MS_OUT_FS / t - 1) < 0.01 && fabs(t - 12.1) < 0.05, "EG1 DELAY at 10: %.2f s (%.2f)", i / MS_OUT_FS, t);
    /* a retrigger soon after: C39 is emptied through R194 and D25 (R194 C39 = 22 ms), so a key again soon after the
     * trigger ends finds it part full (after 1.5 s held, 10 V; 2 ms later 9.3 V, and the new trigger is 8 ms after the
     * key) and the delay is short; 5 s after, the full delay again */
    {
        double full;
        p.p[P_E1_DELAY] = K(4); fresh(); tap_src = SRC_EG1; ctl.gate = 1; run(&p, 1.5); ctl.gate = 0; run(&p, 5.0);
        ctl.gate = 1; run(&p, 1.5);
        for (i = 0; i < N(1.5) && tap[i] < 2.5; i++) {}
        full = i / MS_OUT_FS;
        fresh(); tap_src = SRC_EG1; ctl.gate = 1; run(&p, 1.5); ctl.gate = 0; run(&p, KT_DELAY + 0.002);
        b = syn.c39; ctl.gate = 1;
        for (i = 0; i < N(0.5) && !syn.e1g; i++) ms20_render(&syn, &p, &ctl, buf, 1);
        CHECK(fabs(full / t4 - 1) < 0.01 && b > 9 && i / MS_OUT_FS < 0.15,
              "EG1 DELAY at 4 again: %.3f s after a 5 s gap; after 2 ms of release (C39 at %.1f V) the attack %.0f ms after the key", full, b, i * 1e3 / MS_OUT_FS);
    }

    /* EG2: the attack, from 8.87 V behind R180 || R179 (278) and the P-channel (gate 8.87 V under its source), ends where
     * Q21 comes on: 43 k (0.65 (1 / 43 k + 1 / 150 k + 1 / 100 k) + 15 / 150 k) = 5.42 V. It starts t_pulse after the
     * trigger */
    a = 43e3 * (0.65 * (1 / 43e3 + 1 / 150e3 + 1 / 100e3) + 15 / 150e3);
    CHECK(fabs(t_pulse() - 7.17e-3) < 0.01e-3 && fabs(a - 5.416) < 0.001, "EG2 opens %.2f ms after its trigger; its attack ends at %.3f V", t_pulse() * 1e3, a);
    p = init_patch(); p.p[P_E2_ATK] = K(4); p.p[P_E2_DEC] = K(4); p.p[P_E2_SUS] = 0; p.p[P_E2_REL] = K(3);
    fresh(); tap_src = SRC_EG2_REV; ctl.gate = 1; run(&p, 6.0);
    for (i = 1, t = 0; i < N(6.0); i++) if (tap[i] < t) t = tap[i];
    CHECK(fabs(t + a) < 0.02, "EG2 REV OUT goes down to %.3f V (%.3f)", t, -a);
    for (i = 0; i < N(6.0) && tap[i] > -5.0; i++) ;   /* an RC toward 8.87 V, cut off at 5.42: 0.83 RC to 5 V */
    t = (tap01(K(4)) * 2e6 + 470.0 * 680 / 1150 + ron(15.0 * 680 / 1150)) * 6.8e-6 * log(8.87 / (8.87 - 5.0)) + KT_DELAY + t_pulse();
    CHECK(fabs(i / MS_OUT_FS / t - 1) < 0.01, "EG2 ATTACK at 4: %.3f s (%.3f)", i / MS_OUT_FS, t);
    /* the gate, frame by frame: on t_pulse after the trigger (the attack with it), and on again after a new trigger while
     * HOLD still holds it: the pulse makes a gap, the gap a new attack */
    p = init_patch(); p.p[P_E2_HOLD] = K(6); p.p[P_E2_ATK] = K(2);
    fresh(); blk = 1; ctl.gate = 1;
    for (i = 0, a = -1, b = -1; i < N(0.05); i++) {
        ms20_render(&syn, &p, &ctl, buf, 1);
        if (syn.gate2 && a < 0) a = i;
        if (syn.e2g && b < 0) b = i;
    }
    CHECK(a >= 0 && b >= 0 && fabs((b - a) / MS_OUT_FS - t_pulse()) < 0.05e-3 && syn.e2_st == 1,
          "EG2's gate opens %.3f ms after its input is triggered (%.3f)", (b - a) * 1e3 / MS_OUT_FS, t_pulse() * 1e3);
    run(&p, 0.5); ctl.gate = 0; run(&p, 0.3);
    CHECK(syn.e2g && !syn.gate2 && syn.e2_st == 2, "HOLD at 6: the gate still on 0.3 s after the key");
    ctl.gate = 1; blk = 1;
    for (i = 0, j = 0, a = 0; i < N(0.05); i++) {
        ms20_render(&syn, &p, &ctl, buf, 1);
        if (!syn.e2g) j++;
        if (syn.e2_st == 1) a = 1;
    }
    CHECK(j > 0 && fabs(j / MS_OUT_FS - t_pulse()) < 0.3e-3 && a && syn.e2g, "a new key during HOLD: the gate off %.2f ms, then a new attack", j * 1e3 / MS_OUT_FS);
    /* SUSTAIN: VR31 10 k B, R168 2.7 k across it, R169 4.3 k over it (A: the scan's 43 k), its wiper loaded by R171 +
     * R172 (200 k): REV OUT (IC20a: wiper - EG2) sits at the loaded wiper at rest, 0 V while a key is held */
    {
        const double r1 = 4.3e3 * 2.7e3 / 7e3, v1 = 15 * 2.7 / 7, vt = v1 * 10e3 / (r1 + 10e3), rt = r1 * 10e3 / (r1 + 10e3);
        a = vt * 200e3 / (200e3 + rt);
    }
    p = init_patch(); p.p[P_E2_ATK] = 0; p.p[P_E2_DEC] = K(1); p.p[P_E2_SUS] = 127;
    fresh(); tap_src = SRC_EG2_REV;
    run(&p, 0.1); CHECK(fabs(tap[N(0.09)] - a) < 0.002 && fabs(a - 4.928) < 0.001, "EG2 REV OUT at rest, SUSTAIN 10: %+.3f V (%.3f)", tap[N(0.09)], a);
    ctl.gate = 1; run(&p, 2.0); CHECK(fabs(tap[N(1.9)]) < 0.003, "EG2 REV OUT, key held, SUSTAIN 10: %+.3f V", tap[N(1.9)]);
    /* the decay current crosses the wiper's own resistance: during the decay IC20a sees the wiper moved toward EG2 by
     * rw / (rw + R178 + VR32 + two N-channels) */
    p.p[P_E2_DEC] = 0; p.p[P_E2_SUS] = 64;
    fresh(); tap_src = SRC_EG2_REV; ctl.gate = 1; run(&p, 0.03);
    {
        const double r1 = 4.3e3 * 2.7e3 / 7e3, v1 = 15 * 2.7 / 7, lo = 64 / 127.0 * 10e3;
        double vt = v1 * lo / (r1 + 10e3), rt = (r1 + 10e3 - lo) * lo / (r1 + 10e3), vw, rw, rd, e2 = syn.e2;
        vw = vt * 200e3 / (200e3 + rt); rw = rt * 200e3 / (200e3 + rt);
        rd = 1e3 + 2 * ron(15 - vw);
        b = -(e2 - vw) * rd / (rw + rd);
        CHECK(syn.e2_st == 2 && e2 - vw > 1.0 && fabs(syn.sv[SRC_EG2_REV] - b) < 0.002,
              "DECAY at 0, SUSTAIN 5, EG2 at %.2f V: REV OUT %.3f V (%.3f; %.3f with the wiper stiff)", e2, syn.sv[SRC_EG2_REV], b, vw - e2);
    }
    /* ... so with EG2 / EXT up and SUSTAIN up the low-pass is shut before the note and open during it; TO VCF is R161 1 k
     * into both EG2 / EXT pots (their jacks empty) */
    p = init_patch(); p.p[P_MIX1] = 0; p.p[P_LP_PEAK] = 127; p.p[P_LP_CUT] = K(6); p.p[P_LP_EG] = K(8); p.p[P_E2_REL] = K(5);
    fresh(); cable(&p, 0, SRC_WHEEL, DST_GAIN); ctl.wheel = 127;        /* (the VCA held open, to hear the filter sing) */
    run(&p, 2.0);
    {
        double f0 = pitch(buf + N(1.0), N(1.0)), f1, rp, k;
        rp = 1 / (1 / ms20_rterm(DST_HP_CUT, &p) + 1 / ms20_rterm(DST_LP_CUT, &p));
        k = rp / (rp + 1e3);
        ctl.gate = 1; run(&p, 2.0); f1 = pitch(buf + N(1.0), N(1.0));
        CHECK(fabs(log2(f1 / f0) - 4.928 * k * MS20_CUT_OCTV * ms_amount(K(8) / 127.f, 1.081f)) < 0.05, "EG2 - SUSTAIN on the cutoff: %.0f Hz at rest, %.0f Hz held (R161 into %.1f k: x %.4f)", f0, f1, rp / 1e3, k);
    }
    /* HOLD keeps EG2 (not EG1) on after the key: C42 10 uF from where D30 left it, through VR34 + IC23's output (the
     * 15 V row) toward 15 V, loaded by R190 + R188 (11 M) to the Schmitt's low output, to 8.25 V */
    p = init_patch(); p.p[P_E2_HOLD] = K(3); p.p[P_E2_REL] = 0;
    fresh(); tap_src = SRC_EG2_REV; ctl.gate = 1; run(&p, 0.2); a = syn.c42; ctl.gate = 0; run(&p, 3.0);
    for (i = 0; i < N(3.0) && fabs(tap[i]) < 1.0; i++) {}             /* (REV OUT: 0 V while held, +4.93 V after) */
    {
        double r = tap01(K(3)) * 2e6 + ron(15), vi = 15 * 11e6 / (11e6 + r), re = r * 11e6 / (r + 11e6);
        t = re * 10e-6 * log((vi - a) / (vi - 8.25)) + KT_DELAY + ron(15) * 6.8e-6 * log(4.928 / 3.928);   /* (the release at 0, to 1 V) */
    }
    CHECK(fabs(i / MS_OUT_FS / t - 1) < 0.01 && a < 0.5, "HOLD at 3: %.3f s (%.3f, C42 from %.2f V)", i / MS_OUT_FS, t, a);
    /* EG1's normals as their inputs load them: R1 / R2 (667) into FREQ's 100 k A (EG1 / EXT); R20 / R21 (6.67 k) into
     * CONTROL INPUT (110 k) */
    p = init_patch(); p.p[P_FM_EG] = K(7); join(&p, 0, MS_JACK_IN(DST_EG1_TRIG), 0);   /* (a dummy plug: EG1 stays at rest, -5 V) */
    fresh(); ctl.note = 69 * 256; ctl.gate = 1; run(&p, 1.0);
    {
        double rt = ms20_rterm(DST_FREQ, &p), want = 1200 * 1.178 * ms_amount(K(7) / 127.f, 1.f) * -5.0 * rt / (rt + 2e3 / 3);
        CHECK(fabs(cents(pitch(buf + N(0.5), N(0.5)), 440.0) - want) < 3, "EG1 at rest on FREQ, EG1 / EXT at 7: %+.0f cents (%+.0f; %+.0f unloaded)",
              cents(pitch(buf + N(0.5), N(0.5)), 440.0), want, want * (rt + 2e3 / 3) / rt);
    }
    p = init_patch(); p.p[P_MG_RATE] = 127; p.p[P_E1_ATK] = 0; cable(&p, 0, SRC_MG_TRI, DST_MVCA_IN);
    fresh(); ctl.gate = 1; run(&p, 1.0);
    {
        double c = 5.0 * 110e3 / (110e3 + 20e3 / 3) * 0.2072 - 0.0363, l = log2(c), want = pow(2, l * (0.8322 - 0.04434 * l));
        CHECK(fabs(syn.mvca - want) < 1e-3, "EG1 at the top into the modulation VCA: %.4f (%.4f: %.2f V reach CONTROL)", syn.mvca, want, 5.0 * 110e3 / (110e3 + 20e3 / 3));
    }
}

/* The VCA's base (KLM-127), worked out here again from the parts: EG2 at e2 through R125 100 k, R122 1 M to ground,
 * R124 1 M to Q19's base (2SC945, Green: hFE 283, bR 5, Is 2e-14 A; the base-emitter junction carries m Ib); a source
 * vs behind rs into INITIAL GAIN, through D22 (1S1555: Is 3.11 nA, n 1.739 at 25 C, Toshiba's IF-VF curve) into node B.
 * Returns Ib; *id D22's current */
static double vca_base(double e2, double vs, double rs, double *id)
{
    const double bf = 283, br = 5, is = 2e-14, vt = 0.02585, m = bf * br / (bf + br + 1);
    const double r125 = 100e3, r122 = 1e6, rb = 1e6, rth = r125 * r122 / (r125 + r122), rnb = 1 / (1 / r125 + 1 / r122 + 1 / rb);
    const double isd = 3.11e-9, nvt = 1.739 * 0.02569;
    double ib = 0, i = 0;
    int k, n;
    for (k = 0; k < 60; k++) {
        double vbe = vt * log(1 + m * ib / is), a = vs - rnb * (e2 / r125 + vbe / rb), lo, hi, vth;
        i = 0;
        if (rs > 0 && a > 0) {                     /* D22: a - x = (rs + node B's 83.3 k) isd (exp(x / nVT) - 1) */
            lo = 0; hi = a;
            for (n = 0; n < 200; n++) { double x = (lo + hi) / 2; if (a - x - (rs + rnb) * isd * (exp(x / nvt) - 1) < 0) hi = x; else lo = x; }
            i = (a - lo) / (rs + rnb);
        }
        vth = e2 * r122 / (r125 + r122) + i * rth;
        lo = 0; hi = 1e-4;
        for (n = 0; n < 200; n++) { ib = (lo + hi) / 2; if (ib * (rb + rth) + vt * log(1 + m * ib / is) > vth) hi = ib; else lo = ib; }
    }
    if (id) *id = i;
    return ib;
}

static void test_vca(void)
{
    /* nothing passes until EG2 is over the transistor's base voltage; INITIAL GAIN opens it without EG2 (diode-OR) */
    ms20_patch_t p = init_patch();
    double a, b;
    fresh(); run(&p, 0.5);
    CHECK(rms(buf + N(0.2), N(0.3)) < 1e-4, "no key, no sound: %.5f V", rms(buf + N(0.2), N(0.3)));
    ctl.gate = 1; run(&p, 0.05); ctl.gate = 0; run(&p, 1.0);   /* a key played and let go: C6 holds its pitch (before
                                                                  any key the VCOs stand at 0 V: nothing to hear) */
    cable(&p, 0, SRC_WHEEL, DST_GAIN); ctl.wheel = 127; run(&p, 0.5); a = rms(buf + N(0.2), N(0.3));
    ctl.wheel = 0; ctl.gate = 1; run(&p, 0.5); b = rms(buf + N(0.2), N(0.3));
    CHECK(a > 0.1 && fabs(dB(a / b)) < 2.5, "INITIAL GAIN at 5 V against a held key: %+.1f dB", dB(a / b));
    ctl.wheel = 127; run(&p, 0.5);
    CHECK(fabs(dB(rms(buf + N(0.2), N(0.3)) / b)) < 1.5, "INITIAL GAIN and EG2 together are no louder than the larger: %+.1f dB", dB(rms(buf + N(0.2), N(0.3)) / b));
    ctl.gate = 0; ctl.wheel = 10; run(&p, 0.5);       /* 0.39 V: under the base voltage (and D22's) */
    CHECK(rms(buf + N(0.2), N(0.3)) < 1e-3, "INITIAL GAIN at 0.4 V: still shut (%.5f V)", rms(buf + N(0.2), N(0.3)));
    /* Q19's base current, from the circuit: EG2 (IC21, a follower) through R125 100 k, R122 1 M to ground, R124 1 M (the
     * resistor for a Green Q19, the rank modelled: hFE 283) to a junction carrying m Ib, m = bF bR / (bF + bR + 1); and
     * INITIAL GAIN through D22 into R124's far end (vca_base) */
    {
        static const int sus[] = {127, 40, 14};
        const double bf = 283, br = 5, is = 2e-14, vt = 0.02585, rth = 100e3 * 1e6 / 1.1e6, m = bf * br / (bf + br + 1);
        int k;
        for (k = 0; k < 3; k++) {
            double vth, lo = 0, hi = 1e-4, ib;
            int n;
            p = init_patch(); p.p[P_E2_SUS] = (uint8_t)sus[k];
            fresh(); ctl.gate = 1; run(&p, 1.5);
            vth = syn.e2 / 1.1;
            for (n = 0; n < 200; n++) { ib = (lo + hi) / 2; if (ib * (1e6 + rth) + vt * log(1 + m * ib / is) > vth) hi = ib; else lo = ib; }
            CHECK(fabs(syn.vca_ib / ib - 1) < 0.01, "Q19's base current at EG2 %.2f V: %.4f uA (R124 1 M, hFE 283: %.4f)", syn.e2, syn.vca_ib * 1e6, ib * 1e6);
        }
        {
            double ib, id;
            p = init_patch(); cable(&p, 0, SRC_WHEEL, DST_GAIN);
            fresh(); ctl.wheel = 127; run(&p, 0.5);
            ib = vca_base(0, 5.0, wheel_r(5.0), &id);
            CHECK(fabs(syn.vca_ib / ib - 1) < 0.01 && fabs(syn.d22_i / id - 1) < 0.01, "... from INITIAL GAIN (5 V, D22 %.2f uA): %.4f uA (%.4f, D22 %.2f uA)", syn.d22_i * 1e6, syn.vca_ib * 1e6, ib * 1e6, id * 1e6);
        }
        /* INITIAL GAIN is a diode into node B, not a resistor: joined to S&H CLOCK (R38 220 k up, R13 100 k down: 4.69 V
         * behind 68.75 k), D22's current pulls the set down; the jack carries what D22 does and nothing else */
        {
            double ib, id, v;
            p = init_patch(); join(&p, 0, MS_JACK_IN(DST_SH_CLOCK), MS_JACK_IN(DST_GAIN));
            fresh(); run(&p, 0.5);
            ib = vca_base(0, 4.69, 68.75e3, &id);
            v = 4.69 - id * 68.75e3;
            CHECK(fabs(syn.jv[DST_SH_CLOCK] - v) < 0.01 && fabs(syn.vca_ib / ib - 1) < 0.01,
                  "S&H CLOCK joined to INITIAL GAIN: the set at %.3f V (D22 %.2f uA: %.3f V; a 1 M termination would give 4.39), Ib %.3f uA (%.3f)",
                  syn.jv[DST_SH_CLOCK], id * 1e6, v, syn.vca_ib * 1e6, ib * 1e6);
            /* ... and with EG2 at the top, node B comes up to within a diode's drop of the set: D22 carries 1.5 uA */
            ctl.gate = 1; run(&p, 1.0);
            ib = vca_base(syn.e2, 4.69, 68.75e3, &id);
            CHECK(fabs(syn.jv[DST_SH_CLOCK] - (4.69 - id * 68.75e3)) < 0.01 && fabs(syn.vca_ib / ib - 1) < 0.01,
                  "... a key held (EG2 %.2f V): the set at %.3f V (D22 %.2f uA), Ib %.3f uA (%.3f)", syn.e2, syn.jv[DST_SH_CLOCK], id * 1e6, syn.vca_ib * 1e6, ib * 1e6);
        }
        /* its small-signal conductance, emitter current over the collector's source: g / (1 + Rs g), g = bR Ib / VT /
         * (1 + bR / (bF + 1)), Rs = R123 || R121; and the collector the forward side: the emitter current swings further
         * with the collector up than down (the reversed direction stops at bR Ib) */
        {
            double si = 0, sv = 0, svv = 0, siv = 0, imax = 0, imin = 0, g, want, ib;
            uint32_t n, cnt = N(0.5);
            p = init_patch();
            fresh(); ctl.gate = 1; run(&p, 1.5);
            blk = 1;
            for (n = 0; n < cnt; n++) {
                double v, i;
                ms20_render(&syn, &p, &ctl, buf, 1);
                v = (syn.lp.vb + K35_NVT * syn.lp.x - syn.lp_dc) * (220.0 / 6420.0) - syn.vca_c;
                i = syn.vca_i;
                si += i; sv += v; svv += v * v; siv += i * v;
                if (i > imax) imax = i;
                if (i < imin) imin = i;
            }
            ib = syn.vca_ib;
            g = br * ib / vt / (1 + br / (bf + 1));
            want = g / (1 + 6200.0 * 220 / 6420 * g);
            si /= cnt; sv /= cnt;
            g = (siv / cnt - si * sv) / (svv / cnt - sv * sv);      /* the slope of Ie on the source */
            CHECK(fabs(g / want - 1) < 0.04, "Q19 at the top of EG2: %.3f mS from the source (the circuit's %.3f)", g * 1e3, want * 1e3);
            CHECK(imax > -imin * 1.05 && -imin < br * ib, "... forward %.2f uA, reversed %.2f uA (the reverse limit %.2f)", imax * 1e6, -imin * 1e6, br * ib * 1e6);
        }
    }
    /* R120 100 k, Q19's emitter to ground: with no signal, the emitter rests where R120 takes all of Ie:
     * Ie = f(w), w = Rs (Ib - Ie) - Ve + VT ln(1 + 1/bF), Ve = R120 Ie (0.9 mV at the top of EG2); with the VCA shut,
     * C35 lets go of it through R120 alone: 1 s */
    {
        const double br = 5, bf = 283, vt = 0.02585, rs = 6200.0 * 220 / 6420, r120 = 100e3;
        double ib, lo = -1e-6, hi = 1e-6, ie = 0, a, b;
        int n;
        p = init_patch(); p.p[P_MIX1] = 0; p.p[P_E2_REL] = 0;
        fresh(); ctl.gate = 1; run(&p, 1.5);
        ib = syn.vca_ib;
        for (n = 0; n < 200; n++) {
            double w, e;
            ie = (lo + hi) / 2;
            w = rs * (ib - ie) - r120 * ie + vt * log(1 + 1 / bf);
            e = exp(-w / vt);
            if (br * ib * (1 - e) / (e + br / (bf + 1)) > ie) lo = ie; else hi = ie;
        }
        CHECK(fabs(syn.vca_c / (r120 * ie) - 1) < 0.01, "Q19's emitter at rest, EG2 at the top: %.4f mV (R120: %.4f)", syn.vca_c * 1e3, r120 * ie * 1e3);
        ctl.gate = 0; run(&p, 0.2); a = syn.vca_c; run(&p, 1.0); b = syn.vca_c;
        CHECK(fabs(log(a / b) - 1) < 0.02, "... the VCA shut: C35 lets go through R120, %.3f s (R120 C35: 1 s)", 1.0 / log(a / b));
    }
    /* the amplifier after it rolls off at 8.8 kHz (C34 100 p across R118 180 k) */
    p = init_patch(); p.p[P_V1WAVE] = W(3);
    fresh(); ctl.gate = 1; run(&p, 6.0);
    {
        double lo = 0, hi = 0;
        int k;
        double fp = noise_pole();
        /* (each probe over the noise's own spectrum at that frequency: TR2's pole, noise_pole) */
        for (k = 0; k < 60; k++) {
            double fl = 900 + 7 * k, fh = 8842 + 7 * k;
            lo += pow(level_at(buf + N(1.0), N(5.0), fl), 2) * (1 + fl * fl / (fp * fp));
            hi += pow(level_at(buf + N(1.0), N(5.0), fh), 2) * (1 + fh * fh / (fp * fp));
        }
        /* (-3.0 dB of its own, on top of the low-pass's -4.5 dB there even at CUTOFF 10: two real poles, 15.3 kHz) */
        CHECK(fabs(10 * log10(hi / lo) + 7.5) < 1.6, "8.8 kHz against 1 kHz: %.1f dB", 10 * log10(hi / lo));
    }
}

/* the MG's rectangle (KLM-127: IC15a's +13.5 V through D14, a 1S1555, and R145 4.3 k; R146 2.7 k to ground) into a load
 * rt to vt (rt 0: nothing): J7's volts, with D14's drop at the current it carries (Toshiba's curve: Is 3.11 nA, n 1.739),
 * by bisection on the drop */
static double mg_rect_hi(double vt, double rt)
{
    double a = 0, z = 1, x = 0, j = 0, gt = rt > 0 ? 1 / rt : 0;
    int i;
    for (i = 0; i < 60; i++) {
        x = 0.5 * (a + z);
        j = ((13.5 - x) / 4.3e3 + vt * gt) / (1 / 4.3e3 + 1 / 2.7e3 + gt);
        if (3.11e-9 * (exp(x / (1.739 * 0.02569)) - 1) > (13.5 - x - j) / 4.3e3) z = x; else a = x;
    }
    return j;
}
/* C22's current (0.1 uF) in one half of the MG, FREQUENCY p, WAVE FORM w (0 .. 1): IC15a's 13.5 V across R147 2.2 k,
 * VR25 10 k, R148 48; R154 8.2 k; the conducting 2SK30A (Q17 rising, Q18 falling; O rank: IDSS 0.917 mA, VGS(off)
 * 0.95 V, square law, its gate 0.5 V over the channel and fed 13 V through 10 M (R151 / R153): with the divider's
 * current falling, against it rising); its part of VR26 1 M. Bisection on the channel's volts */
static double mg_current(double p, double w, int up)
{
    double rl = 48 + p * 10e3, rh = 2.2e3 + (1 - p) * 10e3, vth = 13.5 * rl / 12248, rs = 8.2e3 + rl * rh / 12248;
    double ra = (up ? w : 1 - w) * 1e6, b = 0.9165e-3 / (0.95 * 0.95), vo = 1.45, a = 0, z = vo, x = 0;
    int i;
    for (i = 0; i < 60; i++) {
        double vn, id;
        x = 0.5 * (a + z);
        id = b * x * (2 * vo - x);
        /* the node n between R154 and the channel; the gate over the channel's lower end (n rising, VR26's falling) */
        vn = up ? -id * ra - x : id * ra + x;
        if ((up ? (vth + vn) / rs - (13.0 - vn) / 10e6 : (vth - vn) / rs + (13.0 - (vn - x)) / 10e6) < id) z = x; else a = x;
    }
    return b * x * (2 * vo - x);
}
static double mg_hz(double p, double w) { return 1 / (0.1e-6 * 5.4 * (1 / mg_current(p, w, 1) + 1 / mg_current(p, w, 0))); }
static void test_triggers(void)
{
    ms20_patch_t p = init_patch();
    uint32_t i, edges = 0;
    /* KBD TRIG OUT: +5 V, to ground while a key is down */
    fresh(); tap_src = SRC_KBD_TRIG; run(&p, 0.1); CHECK(tap[N(0.09)] > 4.5, "KBD TRIG OUT at rest: %.1f V", tap[N(0.09)]);
    ctl.gate = 1; run(&p, 0.1); CHECK(tap[N(0.09)] < 0.5, "KBD TRIG OUT, key down: %.1f V", tap[N(0.09)]);
    /* a plug in TRIG IN takes the keyboard off: the MG's rectangle (0 / +5 V) triggers while it is low */
    p.p[P_MG_RATE] = K(3); p.p[P_E2_SUS] = 0; p.p[P_E2_DEC] = K(1.5);
    cable(&p, 0, SRC_MG_RECT, DST_TRIG);
    fresh(); tap_src = SRC_EG2_REV; run(&p, 2.0);
    for (i = 1; i < N(2.0); i++) if (tap[i - 1] > -2.5 && tap[i] <= -2.5) edges++;
    CHECK(edges >= 10 && edges <= 14, "the MG at 6 Hz triggers EG2 %u times in 2 s, no key", edges);
    /* the momentary switch is a contact to ground: into TRIG IN it is a key; released, the input floats high */
    p = init_patch(); cable(&p, 0, SRC_BUTTON, DST_TRIG);
    fresh(); ctl.gate = 1; run(&p, 0.3); CHECK(rms(buf + N(0.1), N(0.2)) < 1e-3, "switch open in TRIG IN: the keyboard no longer triggers");
    ctl.button = 1; run(&p, 0.3); CHECK(rms(buf + N(0.1), N(0.2)) > 0.1, "switch closed: the note sounds");
    /* EG1 TRIG IN alone: EG2 still follows the keyboard */
    p = init_patch(); cable(&p, 0, SRC_BUTTON, DST_EG1_TRIG);
    fresh(); tap_src = SRC_EG1; ctl.gate = 1; run(&p, 0.3);
    CHECK(tap[N(0.29)] < 0.1 && rms(buf + N(0.1), N(0.2)) > 0.1, "a plug in EG1 TRIG IN: EG1 waits (%.2f V), EG2 plays", tap[N(0.29)]);
}

/* The keyboard's trigger (KLM-127): IC13 -> R85 1 M -> C17 0.01 uF -> R84 1 M -> IC18 with R83 10 M. Frame by frame
 * (22.7 us): kt[] KBD TRIG OUT's volts, eg[] EG2's trigger, cv[] the KBD CV */
static float kt[4096], cvv[4096];
static uint8_t eg[4096];
static void frames(const ms20_patch_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        ms20_render(&syn, p, &ctl, buf, 1);
        kt[i] = syn.sv[SRC_KBD_TRIG]; eg[i] = syn.gate2; cvv[i] = syn.sv[SRC_KBD_CV];
    }
}
static double first_kt(uint32_t n, int low)      /* ms to KBD TRIG OUT's first frame under (low) or over 2.5 V */
{
    uint32_t i;
    for (i = 0; i < n && (low ? kt[i] >= 2.5f : kt[i] <= 2.5f); i++) ;
    return i * 1e3 / MS_OUT_FS;
}
static double first_eg(uint32_t n, int on)
{
    uint32_t i;
    for (i = 0; i < n && eg[i] != on; i++) ;
    return i * 1e3 / MS_OUT_FS;
}
static void test_kbd_trigger(void)
{
    ms20_patch_t p = init_patch();
    /* tau = C17 (R85 || (R84 + R83)); IC18 turns at C17 = -/+ 1/10 of its swing, from +/- 11/12 of IC13's plus 1/12 of
     * its own: tau ln 2.5, the swing cancels out. Both ways the same. */
    const double t_on = KT_DELAY * 1e3;
    /* D11 (1S1555), R82 4.3 k, R81 2.7 k from IC18's 13.5 V: J7's parts (mg_rect_hi), D11's drop at its current: 4.978 V
     * (a fixed 0.65 V gave 4.956) */
    const double vout = mg_rect_hi(0, 0);
    double a, b;
    uint32_t i, n;
    p.p[P_E2_SUS] = 127; p.p[P_PORTA] = 0;
    CHECK(fabs(t_on - 8.40) < 0.01, "the trigger's delay from the parts: %.3f ms", t_on);
    /* at rest: +4.98 V behind 1.66 k; with a key: 0 V behind R81 2.7 k alone (D11 off) */
    fresh(); frames(&p, 64);
    CHECK(fabs(kt[63] - vout) < 0.005, "KBD TRIG OUT at rest: %.3f V (%.3f)", kt[63], vout);
    /* key down: TRIG OUT and the EGs 8.40 ms later (plus the 4558s' slew, 1 V/us: some 0.03 ms) */
    ctl.gate = 1; ctl.note = 60 * 256; n = (uint32_t)(0.03 * MS_OUT_FS); frames(&p, n);
    a = first_kt(n, 1); b = first_eg(n, 1);
    CHECK(fabs(a - t_on) < 0.08, "KBD TRIG OUT falls %.3f ms after the key (%.3f)", a, t_on);
    CHECK(b >= a && b - a < 0.05, "EG2 is triggered %.3f ms after the key, with TRIG OUT", b);
    CHECK(fabs(cvv[(uint32_t)(0.001 * MS_OUT_FS)] - 2.f) < 0.01, "the pitch does not wait for the trigger: KBD CV %.3f V 1 ms after the key", cvv[(uint32_t)(0.001 * MS_OUT_FS)]);
    /* legato: a higher key, then back, the first held all along: the ladder never goes under IC13's 0.441 V, no new trigger */
    ctl.note = 67 * 256; frames(&p, n);
    for (i = 0, a = 1; i < n; i++) if (!eg[i] || kt[i] > 0.1f) a = 0;
    CHECK(a == 1 && syn.e2_st == 2, "legato up: the trigger holds (EG2 stage %u)", syn.e2_st);
    CHECK(fabs(cvv[n - 1] - pow(2, 19 / 12.)) < 0.01, "legato up: the pitch moves (%.3f V)", cvv[n - 1]);
    ctl.note = 60 * 256; frames(&p, n);
    for (i = 0, a = 1; i < n; i++) if (!eg[i] || kt[i] > 0.1f) a = 0;
    CHECK(a == 1 && syn.e2_st == 2, "legato down: the trigger holds (EG2 stage %u)", syn.e2_st);
    /* key up: the same 8.40 ms the other way; the pitch held at once */
    ctl.gate = 0; frames(&p, n);
    a = first_kt(n, 0); b = first_eg(n, 0);
    CHECK(fabs(a - t_on) < 0.08, "KBD TRIG OUT rises %.3f ms after the key is let go (%.3f)", a, t_on);
    CHECK(fabs(b - a) < 0.05, "EG2's trigger ends %.3f ms after the key", b);
    CHECK(fabs(kt[n - 1] - vout) < 0.005, "KBD TRIG OUT back to %.3f V", kt[n - 1]);
    /* a key shorter than the delay never triggers; a gap shorter than it between two keys is no new trigger; a longer one is */
    fresh(); ctl.note = 60 * 256; ctl.gate = 1; frames(&p, (uint32_t)(0.005 * MS_OUT_FS)); ctl.gate = 0; frames(&p, n);
    for (i = 0, a = 0; i < n; i++) a += eg[i] || kt[i] < 2.5f;
    CHECK(a == 0 && syn.e2_st == 0, "a 5 ms key: no trigger at all (EG2 stage %u)", syn.e2_st);
    fresh(); ctl.gate = 1; frames(&p, n); ctl.gate = 0; frames(&p, (uint32_t)(0.006 * MS_OUT_FS)); ctl.gate = 1; ctl.note = 62 * 256; frames(&p, n);
    for (i = 0, a = 1; i < n; i++) if (!eg[i] || kt[i] > 2.5f) a = 0;
    CHECK(a == 1 && syn.e2_st == 2, "a 6 ms gap between two keys: one trigger (EG2 stage %u)", syn.e2_st);
    /* (30 ms is 3.3 tau: C17 has not come all the way back, so the next delay is shorter; after 100 ms it is the full one) */
    ctl.gate = 0; frames(&p, n); ctl.gate = 1; frames(&p, n);
    a = first_kt(n, 1);
    CHECK(syn.e2_st >= 1 && a > 7.5 && a < t_on - 0.2, "a 30 ms gap: a new trigger, %.3f ms after the key", a);
    ctl.gate = 0; frames(&p, 4096); ctl.gate = 1; frames(&p, n);
    a = first_kt(n, 1);
    CHECK(syn.e2_st >= 1 && fabs(a - t_on) < 0.08, "a 93 ms gap: a new trigger, %.3f ms after the key", a);
    /* TRIG OUT's resistance follows D11: into TRIG IN (R193 and, EG1 TRIG IN empty, R158: 110 k to +15 V) it reads
     * D11 solved with the load (5.127 V; 5.106 with a fixed 0.65 V) at rest, R81 2.7 k against 110 k with a key */
    p = init_patch(); cable(&p, 0, SRC_KBD_TRIG, DST_TRIG);
    fresh(); frames(&p, 64);
    a = mg_rect_hi(15, 110e3);
    CHECK(fabs(syn.jv[DST_TRIG] - a) < 0.005, "TRIG OUT into TRIG IN at rest: %.3f V (%.3f)", syn.jv[DST_TRIG], a);
    ctl.gate = 1; frames(&p, n);
    a = loaded_to(0, 2.7e3, 15, 110e3);
    CHECK(fabs(syn.jv[DST_TRIG] - a) < 0.005 && syn.gate2, "TRIG OUT into TRIG IN, key down: %.3f V (%.3f), EG2 triggered", syn.jv[DST_TRIG], a);
    /* the TRIG lamp is LED2, lit by IC18: the keyboard's trigger, 8.4 ms after the key, whatever EG2 does (here a plug
     * in TRIG IN keeps the keyboard off EG2; then HOLD keeps EG2 on after the key) */
    p = init_patch(); cable(&p, 0, SRC_BUTTON, DST_TRIG);
    fresh(); ctl.gate = 1; frames(&p, n);
    CHECK((syn.lamp & 2) && !syn.gate2, "TRIG lamp with a key, the switch open in TRIG IN: lit (EG2 not triggered)");
    p = init_patch(); p.p[P_E2_HOLD] = K(5);
    fresh(); frames(&p, 64); a = syn.lamp & 2;
    ctl.gate = 1; frames(&p, (uint32_t)(0.008 * MS_OUT_FS)); b = syn.lamp & 2;
    frames(&p, (uint32_t)(0.001 * MS_OUT_FS));
    CHECK(!a && !b && (syn.lamp & 2), "TRIG lamp: dark at rest, dark 8 ms after the key, lit at 9 ms");
    ctl.gate = 0; frames(&p, n);
    CHECK(!(syn.lamp & 2) && syn.e2g, "TRIG lamp dark 30 ms after the key, while HOLD keeps EG2's gate on");
}

/* a 1S1555 at i amperes (Toshiba's IF-VF curve: Is 3.11 nA, n 1.739, 25 C) */
static double d1555(double i) { return 1.739 * 0.02569 * log(1 + i / 3.11e-9); }
/* TRIG IN and EG1 TRIG IN (KLM-127): each EG's input is R193 / R158 220 k from +15 V, D31 / D24 to the jack, D27 / D23,
 * R187 / R157 100 k into Q22 / Q20 with R186 / R156 33 k: it turns where the base reaches Vbe (0.65 V, A), D27's
 * cathode at 0.65 x 133 / 33 = 2.620 V, its anode a 1S1555 at 19.7 uA over that, the jack a 1S1555 at what R193 leaves
 * for D31 under it: 2.594 V (with the two drops taken as equal, 2.620). EG1 TRIG IN's switch puts EG1's input on TRIG IN's tip: one plug in TRIG IN works both,
 * and the net sees both pull-ups */
static void test_trig_inputs(void)
{
    ms20_patch_t p = init_patch();
    const double vb27 = 0.65 * 133 / 33 + d1555(0.65 / 33e3), i31 = (15 - vb27) / 220e3 - 0.65 / 33e3, vt = vb27 - d1555(i31);
    /* MG RECT: low, D14 off and R146 2.7 k alone (with 1.66 k for both, as before: 0.223 V); high, D14 at what it carries
     * (mg_rect_hi: 5.127 V; a fixed 5.2 V behind 1.66 k gave 5.346) */
    double lo = loaded_to(0, 2.7e3, 15, 110e3), hi = mg_rect_hi(15, 110e3), v, pv = 15;
    int sawlo = 0, sawhi = 0, both = 1;
    uint32_t i;
    CHECK(fabs(MS_VTRIG - vt) < 1e-4, "a trigger input turns at %.4f V (%.4f: D27 %.4f V at 19.7 uA, D31 %.4f V at %.1f uA)",
          (double)MS_VTRIG, vt, d1555(0.65 / 33e3), d1555(i31), i31 * 1e6);
    /* R80 from IC18: the EGs are triggered with IC18 under the jack's turn less D31's current through R80, once for
     * each EG input on the node (2.594 - 3.48 / 6.96 V: -0.886 / -4.366; with the drops equal, -0.743 / -4.105) */
    CHECK(fabs(KT_IEG - i31) < 1e-9 && fabs(KT_TH1 - (vt - 100e3 * i31)) < 2e-4 && fabs(KT_TH2 - (vt - 200e3 * i31)) < 2e-4,
          "the keyboard triggers EG2 alone under %.3f V, both under %.3f V (D31 at %.2f uA)", (double)KT_TH1, (double)KT_TH2, KT_IEG * 1e6);
    /* the pitch hold: Q13 on (Vbe 0.65 V, A) with its diode (a 1S1555: no designator on the scan) at R133's 6.5 uA */
    CHECK(fabs(KT_Q13 - (-15 * 4.7 / 11.5 + 0.65 + d1555(6.5e-6) + 47e3 * 6.5e-6)) < 1e-4,
          "Q13 holds the pitch with IC13 over %.3f V (the diode %.4f V)", (double)KT_Q13, d1555(6.5e-6));
    /* D28 (EG2's edge pulse) at the 7.5 uA where IC23 pin 13 turns */
    CHECK(fabs(EG_VD28 - d1555(7.5e-6)) < 1e-4, "D28 at 7.5 uA: %.4f V (%.4f)", (double)EG_VD28, d1555(7.5e-6));
    /* the MG's rectangle into TRIG IN, nothing in EG1 TRIG IN: the net settles against 110 k, and both EGs fire */
    p.p[P_MG_RATE] = K(3); cable(&p, 0, SRC_MG_RECT, DST_TRIG);
    fresh(); blk = 1;
    for (i = 0; i < (uint32_t)(0.5 * MS_OUT_FS); i++) {
        ms20_render(&syn, &p, &ctl, buf, 1);
        v = syn.jv[DST_TRIG];
        if (fabs(v - lo) < 0.002) sawlo = 1;
        if (fabs(v - hi) < 0.002) sawhi = 1;
        /* (an EG reads its jack as it stood the sample before: at an edge it may be a frame behind) */
        if (syn.gate1 != syn.gate2 || (syn.gate2 != (v < vt) && syn.gate2 != (pv < vt))) both = 0;
        pv = v;
    }
    CHECK(sawlo && sawhi, "MG RECT into TRIG IN: %.3f V / %.3f V (R193 || R158, 110 k)", lo, hi);
    CHECK(both, "... and EG1 and EG2 both triggered while it is low");
    /* a plug in EG1 TRIG IN takes R158 off TRIG IN's tip: R193 alone */
    join(&p, 1, MS_JACK_IN(DST_EG1_TRIG), 0);
    fresh(); ctl.gate = 0;
    for (i = 0, sawhi = 0; i < (uint32_t)(0.5 * MS_OUT_FS); i++) {
        ms20_render(&syn, &p, &ctl, buf, 1);
        if (fabs(syn.jv[DST_TRIG] - mg_rect_hi(15, 220e3)) < 0.002) sawhi = 1;
        if (syn.gate1) sawhi = -1000;
    }
    CHECK(sawhi == 1, "a dummy plug in EG1 TRIG IN: TRIG IN against R193 alone, EG1 never fires");
    /* the switching point: the wheel (a contact on the tap at rest, ~0.7 k at 2.4 V) into TRIG IN */
    p = init_patch(); cable(&p, 0, SRC_WHEEL, DST_TRIG);
    fresh(); ctl.wheel = 61; run(&p, 0.2);
    CHECK(syn.jv[DST_TRIG] < vt && syn.gate2, "2.48 V in TRIG IN: triggered (%.3f V, under %.2f)", syn.jv[DST_TRIG], vt);
    ctl.wheel = 71; run(&p, 0.2);
    CHECK(syn.jv[DST_TRIG] > vt && !syn.gate2, "2.87 V in TRIG IN: not (%.3f V)", syn.jv[DST_TRIG]);
}

static void test_panel(void)
{
    ms20_patch_t p = init_patch();
    uint32_t i, moved = 0, held = 0;
    double a, b;
    /* the MG: 0.092 Hz .. 20.07 Hz, +-2.7 V (R149 / R150 x 13.5 V); the rectangle 4.98 V (D14) while the triangle falls */
    p.p[P_MG_RATE] = 127; fresh(); tap_src = SRC_MG_TRI; run(&p, 2.0);
    CHECK(fabs(pitch(tap, N(2.0)) / mg_hz(1, 64 / 127.) - 1) < 0.005 && fabs(peak(tap, N(2.0)) - 2.7) < 0.02, "MG at 10: %.2f Hz (%.2f by the circuit), %.2f V",
          pitch(tap, N(2.0)), mg_hz(1, 64 / 127.), peak(tap, N(2.0)));
    /* FREQUENCY at 0: 53 mV from the divider, and the conducting FET's gate current (13 V / 10 M, R151 / R153) is a
     * fifth of C22's: with it, the fall is faster than the rise (the old model, without it: the same, 0.0964 Hz) */
    p.p[P_MG_RATE] = 0; fresh(); tap_src = SRC_MG_TRI; render(&p, N(7.0));
    a = (tap[N(2.5)] - tap[N(0.5)]) / 2.0;          /* rising from 0 to 2.7 V for 3.3 s */
    b = (tap[N(4.0)] - tap[N(6.0)]) / 2.0;          /* then falling, from 3.3 s to 7.6 s */
    CHECK(fabs(a / (mg_current(0, 64 / 127., 1) / 0.1e-6) - 1) < 0.005 && fabs(b / (mg_current(0, 64 / 127., 0) / 0.1e-6) - 1) < 0.005,
          "MG at 0: rising %.4f V/s, falling %.4f V/s (%.4f, %.4f by the circuit: %.3f Hz, rising %.1f %% of it)", a, b,
          mg_current(0, 64 / 127., 1) / 0.1e-6, mg_current(0, 64 / 127., 0) / 0.1e-6, mg_hz(0, 64 / 127.),
          100 * mg_hz(0, 64 / 127.) * 5.4 * 0.1e-6 / mg_current(0, 64 / 127., 1));
    /* WAVE FORM at 10 (all of VR26 on Q17's side): the rise at FREQUENCY 0 is the gate current's, 20 % slower than
     * the divider's alone */
    p.p[P_MG_WAVE] = 127; fresh(); tap_src = SRC_MG_TRI; render(&p, N(2.5));
    a = (tap[N(2.0)] - tap[N(0.5)]) / 1.5;
    CHECK(fabs(a / (mg_current(0, 1, 1) / 0.1e-6) - 1) < 0.005, "MG at 0, WAVE FORM 10: rising %.4f V/s (%.4f by the circuit)", a, mg_current(0, 1, 1) / 0.1e-6);
    /* the rectangle: D14 at 1.84 mA, open; LED1 lit while the triangle rises (IC15b high), the rectangle 0 V */
    p = init_patch(); p.p[P_MG_RATE] = K(5); fresh(); tap_src = SRC_MG_RECT; blk = 1;
    for (i = 0, a = 0, b = 1; i < N(0.3); i++) {
        ms20_render(&syn, &p, &ctl, buf, 1);
        if (syn.sv[SRC_MG_RECT] > a) a = syn.sv[SRC_MG_RECT];
        if ((syn.lamp & 1u) != syn.mg_up || (syn.mg_up && syn.sv[SRC_MG_RECT] != 0.f)) b = 0;
    }
    CHECK(fabs(a - mg_rect_hi(0, 0)) < 0.002, "MG rectangle, nothing in J7: %.4f V (%.4f by D14's curve)", a, mg_rect_hi(0, 0));
    CHECK(b == 1, "LED1 (the MG lamp) is lit while the triangle rises and the rectangle is at 0 V");
    /* TOTAL's normal is J3's tip: R72 100 k on R144 1 k (0.990 of the triangle); with J3 into MODULATION VCA's
     * SIGNAL IN (100 k) as well, 50 k on it (0.980). IC6 follows it: x 1 */
    p = init_patch(); fresh(); blk = 1; run(&p, 0.01);
    a = syn.jv[DST_TOTAL] / syn.sv[SRC_MG_TRI];
    cable(&p, 0, SRC_MG_TRI, DST_MVCA_IN); run(&p, 0.01);
    b = syn.jv[DST_TOTAL] / syn.sv[SRC_MG_TRI];
    CHECK(fabs(a - 100 / 101.) < 1e-5 && fabs(b - 50 / 51.) < 1e-5, "TOTAL's normal: %.4f of the MG's triangle, %.4f with J3 patched as well", a, b);
    p = init_patch();
    p.p[P_MG_RATE] = K(5); p.p[P_MG_WAVE] = 127; fresh(); tap_src = SRC_MG_RECT; run(&p, 2.0);
    for (i = 0, a = 0; i < N(2.0); i++) a += tap[i] > 2.5;
    b = pitch(tap, N(2.0));
    p.p[P_MG_WAVE] = K(5); fresh(); tap_src = SRC_MG_RECT; run(&p, 2.0);
    CHECK(a / N(2.0) < 0.05 && fabs(b / pitch(tap, N(2.0)) - 1) < 0.08, "WAVE FORM at 10: the rectangle is high %.1f %% of the time, the rate %.2f against %.2f Hz", 100 * a / N(2.0), b, pitch(tap, N(2.0)));
    /* "sample and hold": follows while CLOCK is high (or unplugged), holds while it is low */
    p = init_patch(); p.p[P_MG_RATE] = K(1); cable(&p, 0, SRC_WHITE, DST_SH_IN);
    fresh(); tap_src = SRC_SH; blk = 1; run(&p, 0.5);
    for (i = 1; i < N(0.5); i++) moved += tap[i] != tap[i - 1];
    CHECK(moved > N(0.5) * 9 / 10, "S&H with no clock follows its input");
    cable(&p, 1, SRC_MG_RECT, DST_SH_CLOCK);
    fresh(); tap_src = SRC_SH; blk = 1; run(&p, 2.0);
    for (i = 1, moved = 0; i < N(2.0); i++) { moved += tap[i] != tap[i - 1]; held += tap[i] == tap[i - 1]; }
    CHECK(moved > N(2.0) / 4 && held > N(2.0) / 4, "S&H on the MG's rectangle: follows %u samples, holds %u", moved, held);
    /* the modulation VCA is opened by EG1 unless something is in CONTROL INPUT, and it is slow (a photocell) */
    p = init_patch(); p.p[P_MG_RATE] = 127; cable(&p, 0, SRC_MG_TRI, DST_MVCA_IN);
    fresh(); tap_src = SRC_MVCA; run(&p, 0.5); a = peak(tap + N(0.3), N(0.2));
    ctl.gate = 1; run(&p, 0.5); b = peak(tap + N(0.3), N(0.2));
    CHECK(a < 0.02 && fabs(b - 2.7) < 0.3, "the modulation VCA: %.3f V with EG1 at rest, %.2f V with a key down", a, b);
    ctl.gate = 0; run(&p, 0.02);
    CHECK(peak(tap, N(0.02)) > 1.0, "... and still open 20 ms after EG1 has gone (%.2f V)", peak(tap, N(0.02)));
    /* a plug in VCO 2 CV IN takes VCO 2 off the keyboard */
    p = init_patch(); p.p[P_MIX1] = 0; p.p[P_MIX2] = 127; cable(&p, 0, SRC_WHEEL, DST_VCO2_CV);
    fresh(); ctl.gate = 1; ctl.note = 72 * 256; ctl.wheel = 51; run(&p, 1.0);
    CHECK(fabs(cents(pitch(buf + N(0.5), N(0.5)), 130.8128 * loaded(51 * 5.0 / 127, wheel_r(51 * 5.0 / 127), DST_VCO2_CV))) < 3, "VCO 2 from the wheel: %.2f Hz whatever the key", pitch(buf + N(0.5), N(0.5)));
    /* PORTAMENTO glides only while a key is down: let go half way and the pitch stays there */
    p = init_patch(); p.p[P_PORTA] = 127; p.p[P_E2_REL] = 127;
    fresh(); ctl.note = 48 * 256; ctl.gate = 1; run(&p, 3.0);
    ctl.note = 72 * 256; run(&p, 0.3); ctl.gate = 0; tap_src = SRC_KBD_CV; run(&p, 1.0);
    CHECK(tap[N(0.99)] > 1.5 && tap[N(0.99)] < 3.5 && fabs(tap[N(0.99)] - tap[N(0.1)]) < 1e-4, "a glide from 1 V to 4 V, let go after 0.3 s: stays at %.2f V", tap[N(0.99)]);
    /* the external signal processor's F-V converter tracks in Hz / V: twice the frequency, twice the volts */
    p = init_patch(); p.p[P_V1WAVE] = W(0); p.p[P_ESP_LEVEL] = K(7); p.p[P_ESP_LOW] = K(2); p.p[P_ESP_HIGH] = K(4); p.p[P_ESP_CV] = 127;
    cable(&p, 0, SRC_VCO1, DST_ESP_IN);
    fresh(); tap_src = SRC_ESP_FV; blk = 1; ctl.gate = 1; ctl.note = 48 * 256; run(&p, 2.0);
    for (i = N(1.0), a = 0; i < N(2.0); i++) a += tap[i] / N(1.0);
    ctl.note = 60 * 256; run(&p, 2.0);
    for (i = N(1.0), b = 0; i < N(2.0); i++) b += tap[i] / N(1.0);
    CHECK(fabs(b / a - 2) < 0.03 && fabs(a - 1.0) < 0.02, "F-V at CV ADJUST 10: %.3f V at 131 Hz, %.3f V at 262 Hz (the keyboard's 1 V, 2 V)", a, b);
    /* two pulses a cycle, each started over by a trigger inside it: the volts rise until the pulses join (1.9 kHz) and
     * then stay at IC3's rail. B5 (988 Hz) gives its own volts, not half */
    ctl.note = 83 * 256; run(&p, 1.0);
    for (i = N(0.5), a = 0; i < N(1.0); i++) a += tap[i] / N(0.5);
    p.p[P_V1SCALE] = W(3); p.p[P_ESP_HIGH] = K(10); ctl.note = 84 * 256; run(&p, 1.0);
    for (i = N(0.5), b = 0; i < N(1.0); i++) b += tap[i] / N(0.5);
    CHECK(fabs(a - 7.551) < 0.03 && fabs(b - 13.5 * 11 / 11.47) < 0.05, "F-V: %.3f V at B5 (988 Hz), %.2f V at 2093 Hz (the pulses joined)", a, b);
    /* F-V CV OUT into VCO 2 CV IN at CV ADJUST 10: behind R36 470 || 11 k (451 ohms), the VCO's 393 k input takes 0.11 %:
     * VCO 2 two cents under VCO 1 */
    p = init_patch(); p.p[P_V1WAVE] = W(0); p.p[P_MIX1] = 0; p.p[P_MIX2] = 127; p.p[P_ESP_LEVEL] = K(7); p.p[P_ESP_LOW] = K(2); p.p[P_ESP_HIGH] = K(4);
    p.p[P_ESP_CV] = 127;
    cable(&p, 0, SRC_VCO1, DST_ESP_IN); cable(&p, 1, SRC_ESP_FV, DST_VCO2_CV);
    fresh(); ctl.gate = 1; ctl.note = 72 * 256; run(&p, 1.5);
    a = pitch(buf + N(1.0), N(0.5)); b = 130.8128 * loaded(4.0, 470.0 * 11e3 / 11470, DST_VCO2_CV);
    CHECK(fabs(cents(a, b)) < 1, "F-V into VCO 2 CV IN at C5: VCO 2 at %.2f Hz (%.2f Hz: %+.1f cents from VCO 1)", a, b, cents(a, 523.2511));
}

/* A knob's sixteenths (ms20_patch_t.f; SEL held on the FM-1): with none, the engine gets exactly p / 127, as before
 * there were any; with them, VCO 2's PITCH moves a sixteenth of its 20 cent step: 1.25 cents */
static void test_fine(void)
{
    ms20_patch_t p = init_patch(), q;
    uint32_t v, i, same = 1;
    double f0, f1, f16, f5;
    for (v = 0; v < 128u; v++) {
        memset(&q, 0, sizeof q);
        memset(q.p, (int)v, sizeof q.p);
        fresh();
        ms20_render(&syn, &q, &ctl, buf, 32);
        for (i = 0; i < MS_NPARAM; i++) same &= syn.sm[i] == (float)v * (1.f / 127.f);
    }
    CHECK(same, "no sixteenths: every knob reaches the engine as exactly p / 127 (the sound of every saved patch unchanged)");
    q = p; ms20_set_knob(&q, P_V2PITCH, 64 * 16 + 16);
    CHECK(q.p[P_V2PITCH] == 65 && q.f[P_V2PITCH] == 0, "sixteen sixteenths are a step: %u and %u/16", q.p[P_V2PITCH], q.f[P_V2PITCH]);
    ms20_set_knob(&q, P_V2PITCH, 127 * 16 + 5);
    CHECK(q.p[P_V2PITCH] == 127 && q.f[P_V2PITCH] == 0 && ms20_knob(&q, P_V2PITCH) == MS_KNOB_MAX, "nothing past 127");
    q.f[P_V2PITCH] = 9;
    CHECK(ms20_knob(&q, P_V2PITCH) == MS_KNOB_MAX, "a stray sixteenth at 127 is read as 127");

    p.p[P_MIX1] = 0; p.p[P_MIX2] = 127;               /* VCO 2 alone at 8', A3 */
#define V2HZ(fine) (q = p, ms20_set_knob(&q, P_V2PITCH, 64 * 16 + (fine)), fresh(), ctl.note = 57 * 256, ctl.gate = 1, \
                    run(&q, 1.5), pitch(buf + N(0.3), N(1.2)))
    f0 = V2HZ(0); f1 = V2HZ(1); f5 = V2HZ(5); f16 = V2HZ(16);
#undef V2HZ
    CHECK(fabs(cents(f1, f0) - 1.25) < 0.1, "PITCH one sixteenth up: %+.3f cents (1.25)", cents(f1, f0));
    CHECK(fabs(cents(f5, f0) - 5 * 1.25) < 0.1, "five sixteenths: %+.3f cents (a slow beat: %.3f Hz)", cents(f5, f0), f5 - f0);
    CHECK(fabs(cents(f16, f0) - 20.0) < 0.1, "sixteen: a whole step, %+.2f cents", cents(f16, f0));
    {   /* five steps a semitone, from the middle: the FM-1's PITCH lands on intervals (flat20.c: turn) */
        static const struct { int st; const char *name; } iv[] = {{7, "a fifth"}, {12, "an octave"}, {-5, "a fourth down"},
                                                                 {4, "a major third"}, {-12, "an octave down"}};
        for (i = 0; i < sizeof iv / sizeof iv[0]; i++) {
            double f;
            q = p; q.p[P_V2PITCH] = (uint8_t)(64 + 5 * iv[i].st); q.f[P_V2PITCH] = 0;
            fresh(); ctl.note = 57 * 256; ctl.gate = 1; run(&q, 1.5); f = pitch(buf + N(0.3), N(1.2));
            CHECK(fabs(cents(f, f0) - 100.0 * iv[i].st) < 0.3, "PITCH %u: %s, %+.2f cents", 64 + 5 * iv[i].st, iv[i].name, cents(f, f0));
        }
    }
}

static void test_noise(void)
{
    /* the spectrum at IC4's output, 88.2 kHz (the engine's own rate: ms20_noise straight), 60 s: the power in
     * one-third-octave bands (an RBJ band-pass each, constant peak gain) against the circuit's single pole, the band-pass's
     * response integrated over the circuit's spectrum (the high-passes, 1.2 Hz and 0.16 Hz, are nothing at 200 Hz) */
    static const double fc[4] = {200, 1600, 6300, 12500};
    static const double tol[4] = {0.25, 0.25, 0.25, 0.8};   /* (12.5 kHz: the trapezoidal pole is 0.49 dB under the circuit's there) */
    double b0[4], b2[4], a1[4], a2[4], st[4][4] = {{0}}, pw[4] = {0}, want[4], fp = noise_pole(), tot = 0, pk = 0;
    uint32_t i, j, n = (uint32_t)(60 * MS_FS);
    ms20_patch_t p = init_patch();
    for (j = 0; j < 4; j++) {
        double w0 = 2 * M_PI * fc[j] / MS_FS, al = sin(w0) * sinh(log(2) / 2 / 3 * w0 / sin(w0)), a0 = 1 + al;
        b0[j] = al / a0; b2[j] = -al / a0; a1[j] = -2 * cos(w0) / a0; a2[j] = (1 - al) / a0;
    }
    fresh();
    for (i = 0; i < n; i++) {
        double x = ms20_noise(&syn);
        tot += x * x;
        if (fabs(x) > pk) pk = fabs(x);
        for (j = 0; j < 4; j++) {                    /* direct form I */
            double y = b0[j] * x + b2[j] * st[j][1] - a1[j] * st[j][2] - a2[j] * st[j][3];
            st[j][1] = st[j][0]; st[j][0] = x; st[j][3] = st[j][2]; st[j][2] = y;
            if (i > 88200) pw[j] += y * y;
        }
    }
    for (j = 0; j < 4; j++) {
        double s = 0, f;
        for (f = 1; f < MS_FS / 2; f += 1) {
            double w = 2 * M_PI * f / MS_FS, cr = 1 + a1[j] * cos(w) + a2[j] * cos(2 * w), ci = -a1[j] * sin(w) - a2[j] * sin(2 * w);
            double nr = b0[j] + b2[j] * cos(2 * w), ni = -b2[j] * sin(2 * w);
            s += (nr * nr + ni * ni) / (cr * cr + ci * ci) / (1 + f * f / (fp * fp));
        }
        want[j] = s;
    }
    {
        double k = NZ_GP / (1.0 - NZ_GP), fe = atan(k) * MS_FS / M_PI;   /* the engine's, unwarped */
        CHECK(fabs(fp - 4103) < 5 && fabs(fe / fp - 1) < 1e-3, "TR2's pole (R33 || C7 against a loop gain of 0.53): %.0f Hz, the engine's %.0f", fp, fe);
    }
    for (j = 1; j < 4; j++) {
        double got = 10 * log10(pw[j] / pw[0]), w = 10 * log10(want[j] / want[0]);
        CHECK(fabs(got - w) < tol[j], "white noise at %.0f Hz against 200 Hz: %.2f dB, the circuit's %.2f", fc[j], got, w);
    }
    /* 5 V p-p at W.NOISE (VR3, the factory's): FLAT-20's reading of it, +-2.5 V as the peaks of two uniform sources
     * summed, an rms of 5 / (2 sqrt 6) = 1.021 V. Through the jack (R37, open): the same signal, and VCO 1's NOISE */
    CHECK(fabs(sqrt(tot / n) / (5 / (2 * sqrt(6))) - 1) < 0.01, "W.NOISE at IC4: %.3f V rms (5 V p-p: 1.021), peaks %.2f V", sqrt(tot / n), pk);
    {
        double t2 = 0, pq = 0, wp = 0, f, s = 0;
        uint32_t m = N(10.0), same = 0;
        p.p[P_V1WAVE] = W(3);
        fresh(); tap_src = SRC_WHITE; blk = 1;
        for (i = 0; i < m; i++) {
            ms20_render(&syn, &p, &ctl, buf, 1);
            t2 += (double)syn.sv[SRC_WHITE] * syn.sv[SRC_WHITE];
            same += syn.sv[SRC_VCO1] == syn.sv[SRC_WHITE];
            if (i > N(1.0)) pq += (double)syn.sv[SRC_PINK] * syn.sv[SRC_PINK];
        }
        CHECK(fabs(sqrt(t2 / m) / 1.0206 - 1) < 0.02, "W.NOISE through the panel: %.3f V rms", sqrt(t2 / m));
        CHECK(same == m, "VCO 1's NOISE is W.NOISE: %u of %u samples", same, m);
        /* P.NOISE: IC4's output through R35 6.8 k into R28 220 k || C2 0.022 uF: x 32.35 below 32.9 Hz (trapezoidal, as the
         * engine has it). Its rms against the circuit's, from the white's spectrum (the pole above, 1.021 V rms) */
        for (f = 0.5; f < MS_FS / 2; f += 0.5) {
            double sw = 1 / (1 + f * f / (fp * fp)), fk = 1 / (2 * M_PI * 220e3 * 0.022e-6);
            s += sw; wp += sw * (220.0 / 6.8) * (220.0 / 6.8) / (1 + f * f / (fk * fk));
        }
        wp = sqrt(wp / s) * 1.0206;
        pq = sqrt(pq / (m - N(1.0) - 1));
        CHECK(fabs(pq / wp - 1) < 0.06, "P.NOISE from the new white: %.2f V rms, the circuit's %.2f", pq, wp);
    }
}

static void test_fuzz(void)                         /* any knobs, any cables, keys and wheel: finite, bounded, and it recovers */
{
    ms20_patch_t p;
    uint32_t seed = 12345, r, i, k, bad = 0, line;
    double worst = 0, worst_line = 0, worst_vca = 0;
    fresh();
    for (r = 0; r < 400; r++) {
        for (i = 0; i < MS_NPARAM; i++) { seed = seed * 1664525u + 1013904223u; p.p[i] = (uint8_t)(seed >> 25); p.f[i] = (uint8_t)(seed >> 3 & 15u); }
        for (i = 0; i < MS_NCABLE; i++) {                       /* any jacks, either kind, loose ends, the same jack twice */
            seed = seed * 1664525u + 1013904223u; p.cable[i][0] = (uint8_t)((seed >> 8) % MS_NJACK);
            seed = seed * 1664525u + 1013904223u; p.cable[i][1] = (uint8_t)((seed >> 8) % MS_NJACK);
        }
        seed = seed * 1664525u + 1013904223u;
        ctl.note = (int32_t)((seed >> 8) % 96) * 256 + 12 * 256; ctl.gate = (seed >> 3) & 1; ctl.wheel = (int32_t)((seed >> 16) % 255) - 127; ctl.button = (seed >> 5) & 1;
        for (k = 0; k < 4096; k += 32) {
            double vin;
            ms20_render(&syn, &p, &ctl, buf + k, 32);
            vin = fabs((syn.lp.vb + K35_NVT * syn.lp.x - syn.lp_dc) * (220.0 / 6420.0));
            if (vin > worst_vca) worst_vca = vin;
        }
        for (i = 0, line = 0; i < MS_NCABLE; i++) line |= p.cable[i][0] == MS_JACK_IN(DST_LINE_OUT) || p.cable[i][1] == MS_JACK_IN(DST_LINE_OUT);
        for (k = 0; k < 4096; k++) {
            buf[k] *= MS_VFS;
            if (!(buf[k] - buf[k] == 0)) bad++;
            if (line) { if (fabs(buf[k]) > worst_line) worst_line = fabs(buf[k]); }
            else if (fabs(buf[k]) > worst) worst = fabs(buf[k]);
        }
    }
    /* (nothing in LINE OUT: the mixer's lead is in SIGNAL OUT, and whatever else is patched there shares its node: the
     * same bound as with a plug in LINE OUT) */
    CHECK(!bad && worst > 0 && worst <= 13.5 * 1.375, "400 random patches: %u samples not finite, the largest %.1f V", bad, worst);
    /* with a plug in LINE OUT: clipped at 13.5 V, but what is in it may be a raw square (the MG's, a trigger), which the
     * half-band decimator rings on: at most 13.5 V times the sum of its taps' sizes (1.375) */
    CHECK(worst_line > 0 && worst_line <= 13.5 * 1.375, "... those with a plug in LINE OUT: the largest %.1f V", worst_line);
    CHECK(worst_vca < 0.04, "400 random patches: VCA transistor input stays within +-0.04 V (peak %.4f V)", worst_vca);
    p = init_patch(); ctl.note = 69 * 256; ctl.gate = 1; ctl.wheel = 0; ctl.button = 0;
    run(&p, 1.5);
    CHECK(fabs(cents(pitch(buf + N(1.0), N(0.5)), 440)) < 2, "and the plain sound after them: %.2f Hz", pitch(buf + N(1.0), N(0.5)));
}

/* The patch panel as wiring (ms20.h, ms20_nets): what a real patch panel does follows from the jacks' own circuits */
static void test_wiring(void)
{
    ms20_patch_t p = init_patch();
    double a, b;
    uint32_t i, moved;
    /* a dummy plug (a cable to nothing) in TRIG IN: the input sits at its pull-up, off; the keys no longer play */
    join(&p, 0, MS_JACK_IN(DST_TRIG), 0);
    fresh(); ctl.gate = 1; run(&p, 0.5);
    CHECK(rms(buf + N(0.2), N(0.3)) < 1e-4, "a dummy plug in TRIG IN: a key down plays nothing (%.5f V)", rms(buf + N(0.2), N(0.3)));
    /* ... in CONTROL INPUT: the modulation VCA sits shut (100 k to ground), whatever EG 1 does */
    p = init_patch(); p.p[P_MG_RATE] = 127; cable(&p, 0, SRC_MG_TRI, DST_MVCA_IN); join(&p, 1, MS_JACK_IN(DST_MVCA_CTL), 0);
    fresh(); tap_src = SRC_MVCA; ctl.gate = 1; run(&p, 0.5);
    CHECK(peak(tap + N(0.3), N(0.2)) < 0.01, "a dummy plug in CONTROL INPUT: the VCA stays shut (%.3f V)", peak(tap + N(0.3), N(0.2)));
    /* ... in VCO 2 CV IN: off the keyboard, at R207's 0.27 V: a low crawl */
    p = init_patch(); p.p[P_MIX1] = 0; p.p[P_MIX2] = 127; join(&p, 0, MS_JACK_IN(DST_VCO2_CV), 0);
    fresh(); ctl.gate = 1; ctl.note = 72 * 256; run(&p, 2.0);
    CHECK(fabs(cents(pitch(buf + N(1.0), N(1.0)), 130.8128 * 0.27)) < 5, "a dummy plug in VCO 2 CV IN: %.1f Hz whatever the key", pitch(buf + N(1.0), N(1.0)));
    /* the momentary switch into S&H CLOCK: held, the clock is grounded and the S&H holds; let go, it follows again */
    p = init_patch(); cable(&p, 0, SRC_WHITE, DST_SH_IN); cable(&p, 1, SRC_BUTTON, DST_SH_CLOCK);
    fresh(); tap_src = SRC_SH; blk = 1; ctl.button = 1; run(&p, 0.2);
    for (i = 1, moved = 0; i < N(0.2); i++) moved += tap[i] != tap[i - 1];
    CHECK(moved < 10, "the switch held on S&H CLOCK: it holds (%u changes)", moved);
    ctl.button = 0; run(&p, 0.2);
    for (i = 1, moved = 0; i < N(0.2); i++) moved += tap[i] != tap[i - 1];
    CHECK(moved > N(0.2) / 2, "let go: it follows (%u changes)", moved);
    /* two inputs joined: S&H CLOCK's 4.7 V through 69 k against CONTROL INPUT's 110 k to ground: 2.9 V, the VCA part open */
    p = init_patch(); p.p[P_MG_RATE] = 127; cable(&p, 0, SRC_MG_TRI, DST_MVCA_IN); join(&p, 1, MS_JACK_IN(DST_SH_CLOCK), MS_JACK_IN(DST_MVCA_CTL));
    fresh(); tap_src = SRC_MVCA; run(&p, 0.6);
    a = peak(tap + N(0.4), N(0.2));
    {
        double c = loaded(4.69, 68.75e3, DST_MVCA_CTL) * 0.2072 - 0.0363;
        b = 2.7 * pow(10.0, p873_log10r(4.519) - p873_log10r(c * 4.519));
    }
    CHECK(fabs(a - b) < 0.15, "S&H CLOCK joined to CONTROL INPUT: the VCA passes %.2f V of the MG's 2.7 (%.2f by the circuit)", a, b);
    /* KBD CV OUT into CONTROL INPUT: the lowest C (1 V) against the top one (8 V, TR1 saturated at 6.7 mA): the P873's
     * resistance at the two currents, 0.77 and 6.7 mA, about 17 dB apart */
    p = init_patch(); p.p[P_MG_RATE] = 127; cable(&p, 0, SRC_MG_TRI, DST_MVCA_IN); cable(&p, 1, SRC_KBD_CV, DST_MVCA_CTL);
    fresh(); tap_src = SRC_MVCA; ctl.gate = 1; ctl.note = 48 * 256; run(&p, 0.6); a = peak(tap + N(0.4), N(0.2));
    fresh(); tap_src = SRC_MVCA; ctl.gate = 1; ctl.note = 84 * 256; run(&p, 0.6); b = peak(tap + N(0.4), N(0.2));
    {
        double want = 20.0 * (p873_log10r((loaded(1.0, 100.0, DST_MVCA_CTL) * 0.2072 - 0.0363) * 4.519) - p873_log10r(1.49 * 4.519));
        CHECK(fabs(20.0 * log10(b / a) - want) < 0.5, "KBD CV into CONTROL INPUT: the top C %.1f dB over the lowest (%.1f by the P873's curve)",
              20.0 * log10(b / a), want);
    }
    /* two outputs joined: nothing takes the result; the sound is as with no cable */
    p = init_patch(); fresh(); ctl.gate = 1; run(&p, 0.5); a = rms(buf + N(0.2), N(0.3));
    join(&p, 0, MS_JACK_OUT(SRC_MG_TRI), MS_JACK_OUT(SRC_EG1)); fresh(); ctl.gate = 1; run(&p, 0.5); b = rms(buf + N(0.2), N(0.3));
    CHECK(fabs(a - b) < 1e-6, "MG OUT joined to EG 1 OUT: nothing changes (%.4f, %.4f V)", a, b);
    /* a dummy plug in an output: nothing at all */
    join(&p, 0, MS_JACK_OUT(SRC_MG_TRI), 0); fresh(); ctl.gate = 1; run(&p, 0.5);
    CHECK(fabs(rms(buf + N(0.2), N(0.3)) - a) < 1e-6, "a dummy plug in an output: nothing changes");
}

/* LINE OUT * (the FM-1's): the lead to the mixer, normalled to SIGNAL OUT */
static void test_line_out(void)
{
    ms20_patch_t p = init_patch(), q;
    double a, b, lo, hi;
    uint32_t i;
    fresh(); ctl.gate = 1; run(&p, 1.0); a = rms(buf + N(0.5), N(0.5));
    cable(&p, 0, SRC_SIGNAL, DST_LINE_OUT); fresh(); ctl.gate = 1; run(&p, 1.0); b = rms(buf + N(0.5), N(0.5));
    CHECK(a > 0.1 && fabs(dB(b / a)) < 0.05, "SIGNAL OUT into LINE OUT sounds as the normal does: %+.3f dB", dB(b / a));
    CHECK(fabs(pitch(buf + N(0.5), N(0.5)) / 261.6256 - 1) < 0.002, "... at the same pitch: %.2f Hz", pitch(buf + N(0.5), N(0.5)));
    join(&p, 0, MS_JACK_IN(DST_LINE_OUT), 0); fresh(); ctl.gate = 1; run(&p, 0.5);
    CHECK(peak(buf + N(0.1), N(0.4)) < 1e-6, "a dummy plug in LINE OUT: silence (%.6f V)", peak(buf + N(0.1), N(0.4)));
    cable(&p, 0, SRC_KBD_CV, DST_LINE_OUT); fresh(); ctl.gate = 1; ctl.note = 84 * 256; run(&p, 1.5);
    for (i = N(1.0), a = 0; i < N(1.5); i++) a += buf[i];
    a /= N(0.5);
    CHECK(fabs(a) < 0.02, "KBD CV OUT (8 V) into LINE OUT: the mixer's capacitor leaves no DC (%.4f V)", a);
    /* VOLUME (10 k B) with R119 1 k above it; below its wiper the headphone amplifier (R42 || R47: 2.35 k) and, nothing
     * in LINE OUT, the mixer's 10 k lead. At v of the track the wiper gets RL / (1 k + (1 - v) 10 k + RL), RL = v 10 k
     * || 2.35 k || 10 k, and C33 (1 uF) works into all of it: 5 is 10.3 dB under 10; the low cut 61 Hz at 10, 22 Hz at 5.
     * The headphones hear the wiper: -5.74 times what the lead takes, the lead's own channel 1 / MS_LINE_GAIN of it */
    {
        static const double vv[2] = {1.0, 64.0 / 127.0};
        double g[2], fc[2], hi[2], lo[2], ph = 0;
        uint32_t k;
        for (k = 0; k < 2u; k++) {
            double rl = 1 / (1 / (vv[k] * 10e3) + 1 / 2350.0 + 1 / 10e3), rt = 1e3 + (1 - vv[k]) * 10e3 + rl;
            g[k] = rl / rt; fc[k] = 1 / (2 * M_PI * 1e-6 * rt);
            p = init_patch(); p.p[P_VOLUME] = k ? 64 : 127;
            fresh(); tap_src = SRC_PHONES; blk = 1; ctl.gate = 1; ctl.note = 72 * 256; run(&p, 1.0);
            hi[k] = level_at(buf + N(0.5), N(0.5), 523.2511);
            if (!k) ph = level_at(tap + N(0.5), N(0.5), 523.2511) / hi[k];
            p.p[P_V1WAVE] = W(0); p.p[P_V1SCALE] = W(0);              /* a triangle at 32': C1, 32.7 Hz */
            fresh(); ctl.gate = 1; ctl.note = 48 * 256; run(&p, 2.0);
            lo[k] = level_at(buf + N(1.0), N(1.0), 32.7032);
        }
        a = dB(hi[1] / hi[0]) - dB(g[1] / g[0] * (523.2511 / hypot(523.2511, fc[1])) / (523.2511 / hypot(523.2511, fc[0])));
        b = dB(lo[1] / lo[0]) - dB(g[1] / g[0] * (32.7032 / hypot(32.7032, fc[1])) / (32.7032 / hypot(32.7032, fc[0])));
        CHECK(fabs(a) < 0.15 && fabs(b) < 0.3, "VOLUME 5 against 10: %+.2f dB at 523 Hz, %+.2f dB at 32.7 Hz (C33's low cut) from the circuit's",
              dB(hi[1] / hi[0]), dB(lo[1] / lo[0]));
        CHECK(fabs(ph / (5.74 / MS_LINE_GAIN) - 1) < 0.01, "PHONES: %.3f times the FM-1's output (%.3f: the loaded wiper, -5.74)", ph, 5.74 / MS_LINE_GAIN);
    }
    /* SIGNAL LEVEL with SIGNAL OUT in it (a sawtooth, VOLUME 10, the wiper loaded by the headphone amplifier): nothing
     * at 0, then up with the knob (VR7 moving resistance from the first amplifier's input to its feedback), not all at
     * once. PEAK is TR5, on from 11 V out of the envelope follower: a sawtooth's envelope sits well under its peak, so
     * not until 8 (7.8) */
    {
        static const float at[] = {0.f, 1.f, 3.f, 5.f, 6.f, 7.f, 8.f};
        double lv[7];
        int lit[7];
        uint32_t k;
        for (k = 0; k < 7u; k++) {
            p = init_patch(); p.p[P_ESP_LEVEL] = K(at[k]);
            cable(&p, 0, SRC_SIGNAL, DST_ESP_IN); cable(&p, 1, SRC_ESP_AMP, DST_LINE_OUT);
            fresh(); ctl.gate = 1; ctl.note = 36 * 256; run(&p, 0.3);
            for (i = 0, lit[k] = 0; i < 10u; i++) { run(&p, 0.05); lit[k] |= (syn.lamp & 8u) != 0; }
            lv[k] = rms(buf + N(0.0), N(0.05));
        }
        CHECK(lv[0] < 1e-6 && lv[1] > 1e-3 && lv[1] < lv[2] && lv[2] < lv[3] && lv[3] < lv[4],
              "SIGNAL LEVEL 0, 1, 3, 5, 6: %.4f, %.3f, %.3f, %.3f, %.3f V: up with the knob", lv[0], lv[1], lv[2], lv[3], lv[4]);
        CHECK(dB(lv[3] / lv[2]) > 6, "... 3 to 5: %+.1f dB (not all there at once)", dB(lv[3] / lv[2]));
        CHECK(!lit[3] && !lit[4] && !lit[5] && lit[6], "PEAK: dark at 5, 6 and 7, lit at 8 (%d %d %d %d)", lit[3], lit[4], lit[5], lit[6]);
    }
    /* ... the amplifiers as the schematic has them, below clipping: x22 (R49 / R50) after (k 1 M || R53 1 M) over
     * (R51 2.2 k + (1 - k) 1 M): VCO 1's triangle at 262 Hz, peak to peak at the jack and at AMP OUT (C17's roll-off
     * and C15 / C16's well away from it) */
    {
        static const float at[] = {1.f, 2.f, 3.f};
        uint32_t k;
        for (k = 0; k < 3u; k++) {
            double kk = K(at[k]) / 127.0, want = 22 * (kk * 1e6 / (kk + 1)) / (2200 + (1 - kk) * 1e6), vin, got;
            float lo, hi;
            p = init_patch(); p.p[P_V1WAVE] = W(0); p.p[P_ESP_LEVEL] = K(at[k]);
            cable(&p, 0, SRC_VCO1, DST_ESP_IN);
            fresh(); ctl.gate = 1; blk = 1; tap_src = SRC_VCO1; run(&p, 0.3);
            for (i = N(0.1), lo = hi = tap[N(0.1)]; i < N(0.3); i++) { if (tap[i] < lo) lo = tap[i]; if (tap[i] > hi) hi = tap[i]; }
            vin = (hi - lo) * (2200 + (1 - kk) * 1e6) / (1000 + 2200 + (1 - kk) * 1e6);    /* (VCO 1's 1 k against the input) */
            tap_src = SRC_ESP_AMP; run(&p, 0.3);
            for (i = N(0.1), lo = hi = tap[N(0.1)]; i < N(0.3); i++) { if (tap[i] < lo) lo = tap[i]; if (tap[i] > hi) hi = tap[i]; }
            got = (hi - lo) / 0.1093 / vin;
            CHECK(fabs(got / want - 1) < 0.05, "SIGNAL LEVEL %.0f: the amplifiers' gain %.2f (the schematic's %.2f)", at[k], got, want);
        }
    }
    /* the patch from the videos: SIGNAL OUT into the ESP, its BAND PASS OUT to the mixer. The microphone preamp clips
     * (PEAK lit), HIGH CUT shapes what is heard, the dry sound is not */
    p = init_patch(); p.p[P_ESP_LEVEL] = K(8); p.p[P_ESP_LOW] = 0; p.p[P_ESP_HIGH] = K(2);
    cable(&p, 0, SRC_SIGNAL, DST_ESP_IN); cable(&p, 1, SRC_ESP_BPF, DST_LINE_OUT);
    fresh(); ctl.gate = 1; run(&p, 1.0);
    CHECK(rms(buf + N(0.5), N(0.5)) > 0.1 && (syn.lamp & 8u), "SIGNAL OUT -> ESP -> BAND PASS OUT -> LINE OUT: %.2f V, PEAK %s",
          rms(buf + N(0.5), N(0.5)), syn.lamp & 8u ? "lit" : "dark");
    lo = level_at(buf + N(0.5), N(0.5), 261.6256 * 12) / level_at(buf + N(0.5), N(0.5), 261.6256);
    q = p; q.p[P_ESP_HIGH] = K(10); fresh(); ctl.gate = 1; run(&q, 1.0);
    hi = level_at(buf + N(0.5), N(0.5), 261.6256 * 12) / level_at(buf + N(0.5), N(0.5), 261.6256);
    CHECK(dB(hi / lo) > 10, "HIGH CUT from 2 to 10 brings the 12th harmonic up %.1f dB", dB(hi / lo));
}

/* The ESP's filters and outputs (KLM-129), worked out again from the parts. LOW CUT: R55 680 / R56 1 k (0.595 behind
 * 405 ohms) into a unity-gain Sallen-Key high-pass, C12 / C10 .033, R52 / R45 2 k + a gang of VR6 each; HIGH CUT: two
 * Sallen-Key low-passes, .015 and 2 k + a gang of VR5 throughout (C5 taken as .015) */
static double esp_lc_h(double r, double f)       /* the high-pass with the divider's resistance in it, of the divider's volts */
{
    const double rs = 680.0 * 1e3 / 1680, c = 0.033e-6, w = 2 * M_PI * f;
    double re = 1 - w * w * c * c * r * (r + rs), im = w * c * (2 * r + rs);
    return w * w * c * c * r * r / sqrt(re * re + im * im);
}
static double esp_hc_h(double r, double f) { double x = 2 * M_PI * f * r * 0.015e-6; return 1 / ((1 + x * x) * (1 + x * x)); }
/* a section's response, measured: a sine through it (LOW CUT, or HIGH CUT's two), over a whole number of cycles */
static double esp_amp(int lc, const ms20_espf_t *f, double hz, double a)
{
    float st[8] = {0};
    uint32_t n, ns = (uint32_t)(MS_FS * 0.3), nm = (uint32_t)(floor(hz * 0.5) * MS_FS / hz + 0.5);
    double re = 0, im = 0;
    for (n = 0; n < ns + nm; n++) {
        double ph = 2 * M_PI * hz * n / MS_FS, y;
        y = lc ? ms20_esp_lc(st, (float)(a * sin(ph)), f) : ms20_esp_hc(st + 2, ms20_esp_hc(st, (float)(a * sin(ph)), f), f);
        if (n >= ns) { re += y * sin(ph); im += y * cos(ph); }
    }
    return 2 * sqrt(re * re + im * im) / nm / a;
}
static void test_esp(void)
{
    static const float at[] = {0.f, 5.f, 10.f};
    static const double m[] = {0.5, 1, 2};
    ms20_patch_t p;
    ms20_espf_t f;
    uint32_t k, j, i, ok;
    double worst = 0, worst0 = 0, a, b, lo, hi;
    /* each section against the circuit: the trapezoidal solve is the bilinear transform of the circuit, prewarped at
     * the section's corner, so it is the circuit's response at tan-warped frequencies (to 0.01 dB), and the circuit's
     * own at the corner */
    for (k = 0; k < 3u; k++) {
        float kk = K(at[k]) / 127.f;
        double rl, rh, w0l, w0h, cl, ch;
        ms20_esp_filters(&f, kk, kk);
        rl = 2e3 + 100e3 * ms_taper(1.f - kk);
        rh = rl;
        w0l = 1 / (0.033e-6 * sqrt(rl * (rl + 680.0 * 1e3 / 1680)));
        w0h = 1 / (rh * 0.015e-6);
        cl = w0l / tan(w0l / 2 / MS_FS);
        ch = w0h / tan(w0h / 2 / MS_FS);
        for (j = 0; j < 3u; j++) {
            double fl = w0l / (2 * M_PI) * m[j], fh = w0h / (2 * M_PI) * m[j];
            double gl = esp_amp(1, &f, fl, 1), gh = esp_amp(0, &f, fh, 1);
            double el = dB(gl / esp_lc_h(rl, cl * tan(M_PI * fl / MS_FS) / (2 * M_PI)));
            double eh = dB(gh / esp_hc_h(rh, ch * tan(M_PI * fh / MS_FS) / (2 * M_PI)));
            if (fabs(el) > worst) worst = fabs(el);
            if (fabs(eh) > worst) worst = fabs(eh);
            if (j == 1u) {
                if (fabs(dB(gl / esp_lc_h(rl, fl))) > worst0) worst0 = fabs(dB(gl / esp_lc_h(rl, fl)));
                if (fabs(dB(gh / esp_hc_h(rh, fh))) > worst0) worst0 = fabs(dB(gh / esp_hc_h(rh, fh)));
            }
        }
    }
    CHECK(worst < 0.01 && worst0 < 0.01, "ESP LOW CUT, HIGH CUT at 0, 5, 10, half to twice their corners: within %.4f dB of the circuit (warped), %.4f dB at the corners",
          worst, worst0);
    /* the numbers that follow from the parts: LOW CUT 47.2 Hz .. 2.20 kHz (Q 0.498), passing 0.832 in band at 10 (the
     * divider's 405 ohms into R45's 2 k: what the bilinear transform puts at half the sample rate); HIGH CUT 104 Hz ..
     * 5.31 kHz, a quarter (-12 dB) there */
    ms20_esp_filters(&f, 1.f, 1.f);
    {
        float st[4] = {0};
        for (i = 0; i < 4410u; i++) a = ms20_esp_lc(st, i & 1u ? -1.f : 1.f, &f);
        a = fabs(a);
    }
    ms20_esp_filters(&f, 0.f, 0.f);
    b = esp_amp(0, &f, 1 / (2 * M_PI * 102e3 * 0.015e-6), 1);
    CHECK(fabs(a / (2e3 / (2e3 + 680.0 * 1e3 / 1680)) - 1) < 0.002 && fabs(b / 0.25 - 1) < 0.002,
          "LOW CUT 10 at 44.1 kHz: %.4f of the divider's volts (R45 / (R45 + R55 || R56) = 0.832); HIGH CUT 0 at 104 Hz: %.4f", a, b);
    /* IC6a clips: the preamp's full square (13.5 V, 8.04 V after the divider) at 20 Hz, LOW CUT 0: each edge a 16 V
     * step through the high-pass; its output stays at 13.5 V, and the section comes back */
    {
        float st[4] = {0};
        double top = 0, x;
        for (i = 0, ok = 1; i < (uint32_t)MS_FS; i++) {
            x = ms20_esp_lc(st, (fmod(i * 20.0 / MS_FS, 1.0) < 0.5 ? 13.5f : -13.5f) * ESP_KS, &f);
            if (fabs(x) > top) top = fabs(x);
            ok &= x == x;
        }
        for (i = 0; i < (uint32_t)(MS_FS * 0.5); i++) x = ms20_esp_lc(st, 0.f, &f);
        CHECK(ok && top == 13.5 && fabs(x) < 1e-4, "IC6a with a full square at 20 Hz, LOW CUT 0: at its rail (%.2f V), and back to %.1g V", top, x);
    }
    /* THRESHOLD: IC1b's pin 5 from VR3's wiper (R20 680, VR3 10 k B, R1 820 across 15 V) through R21 3.3 k, and R19
     * 100 k from pin 7: the envelope turns TRIG OUT low above the first, high again under the second */
    {
        static const double up[] = {1.555, 7.935, 14.090}, dn[] = {0.501, 6.365, 13.066};
        float vw, kw;
        for (k = 0, ok = 1; k < 3u; k++) {
            ms20_esp_thr(k * 0.5f, &vw, &kw);
            ok &= fabs(vw + kw * 13.5 - up[k]) < 0.002 && fabs(vw - kw * 13.5 - dn[k]) < 0.002;
        }
        ms20_esp_thr(0.5f, &vw, &kw);
        CHECK(ok, "THRESHOLD 5: TRIG low above %.3f V of envelope, high again under %.3f (R19 / R21 and VR3's own resistance)", vw + kw * 13.5, vw - kw * 13.5);
    }
    /* TRIG OUT with nothing in SIGNAL IN: the ESP at rest, IC1b high, D1 at its current: S&H IN (100 k) sees 4.90 V;
     * into TRIG IN it is not a key (FLAT-20 ran the ESP only with a plug in SIGNAL IN, and left TRIG OUT at 0 V: a key
     * held for good) */
    p = init_patch(); cable(&p, 0, SRC_ESP_TRIG, DST_SH_IN);
    fresh(); blk = 1; run(&p, 0.01);
    CHECK(fabs(syn.jv[DST_SH_IN] - mg_rect_hi(0, 100e3)) < 0.002, "ESP TRIG OUT at rest into S&H IN: %.4f V (%.4f by D1's curve: R9 4.3 k, R34 2.7 k)",
          syn.jv[DST_SH_IN], mg_rect_hi(0, 100e3));
    p = init_patch(); cable(&p, 0, SRC_ESP_TRIG, DST_TRIG);
    fresh(); ctl.gate = 1; run(&p, 0.3);
    CHECK(rms(buf + N(0.1), N(0.2)) < 1e-3, "ESP TRIG OUT at rest into TRIG IN: no trigger (%.2g V)", rms(buf + N(0.1), N(0.2)));
    /* a signal over THRESHOLD: TRIG OUT low (0 V behind R34 2.7 k against S&H IN's 100 k), its lamp lit */
    p = init_patch(); p.p[P_V1WAVE] = W(0); p.p[P_ESP_LEVEL] = K(8); p.p[P_ESP_THR] = 0;
    cable(&p, 0, SRC_VCO1, DST_ESP_IN); cable(&p, 1, SRC_ESP_TRIG, DST_SH_IN);
    fresh(); ctl.gate = 1; ctl.note = 72 * 256; run(&p, 0.3);
    CHECK(fabs(syn.jv[DST_SH_IN]) < 1e-6 && (syn.lamp & 4u), "a signal over THRESHOLD: TRIG OUT %.2g V, its lamp %s", syn.jv[DST_SH_IN], syn.lamp & 4u ? "lit" : "dark");
    /* the hysteresis: the same envelope between the two turns keeps whichever state it came in */
    p.p[P_ESP_LEVEL] = K(1.5); fresh(); ctl.gate = 1; tap_src = SRC_ESP_ENV; run(&p, 0.5);
    for (i = N(0.4), lo = 99, hi = 0; i < N(0.5); i++) { if (2 * tap[i] < lo) lo = 2 * tap[i]; if (2 * tap[i] > hi) hi = 2 * tap[i]; }
    a = 0.5 * (lo + hi);                            /* (ENV OUT is half of IC1a's output) */
    for (k = 0, b = -1; k <= 127u; k++) {           /* THRESHOLD where the envelope is half way between the turns */
        float vw, kw;
        ms20_esp_thr(k / 127.f, &vw, &kw);
        if (b < 0 && vw > a) b = k, ok = vw - kw * 13.5 < lo && hi < vw + kw * 13.5;
    }
    lo = hi = 0;
    if (b > 0 && ok) {
        p.p[P_ESP_THR] = (uint8_t)b;
        fresh(); ctl.gate = 1; run(&p, 0.5); hi = syn.jv[DST_SH_IN];
        p.p[P_ESP_THR] = 0; fresh(); ctl.gate = 1; run(&p, 0.5);
        p.p[P_ESP_THR] = (uint8_t)b; run(&p, 0.5); lo = syn.jv[DST_SH_IN];
    }
    CHECK(b > 0 && hi > 4.5 && fabs(lo) < 1e-6, "envelope %.2f V, THRESHOLD %.1f: from rest TRIG OUT stays high (%.2f V), from over it stays low (%.2g V)",
          a, b / 12.7, hi, lo);
}

/* the envelope follower worked out again, finely (16 steps a sample, explicit): C1 1 uF from D4 (1S1555 by Toshiba's
 * curve, bisection) and R48 1 k off IC7's output a, R3 22 k across it */
static double env_id(double v)                   /* D4 + R48 with v across them: the current */
{
    const double n = 1.739 * 0.02569;
    double x, e;
    int i;
    if (v <= 0) return 0;
    x = fmin(v, n * log(1 + v / (1e3 * 3.11e-9)));  /* (Newton from above, in double: to the last bit) */
    for (i = 0; i < 12; i++) { e = 3.11e-9 * exp(x / n); x -= (v - x - 1e3 * (e - 3.11e-9)) / (-1 - 1e3 * e / n); }
    return 3.11e-9 * (exp(x / n) - 1);
}
static double env_ref(double c1, double a, double dt) { return c1 + dt * (env_id(a - c1) - c1 / 22e3) / 1e-6; }
/* the F-V low-pass worked out again, finely (16 steps a sample, explicit): R1 (R37 + gang + 221 ohms) to X, C11 X to the output, R2 (gang + R54)
 * to P, C6 to ground; the output P, or the rail with P past it */
static void fv_ref(double *c11, double *c6, double vin, double r1, double r2, double dt)
{
    double p = *c6, o = p > 13.5 ? 13.5 : p, x = o + *c11, i2 = (x - p) / r2, i1 = (vin - x) / r1 - i2;
    *c11 += dt * i1 / 0.056e-6;
    *c6 += dt * i2 / 0.056e-6;
}
static void test_esp_env_fv(void)
{
    float st[2] = {0, 0}, v = 0;
    double c = 0, vf, t63 = 0, r63 = 0, rel = 0, top, lo, hi, rlo, rhi, worst;
    uint32_t i, j, k;
    const double dt = 1 / MS_FS / 16;
    const ms_dr_t d4 = ms_d1555_r(ESP_RD4);       /* (D4 and R48 + C1's companion, for ms_d1555t) */
    /* a 10 V step from rest: C1 to 63 % of where it settles (9.061 V), against the circuit (to a sample: 1 % of the
     * time); then let go: R3 C1, 22 ms */
    for (i = 0; i < (uint32_t)(MS_FS * 0.1); i++) {
        v = ms20_esp_env(st, 10.f, &d4);
        for (j = 0; j < 16u; j++) c = env_ref(c, 10, dt);
        if (!t63 && v > 0.632 * 9.061) t63 = (i + 1) / MS_FS;
        if (!r63 && c > 0.632 * 9.061) r63 = (i + 1) / MS_FS;
    }
    vf = v;
    for (i = 0; i < (uint32_t)(MS_FS * 0.1); i++) {
        v = ms20_esp_env(st, 0.f, &d4);
        if (!rel && v < vf * exp(-1)) rel = (i + 1) / MS_FS;
    }
    CHECK(fabs(vf / c - 1) < 0.001 && fabs(t63 / r63 - 1) < 0.03 && fabs(rel / 22e-3 - 1) < 0.005,
          "envelope follower, a 10 V step: C1 settles at %.3f V (%.3f by the circuit), 63 %% in %.3f ms (%.3f); let go: 1 / e in %.2f ms (R3 C1 22 ms)",
          vf, c, t63 * 1e3, r63 * 1e3, rel * 1e3);
    /* a low tone (50 Hz, 10 V): C1 tops up at each peak and sags through R3 between: the ripple */
    st[0] = st[1] = 0; c = 0; lo = rlo = 99; hi = rhi = 0;
    for (i = 0; i < (uint32_t)(MS_FS * 0.5); i++) {
        double t = i / MS_FS;
        v = ms20_esp_env(st, (float)(10 * sin(2 * M_PI * 50 * t)), &d4);
        for (j = 0; j < 16u; j++) c = env_ref(c, 10 * sin(2 * M_PI * 50 * (t + (j + 1) * dt - 1 / MS_FS)), dt);
        if (t >= 0.4) { if (v < lo) lo = v; if (v > hi) hi = v; if (c < rlo) rlo = c; if (c > rhi) rhi = c; }
    }
    CHECK(fabs(hi / rhi - 1) < 0.002 && fabs((hi - lo) / (rhi - rlo) - 1) < 0.02,
          "envelope follower, 50 Hz at 10 V: %.3f V, %.3f V ripple (%.3f, %.3f by the circuit)", hi, hi - lo, rhi, rhi - rlo);
    /* ENV OUT's top: IC7 at its rail held, C1 at (13.5 - D4) x 22 / 23; IC1a twice that stops at 13.5 V: 6.75 V */
    st[0] = st[1] = 0;
    for (i = 0; i < (uint32_t)(MS_FS * 0.5); i++) v = ms20_esp_env(st, 13.5f, &d4);
    top = 2 * v > 13.5 ? 6.75 : v;
    CHECK(fabs(v - 12.40) < 0.01 && top == 6.75, "IC7 held at 13.5 V: C1 %.2f V, ENV OUT %.2f V (the specification's 5 V is not the circuit's top)", v, top);
    /* the F-V low-pass against the circuit, LOW CUT 0, 5, 10, half to twice its corner (the bilinear transform,
     * warped), and IC3 at its rail: 15 V in, 13.5 V out; then 0 V in, back down as the circuit comes */
    worst = 0;
    for (k = 0; k < 3u; k++) {
        float kk = k * 0.5f;
        ms20_espf_t f;
        double r1, r2, w0, cw;
        ms20_esp_filters(&f, kk, 0.f);
        r1 = 10e3 + 100e3 * ms_taper(1.f - kk) + eg_ron(15.f);
        r2 = 10e3 + 100e3 * ms_taper(1.f - kk);
        w0 = 1 / (0.056e-6 * sqrt(r1 * r2));
        cw = w0 / tan(w0 / 2 / MS_FS);
        for (j = 0; j < 3u; j++) {
            double hz = w0 / (2 * M_PI) * (j == 0 ? 0.5 : j == 1 ? 1 : 2), wa = cw * tan(M_PI * hz / MS_FS), re = 0, im = 0, want;
            float sf[2] = {0, 0};
            uint32_t ns = (uint32_t)(MS_FS * 0.3), nm = (uint32_t)(floor(hz * 0.5) * MS_FS / hz + 0.5);
            for (i = 0; i < ns + nm; i++) {
                double ph = 2 * M_PI * hz * i / MS_FS, y = ms20_esp_fv(sf, (float)sin(ph), &f);
                if (i >= ns) { re += y * sin(ph); im += y * cos(ph); }
            }
            want = 1 / sqrt((1 + wa * wa * r1 * r1 * 0.056e-6 * 0.056e-6) * (1 + wa * wa * r2 * r2 * 0.056e-6 * 0.056e-6));
            if (fabs(dB(2 * sqrt(re * re + im * im) / nm / want)) > worst) worst = fabs(dB(2 * sqrt(re * re + im * im) / nm / want));
        }
    }
    {
        ms20_espf_t f;
        float sf[2] = {0, 0}, o = 0;
        double c11 = 0, c6 = 0, r1, r2, tm = 0, rm = 0;
        ms20_esp_filters(&f, 0.5f, 0.f);
        r1 = 10e3 + 100e3 * ms_taper(0.5f) + eg_ron(15.f);
        r2 = 10e3 + 100e3 * ms_taper(0.5f);
        for (i = 0; i < (uint32_t)(MS_FS * 0.2); i++) {
            o = ms20_esp_fv(sf, 15.f, &f);
            for (j = 0; j < 16u; j++) fv_ref(&c11, &c6, 15, r1, r2, dt);
        }
        top = o;
        for (i = 0; i < (uint32_t)(MS_FS * 0.05); i++) {
            o = ms20_esp_fv(sf, 0.f, &f);
            for (j = 0; j < 16u; j++) fv_ref(&c11, &c6, 0, r1, r2, dt);
            if (!tm && o < 6.75f) tm = (i + 1) / MS_FS;
            if (!rm && c6 < 6.75) rm = (i + 1) / MS_FS;
        }
        CHECK(worst < 0.001 && top == 13.5f && fabs(tm / rm - 1) < 0.02,
              "F-V low-pass: within %.4f dB of the circuit (warped); held at 15 V in, IC3 at %.2f V; let go, half way down in %.2f ms (%.2f by the circuit)",
              worst, top, tm * 1e3, rm * 1e3);
    }
}

/* The player a frame at a time (ms20_run): a key, the gate, the switch, the wheel played at frame f move the circuit from
 * sample 2 f, whatever the calls the render is split into; and a knob moved inside a call glides from its frame */
static uint32_t ev_fr[8192];
static float ev_o[2][8192];
static void ev_run(const ms20_patch_t *p, const uint32_t *fr, uint32_t n, const uint32_t *sz, uint32_t nsz, float *out)
{
    uint32_t i = 0, k = 0, m;
    ms20_init(&syn);
    while (i < n) {
        m = sz[k++ % nsz];
        if (m > n - i) m = n - i;
        ms20_run(&syn, p, ev_fr + i, out + i, m);
        i += m;
    }
    (void)fr;
}
static void test_events(void)
{
    static const uint32_t S32[] = {32}, S1[] = {1}, SMIX[] = {7, 13, 1, 64, 32, 5, 256, 3};
    ms20_patch_t p = init_patch();
    uint32_t i, f, n = 8192, bad = 0, same;
    double e, w, x;
    /* the keys, the gate and the switch at frames that fall anywhere in a call, heard straight from the circuit that
     * takes them, no filter between (the filters' exponentials are worked out afresh at a call's start: a split moves
     * their last bits): KBD TRIG OUT into LINE OUT (the keyboard's trigger, then the coupling capacitor); then the
     * switch into EG1 TRIG IN, EG1 OUT into LINE OUT */
    for (i = 0; i < n; i++) {                   /* (a key down at 777 for 1500 frames, legato to another at 1901, a
                                                   higher one at 2500; the switch at 3333 .. 4000 and 5001 .. 5003) */
        uint32_t g = (i >= 777u && i < 2277u) || (i >= 2500u && i < 6100u), nt = i < 1901u ? 60u : i < 2500u ? 64u : 72u;
        ev_fr[i] = ms20_frame((int32_t)nt * 256, g, 0, (i >= 3333u && i < 4000u) || (i >= 5001u && i < 5003u));
    }
    for (f = 0; f < 2u; f++) {
        p = init_patch();
        if (!f) cable(&p, 0, SRC_KBD_TRIG, DST_LINE_OUT);
        else { cable(&p, 0, SRC_EG1, DST_LINE_OUT); cable(&p, 1, SRC_BUTTON, DST_EG1_TRIG); p.p[P_E1_ATK] = K(0.5); p.p[P_E1_REL] = K(1); }
        ev_run(&p, ev_fr, n, S32, 1, ev_o[0]);
        for (i = 0, x = 0; i < n; i++) x = fmax(x, fabs(ev_o[0][i]));
        bad += x < 0.1;                         /* (something to hear) */
        ev_run(&p, ev_fr, n, S1, 1, ev_o[1]);
        for (i = 0; i < n; i++) bad += ev_o[0][i] != ev_o[1][i];
        ev_run(&p, ev_fr, n, SMIX, 8, ev_o[1]);
        for (i = 0; i < n; i++) bad += ev_o[0][i] != ev_o[1][i];
    }
    CHECK(!bad, "the keys and the gate (KBD TRIG OUT), the switch (EG1 OUT): calls of 32, of 1, of 7, 13, 1, 64, 32, 5, "
          "256, 3 frames: the same sound bit for bit (%u samples differ)", bad);
    p = init_patch();
    cable(&p, 0, SRC_KBD_TRIG, DST_LINE_OUT);
    /* where it starts: IC13 (KT_VSAT at rest) moves at the gate's frame, not a sample earlier, in any call */
    for (f = 1; f < 70u; f += 3u) {
        float before, at;
        for (i = 0; i < 128u; i++) ev_fr[i] = ms20_frame(60 * 256, i >= f, 0, 0);
        ms20_init(&syn);
        ms20_run(&syn, &p, ev_fr, ev_o[0], f);  /* (up to the frame before) */
        before = syn.kt13;
        ms20_run(&syn, &p, ev_fr + f, ev_o[0], 1);
        at = syn.kt13;
        bad += before != KT_VSAT || at == KT_VSAT;
        ms20_init(&syn);                        /* the same in one call that holds the frame anywhere: as the split one */
        ms20_run(&syn, &p, ev_fr, ev_o[1], 128);
        ms20_init(&syn);
        ms20_run(&syn, &p, ev_fr, ev_o[0], f);
        ms20_run(&syn, &p, ev_fr + f, ev_o[0] + f, 128 - f);
        for (i = 0; i < 128u; i++) bad += ev_o[0][i] != ev_o[1][i];
    }
    CHECK(!bad, "a gate at frame f (1 .. 67): IC13 at rest to the frame before, moving from its first sample; one call "
          "of 128 frames the same as two split at f, bit for bit");
    /* the wheel: its voltage (slewed, 15 ms) starts at its frame */
    for (i = 0; i < 64u; i++) ev_fr[i] = ms20_frame(60 * 256, 0, i >= 21u ? 100 : 0, 0);
    ms20_init(&syn);
    ms20_run(&syn, &p, ev_fr, ev_o[0], 21);
    x = syn.wheel;
    ms20_run(&syn, &p, ev_fr + 21, ev_o[0], 1);
    CHECK(x == 0. && syn.wheel > 0.f, "the wheel moved at frame 21: its voltage at 0 V to frame 20, moving at 21 (%g V)", syn.wheel);
    /* a knob moved at frame f of a call (ms20_knob_at): at the call's end where 32 frames of the glide (a frame keeps
     * (1 - 32 / 900)^(1/32) of its way: a call of 32, 32 / 900 of the way, as ever) put it, f of them to the old place and
     * the rest to the new */
    p = init_patch();
    for (i = 0; i < 64u; i++) ev_fr[i] = ms20_frame(60 * 256, 0, 0, 0);
    same = 1;
    for (f = 0; f < 32u; f += 5u) {
        ms20_init(&syn);
        p.p[P_LP_CUT] = 30; p.f[P_LP_CUT] = 0;
        ms20_run(&syn, &p, ev_fr, ev_o[0], 32);
        x = syn.sm[P_LP_CUT];
        p.p[P_LP_CUT] = 100;
        ms20_knob_at(&syn, P_LP_CUT, 30u * MS_FINE, 100u * MS_FINE, f, 32);
        ms20_run(&syn, &p, ev_fr, ev_o[0], 32);
        for (w = x, i = 0; i < 32u; i++) w += ((i < f ? 30. : 100.) / 127. - w) * (1. - pow(1. - 32. / 900., 1. / 32.));
        e = fabs(syn.sm[P_LP_CUT] - w);
        same &= e < 2e-7;
        if (e >= 2e-7) printf("  knob moved at frame %u: %.9f, the glide frame by frame %.9f\n", f, syn.sm[P_LP_CUT], w);
    }
    CHECK(same, "a knob moved at frame 0, 5 .. 30 of a 32-frame call: where its glide, frame by frame, puts it (to 2e-7)");
}

static void test_sync(void)
{
    ms20_patch_t p;
    uint32_t fr[32], i, f, pulses, pulse_len, cur_len;
    float out[32];
    for (i = 0; i < 32u; i++) fr[i] = ms20_frame(60 * 256, 0, 0, 0);

    /* 1. Default: sync_on == 0, sync_mask == 0 */
    p = init_patch();
    ms20_init(&syn);
    ms20_run(&syn, &p, fr, out, 32u);
    CHECK(syn.sync_on == 0 && syn.sync_mask == 0u, "sync off by default");

    /* 2. DST_SYNC_OUT patched from MG OUT SQUARE, SYNC OUT on: 110-frame (2.5 ms) pulse per cycle */
    p.cable[0][0] = MS_JACK_OUT(SRC_MG_RECT);
    p.cable[0][1] = MS_JACK_IN(DST_SYNC_OUT);
    p.p[P_MG_RATE] = 90; /* ~8 Hz */
    ms20_init(&syn);
    ms20_run(&syn, &p, fr, out, 32u);
    CHECK(syn.sync_on == 0, "a cable in SYNC OUT * with SYNC OUT off: the left channel stays the sound");
    ms20_init(&syn);
    syn.sync_en = 1;
    pulses = 0; pulse_len = 0; cur_len = 0;
    for (i = 0; i < 44100u / 32u; i++) {
        ms20_run(&syn, &p, fr, out, 32u);
        for (f = 0; f < 32u; f++) {
            if (syn.sync_mask >> f & 1u) cur_len++;
            else if (cur_len) { pulses++; pulse_len = cur_len; cur_len = 0; }
        }
    }
    CHECK(syn.sync_on == 1 && pulses >= 4u && pulses <= 15u && pulse_len == 110u,
          "MG OUT SQUARE -> SYNC OUT *: %u pulses in 1s, %u frames wide (want 110)", pulses, pulse_len);

    /* 3. DST_SYNC_OUT with KBD TRIG OUT and SWITCH */
    p = init_patch();
    p.cable[0][0] = MS_JACK_OUT(SRC_KBD_TRIG);
    p.cable[0][1] = MS_JACK_IN(DST_SYNC_OUT);
    ms20_init(&syn);
    syn.sync_en = 1;
    for (i = 0; i < 32u; i++) fr[i] = ms20_frame(60 * 256, 1, 0, 0);
    pulse_len = 0;
    for (i = 0; i < 30u; i++) {
        ms20_run(&syn, &p, fr, out, 32u);
        for (f = 0; f < 32u; f++) if (syn.sync_mask >> f & 1u) pulse_len++;
    }
    CHECK(pulse_len == 110u, "KBD TRIG OUT -> SYNC OUT *: key press fires 110-frame pulse (got %u)", pulse_len);

    p.cable[0][0] = MS_JACK_OUT(SRC_BUTTON);
    p.cable[0][1] = MS_JACK_IN(DST_SYNC_OUT);
    ms20_init(&syn);
    syn.sync_en = 1;
    for (i = 0; i < 32u; i++) fr[i] = ms20_frame(60 * 256, 0, 0, 0);
    ms20_run(&syn, &p, fr, out, 32u);
    for (i = 0; i < 32u; i++) fr[i] = ms20_frame(60 * 256, 0, 0, 1);
    pulse_len = 0;
    for (i = 0; i < 10u; i++) {
        ms20_run(&syn, &p, fr, out, 32u);
        for (f = 0; f < 32u; f++) if (syn.sync_mask >> f & 1u) pulse_len++;
    }
    CHECK(pulse_len == 110u, "SWITCH -> SYNC OUT *: button press fires 110-frame pulse (got %u)", pulse_len);

    /* 4. SRC_MIDI_CLK: +5 V idle, 0 V for 2.5 ms (220 samples) when triggered, triggers DST_SYNC_OUT */
    p = init_patch();
    p.cable[0][0] = MS_JACK_OUT(SRC_MIDI_CLK);
    p.cable[0][1] = MS_JACK_IN(DST_SYNC_OUT);
    ms20_init(&syn);
    syn.sync_en = 1;
    for (i = 0; i < 32u; i++) fr[i] = ms20_frame(60 * 256, 0, 0, 0);
    ms20_run(&syn, &p, fr, out, 32u);
    CHECK(fabs(syn.sv[SRC_MIDI_CLK] - 5.0f) < 1e-4 && syn.sync_mask == 0u, "SRC_MIDI_CLK idle at +5 V");
    syn.midi_clk_rem = 220u;
    pulse_len = 0;
    for (i = 0; i < 10u; i++) {
        ms20_run(&syn, &p, fr, out, 32u);
        if (i == 0u) CHECK(syn.sv[SRC_MIDI_CLK] == 0.f, "SRC_MIDI_CLK pulls to 0 V when triggered");
        for (f = 0; f < 32u; f++) if (syn.sync_mask >> f & 1u) pulse_len++;
    }
    CHECK(pulse_len == 110u && fabs(syn.sv[SRC_MIDI_CLK] - 5.0f) < 1e-4,
          "SRC_MIDI_CLK -> SYNC OUT *: 110-frame pulse then back to +5 V (got %u)", pulse_len);

    /* 5. MG MIDI clock sync: 120 BPM (2.0 Hz beat), 1/8 note (div_idx = 8 -> 4.0 Hz), asymmetric wave preserves duty cycle */
    p = init_patch();
    p.p[P_MG_RATE] = 80; /* (80 * 13) >> 7 = 8 -> 1/8 (2.0x beat = 4.0 Hz) */
    p.p[P_MG_WAVE] = 96; /* asymmetric (~75% rise) */
    ms20_init(&syn);
    syn.mg_midi_en = 1;
    syn.mg_midi_hz = 2.0f;
    {
        uint32_t up_frames = 0, dn_frames = 0, edges = 0;
        uint8_t prev_up = syn.mg_up;
        for (i = 0; i < (2u * 44100u) / 32u; i++) {
            ms20_run(&syn, &p, fr, out, 32u);
            if (syn.mg_up) up_frames += 32u; else dn_frames += 32u;
            if (syn.mg_up && !prev_up) edges++;
            prev_up = syn.mg_up;
        }
        double ratio = (double)up_frames / (double)(up_frames + dn_frames);
        CHECK(edges >= 7u && edges <= 9u && ratio > 0.65 && ratio < 0.85,
              "MG MIDI sync 120 BPM 1/8: %u cycles in 2s (want 8), rise ratio %.2f", edges, ratio);
    }
}

int main(void)
{
    test_pitch();
    test_power_on();
    test_hz_per_volt();
    test_levels();
    test_filters();
    test_envelopes();
    test_vca();
    test_triggers();
    test_kbd_trigger();
    test_trig_inputs();
    test_panel();
    test_wiring();
    test_line_out();
    test_fine();
    test_noise();
    test_fuzz();
    test_esp();
    test_esp_env_fv();
    test_events();
    test_sync();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
