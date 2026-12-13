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

static void test_envelopes(void)
{
    ms20_patch_t p = init_patch();
    uint32_t i;
    double t;
    /* EG1's jacks: OUT 0 V at rest and +5 V at the top, REV OUT +5 V and 0 V; EG2's REV OUT 0 V and -5 V with SUSTAIN at 0 */
    p.p[P_E1_ATK] = K(3); p.p[P_E1_REL] = K(3);
    fresh(); tap_src = SRC_EG1;
    run(&p, 0.1); CHECK(fabs(tap[N(0.09)]) < 0.01, "EG1 OUT at rest: %.2f V", tap[N(0.09)]);
    ctl.gate = 1; run(&p, 3.0); CHECK(fabs(tap[N(2.9)] - 5.0) < 0.05, "EG1 OUT, key held: %.2f V", tap[N(2.9)]);
    for (i = 0; i < N(3.0) && tap[i] < 5.0 * (1 - exp(-1.0)); i++) ;
    t = i / MS_OUT_FS;                               /* ATTACK at 3: 2 M x taper x 3.3 uF */
    CHECK(fabs(t / (ms_taper(K(3) / 127.f) * 6.6 + 400 * 3.3e-6) - 1) < 0.05, "EG1 ATTACK at 3: %.3f s to 63 %%", t);
    fresh(); tap_src = SRC_EG1_REV;
    run(&p, 0.1); CHECK(fabs(tap[N(0.09)] - 5.0) < 0.01, "EG1 REV OUT at rest: %.2f V", tap[N(0.09)]);
    /* DELAY: nothing for 0.69 x 2 M x taper x 6.8 uF, then the attack */
    p.p[P_E1_DELAY] = K(4); p.p[P_E1_ATK] = 0; fresh(); tap_src = SRC_EG1; ctl.gate = 1; run(&p, 3.0);
    for (i = 0; i < N(3.0) && tap[i] < 2.5; i++) ;
    t = ms_taper(K(4) / 127.f) * 2e6 * 6.8e-6 * 0.6931;
    CHECK(fabs(i / MS_OUT_FS / t - 1) < 0.03, "EG1 DELAY at 4: %.3f s (%.3f)", i / MS_OUT_FS, t);

    p = init_patch(); p.p[P_E2_ATK] = K(4); p.p[P_E2_DEC] = K(4); p.p[P_E2_SUS] = 0; p.p[P_E2_REL] = K(3);
    fresh(); tap_src = SRC_EG2_REV; ctl.gate = 1; run(&p, 6.0);
    for (i = 1, t = 0; i < N(6.0); i++) if (tap[i] < t) t = tap[i];
    CHECK(fabs(t + 5.07) < 0.03, "EG2 REV OUT goes down to %.2f V", t);
    for (i = 0; i < N(6.0) && tap[i] > -5.0; i++) ;   /* the attack is an RC toward 8.87 V, cut off at 5.07: 0.83 RC to 5 V */
    t = (ms_taper(K(4) / 127.f) * 2e6 + 678) * 6.8e-6 * log(8.87 / (8.87 - 5.0));
    CHECK(fabs(i / MS_OUT_FS / t - 1) < 0.03, "EG2 ATTACK at 4: %.3f s (%.3f)", i / MS_OUT_FS, t);
    /* SUSTAIN is what the filters' EG2 is measured from: REV OUT sits at +SUSTAIN at rest, at 0 V while a key is held */
    p.p[P_E2_ATK] = 0; p.p[P_E2_DEC] = K(1); p.p[P_E2_SUS] = 127;
    fresh(); tap_src = SRC_EG2_REV;
    run(&p, 0.1); CHECK(fabs(tap[N(0.09)] - 4.96) < 0.02, "EG2 REV OUT at rest, SUSTAIN 10: %+.2f V", tap[N(0.09)]);
    ctl.gate = 1; run(&p, 2.0); CHECK(fabs(tap[N(1.9)]) < 0.03, "EG2 REV OUT, key held, SUSTAIN 10: %+.2f V", tap[N(1.9)]);
    /* ... so with EG2 / EXT up and SUSTAIN up the low-pass is shut before the note and open during it */
    p = init_patch(); p.p[P_MIX1] = 0; p.p[P_LP_PEAK] = 127; p.p[P_LP_CUT] = K(6); p.p[P_LP_EG] = K(8); p.p[P_E2_REL] = K(5);
    fresh(); cable(&p, 0, SRC_WHEEL, DST_GAIN); ctl.wheel = 127;        /* (the VCA held open, to hear the filter sing) */
    run(&p, 2.0);
    {
        double f0 = pitch(buf + N(1.0), N(1.0)), f1;
        ctl.gate = 1; run(&p, 2.0); f1 = pitch(buf + N(1.0), N(1.0));
        CHECK(fabs(log2(f1 / f0) - 4.96 * MS20_CUT_OCTV * ms_amount(K(8) / 127.f, 1.081f)) < 0.15, "EG2 - SUSTAIN on the cutoff: %.0f Hz at rest, %.0f Hz held", f0, f1);
    }
    /* HOLD keeps EG2 (not EG1) on after the key: 0.69 x 2 M x taper x 10 uF */
    p = init_patch(); p.p[P_E2_HOLD] = K(3); p.p[P_E2_REL] = 0;
    fresh(); tap_src = SRC_EG2_REV; ctl.gate = 1; run(&p, 0.2); ctl.gate = 0; run(&p, 3.0);
    for (i = 0; i < N(3.0) && fabs(tap[i]) < 1.0; i++) ;               /* (REV OUT: 0 V while held, +4.96 V after) */
    t = ms_taper(K(3) / 127.f) * 2e6 * 10e-6 * 0.6931;
    CHECK(fabs(i / MS_OUT_FS / t - 1) < 0.03, "HOLD at 3: %.3f s (%.3f)", i / MS_OUT_FS, t);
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

static void test_panel(void)
{
    ms20_patch_t p = init_patch();
    uint32_t i, moved = 0, held = 0;
    double a, b;
    /* the MG: 0.1 Hz .. 20 Hz, +-2.7 V; the rectangle +5 V while the triangle falls */
    p.p[P_MG_RATE] = 127; fresh(); tap_src = SRC_MG_TRI; run(&p, 2.0);
    CHECK(fabs(pitch(tap, N(2.0)) / 20.2 - 1) < 0.04 && fabs(peak(tap, N(2.0)) - 2.7) < 0.02, "MG at 10: %.2f Hz, %.2f V", pitch(tap, N(2.0)), peak(tap, N(2.0)));
    p.p[P_MG_RATE] = 0; fresh(); tap_src = SRC_MG_TRI; render(&p, N(11.8));
    CHECK(fabs(pitch(tap, N(11.8)) / 0.096 - 1) < 0.08, "MG at 0: %.3f Hz", pitch(tap, N(11.8)));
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
        double k = syn.nz_gp / (1 - syn.nz_gp), fe = atan(k) * MS_FS / M_PI;   /* the engine's, unwarped */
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
    test_panel();
    test_wiring();
    test_line_out();
    test_fine();
    test_noise();
    test_fuzz();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
