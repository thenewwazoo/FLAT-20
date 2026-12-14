/* SPDX-License-Identifier: GPL-3.0-only */
/* Korg MS-20 synth engine (1978 Rev 1 board set: KLM-127 with dual KORG35 filters, KLM-128, KLM-129).
 * Modeled from Korg's service manual schematics; see docs/MS20-CIRCUIT.md for part numbers and sources.
 *
 * Key architectural notes:
 *   - Pitch is Hz/V: 1 V at lowest C, 8 V at highest. VCO current is linear with CV via the SCALE resistors.
 *     Only modulation (FM knobs, MASTER TUNE, VCO 2 PITCH) is exponential (18 mV/oct).
 *   - Triggers are switch triggers (S-trig): +5 V idle, 0 V active (threshold 2.594 V: MS_VTRIG).
 *   - Dual KORG35 filters: Sallen-Key pair (3300 pF / 1000 pF) with transistor-resistors into a 58x amp
 *     with antiparallel feedback diodes. Diodes sit in the forward signal path, clipping both signal and
 *     resonance. High-pass injects at the 1000 pF ground end (6 dB/oct). Input signal voltage modulates
 *     transistor conductance, producing asymmetric resonance.
 *   - VCA is a single series transistor into an I-to-V amp with an 8.8 kHz roll-off. Closed below ~0.5 V EG2;
 *     INITIAL GAIN is diode-ORed with EG2 (D22 into the node EG2 feeds: the larger wins, not the sum).
 *   - EG1 normalled to VCOs is -5..0 V (OUT jack is 0..+5 V) and opens the optocoupler modulation VCA.
 *     EG2 peaks at 5.42 V (Q21) and opens 7.17 ms after its trigger (the C43 edge pulse that lets it retrigger
 *     through HOLD); EG1 at once. DELAY and HOLD are the Schmitt triggers on C39 / C42 as drawn (EG_R155, EG_C40).
 *     "Sample & Hold" is a track-and-hold (tracks while clock is high, holds while low).
 *
 * Runs internally at 88.2 kHz (2x oversampled) and decimates to 44.1 kHz via half-band FIR.
 * Plain C, single-precision float, no libm, no allocation. Shared between the FM-1 audio ISR and host tests
 * (tests/ms20_test.c). Float is used only here, never in the main loop. No Korg code. */
#ifndef MS20_H
#define MS20_H
#include <stdint.h>

#define MS_OUT_FS 44100.0f                          /* what ms20_render gives */
#define MS_FS 88200.0f                              /* what the voice runs at */
#define MS_NCABLE 8u
#define MS_VFS 2.5f                                 /* the volts at SIGNAL OUT that are +-1 in ms20_render's output */

/* ---- the patch: every value 0..127 (a knob's 0 .. 10; a four-way switch's position in the upper two bits), and for a
 * knob, f: sixteenths of a step past it (a pot turns smoothly; SEL held, flat20.c). A knob is p + f / 16, 0 .. 127 */
enum {
    P_V1WAVE, P_V1PW, P_V1SCALE, P_PORTA,           /* VCO 1: TRI SAW PULSE NOISE; pulse width; 32' 16' 8' 4'; portamento */
    P_V2WAVE, P_V2PITCH, P_V2SCALE, P_TUNE,         /* VCO 2: SAW SQR PULSE RING; pitch; 16' 8' 4' 2'; master tune */
    P_MIX1, P_MIX2, P_FM_MG, P_FM_EG,               /* the VCO mixer; frequency modulation by MG / T.EXT and EG1 / EXT */
    P_HP_CUT, P_HP_PEAK, P_HP_MG, P_HP_EG,          /* high-pass: cutoff, peak, cutoff modulation by MG / T.EXT and EG2 / EXT */
    P_LP_CUT, P_LP_PEAK, P_LP_MG, P_LP_EG,          /* low-pass: the same */
    P_MG_WAVE, P_MG_RATE, P_E1_DELAY, P_E1_ATK,     /* modulation generator; EG1 */
    P_E1_REL, P_E2_HOLD, P_E2_ATK, P_E2_DEC,
    P_E2_SUS, P_E2_REL, P_VOLUME, P_ESP_CV,         /* P_ESP_CV: the external signal processor's CV ADJUST */
    P_ESP_LEVEL, P_ESP_LOW, P_ESP_HIGH, P_ESP_THR,  /* its SIGNAL LEVEL, LOW CUT, HIGH CUT, THRESHOLD */
    MS_NPARAM
};

/* Patch panel outputs (in MS-20 volts). VCO 1 and VCO 2 don't exist on real hardware and are placed last. */
enum {
    SRC_NONE, SRC_KBD_CV, SRC_KBD_TRIG, SRC_MG_TRI, SRC_MG_RECT, SRC_EG1, SRC_EG1_REV, SRC_EG2_REV, SRC_SH, SRC_MVCA,
    SRC_WHITE, SRC_PINK, SRC_WHEEL, SRC_BUTTON, SRC_SIGNAL, SRC_PHONES, SRC_ESP_AMP, SRC_ESP_BPF, SRC_ESP_FV,
    SRC_ESP_ENV, SRC_ESP_TRIG, SRC_VCO1, SRC_VCO2, MS_NSRC
};
/* Patch panel inputs. Plugging into an input breaks its internal normal regardless of the other end. LINE OUT is the
 * FM-1's (placed last): the lead from the synth to the mixer, which is what the FM-1 plays (USB and its jack). Normalled
 * to SIGNAL OUT, as an MS-20 is wired up; a plug in it takes whatever it carries to the mixer instead (ESP OUT, say). */
enum {
    DST_NONE, DST_TOTAL, DST_FREQ, DST_VCO_CV, DST_VCO2_CV, DST_EXT_IN, DST_HP_CUT, DST_LP_CUT, DST_GAIN, DST_TRIG,
    DST_EG1_TRIG, DST_SH_IN, DST_SH_CLOCK, DST_MVCA_IN, DST_MVCA_CTL, DST_ESP_IN, DST_LINE_OUT, MS_NDST
};

/* Unified jack numbering (cables can connect any two jacks): 0 = unconnected, 1..NSRC-1 = outputs, then inputs. */
#define MS_JACK_OUT(s) ((uint8_t)(s))
#define MS_JACK_IN(d) ((uint8_t)(MS_NSRC - 1 + (d)))
#define MS_NJACK (MS_NSRC + MS_NDST - 1)

typedef struct {
    uint8_t p[MS_NPARAM];
    uint8_t cable[MS_NCABLE][2];                    /* jack pairs (MS_JACK_*); {0,0} = empty, one 0 = dummy plug */
    char name[12];
    uint8_t f[MS_NPARAM];                           /* 0 .. MS_FINE - 1; 0 at 127 and on a switch (last: the 64 bytes
                                                       before it are the patch as it was before f) */
} ms20_patch_t;                                     /* 100 bytes */
#define MS_FINE 16u
#define MS_KNOB_MAX (127u * MS_FINE)
/* a knob in sixteenths of a step, 0 .. MS_KNOB_MAX; and the other way, clamped */
static inline uint32_t ms20_knob(const ms20_patch_t *pt, uint32_t i)
{
    uint32_t v = (uint32_t)pt->p[i] * MS_FINE + (pt->f[i] & (MS_FINE - 1u));
    return v > MS_KNOB_MAX ? MS_KNOB_MAX : v;
}
static inline void ms20_set_knob(ms20_patch_t *pt, uint32_t i, int32_t v)
{
    v = v < 0 ? 0 : v > (int32_t)MS_KNOB_MAX ? (int32_t)MS_KNOB_MAX : v;
    pt->p[i] = (uint8_t)((uint32_t)v / MS_FINE);
    pt->f[i] = (uint8_t)((uint32_t)v % MS_FINE);
}

typedef struct {                                    /* what the player does (the main loop writes, the engine reads) */
    volatile int32_t note;                          /* MIDI note * 256 (with the bend); 48 = the keyboard's lowest C, 1 V */
    volatile uint32_t gate;                         /* a key is down */
    volatile int32_t wheel;                         /* -127..127: -5 V .. +5 V */
    volatile uint32_t button;                       /* the momentary switch (closes to ground) */
} ms20_ctl_t;

typedef struct { float s1, s2, x, va, vb, e; } ms20_k35_t;   /* (ms20_k35; e: exp x, 1 at rest) */
typedef struct { float lg, lr, lql, lqs, le, lie, lig, lir, hr, hk, fk, fir1, fr2, fql, fqs; } ms20_espf_t;   /* ms20_esp_filters */

/* the jacks joined, as the render uses them: for each set with an input on it, its constant part and its outputs' shares
 * (ms20_nets) */
typedef struct {
    uint8_t plug[MS_NDST];                          /* a plug is in this input */
    uint8_t net[MS_NDST];                           /* which set it is in */
    uint8_t npl, pl[MS_NDST];                       /* the inputs with a plug in them (their jv, a sample) */
    uint8_t onet[MS_NSRC];                          /* which set an output is in (255: none) */
    uint8_t nnet, nout[MS_NCABLE * 2 + 1], out[MS_NCABLE * 2 + 1][MS_NCABLE * 2];
    float c[MS_NCABLE * 2 + 1], w[MS_NCABLE * 2 + 1][MS_NCABLE * 2];
} ms20_nets_t;
/* The three diode outputs (D11 KBD TRIG OUT, D14 MG OUT's rectangle, D1 ESP TRIG OUT; bits 1, 2, 4 of a state): a
 * diode turning changes its output's resistance, so the shares of the set it is in and of no other. ms20_nets_mk works
 * those sets out for every state of the diodes whose jacks are patched (mask; 2^3 at most) when the patch changes, and
 * a diode turning selects its state's (ms20_nets_sel), however often it turns. What the sets were made from (the
 * cables, the knobs and contacts that set a jack's resistance) is kept, to see whether they are still the patch's.
 * jnet, g, cr: each jack's set (255: none), its conductance (an output with its diode off; gd: on) and each set's
 * constant part before it is divided through, for the diodes' sets (row) to be summed again in the same order.
 * dvo, dj0, dsv: each diode's last solve (ms20_dout): its op-amp's volts and its set's volts without it (bit for bit),
 * and the jack's volts they gave; dok: which are good (none once the sets change) */
typedef struct {
    uint8_t ok, btn, mask, cur, nrow, dok;
    uint8_t cable[MS_NCABLE][2], kp[6], kf[6];
    uint32_t wheel;
    uint8_t dnet[3], dq[3], drow[3], row[3];
    uint8_t jnet[MS_NJACK];
    float g[MS_NJACK], gd[3], cr[MS_NCABLE * 2 + 1];
    float c[8][3], w[8][3][MS_NCABLE * 2], dw[8][3];
    uint32_t dvo[3], dj0[3];
    float dsv[3];
} ms20_nsw_t;

#define MS_SCOPE_N 1024u
enum { MS_SCOPE_MIX = MS_NSRC, MS_SCOPE_HP, MS_SCOPE_LP };
typedef struct {
    uint32_t ph1, ph2, rng;
    float cv, sv[MS_NSRC];                          /* the keyboard's voltage after PORTAMENTO; the outputs' volts, last sample */
    float jv[MS_NDST];                              /* each plugged input's volts: what its cable's jacks settle at, last sample */
    /* the envelope generators (EG_*): e1 EG1, 0 at rest .. 1 at the top (C38 from +10 V to 0 V); e2 EG2 (C40) in volts;
     * c39 DELAY's capacitor, y39 the node over R194 (VR27, D25, R167); c42 HOLD's capacitor, u42 D30's volts while
     * IC23 discharges it; c43 the trigger's edge capacitor (Q22's collector less D28's anode) */
    float e1, e2, c39, y39, c42, u42, c43;
    /* gate1 / gate2: each EG's input triggered (Q20 / Q22 off); e1g IC19's output (EG1's attack); e2g EG2's gate after
     * HOLD and the edge pulse (IC23 to IC22 pin 3), e2nb its complement's state (IC23's Schmitt: R188's end); e2l Q21's
     * latch (IC23 pin 10 low: the attack); e2_st EG2's stage for the screen (1 attack, 2 decay, 3 release, 0 at rest) */
    uint8_t e2_st, gate1, gate2, e1g, e2g, e2nb, e2l, mg_up, esp_gate, esp_pos, esp_pk, ok, lamp;   /* esp_pk: PEAK (TR5) on */
    float mg, sh, pk, wheel, mvca;
    float kt13, kt17, kt18;                         /* the keyboard's trigger (KLM-127): IC13's output, C17, IC18's output (volts) */
    float nz_g, nz_gp, nz_g8, nz_g6, nz_gk, nz_z[3]; /* the noise generator (ms20_noise_init): its level, its three poles' k / (1 + k), their states; the pink filter's */
    ms20_k35_t hp, lp;
    float hp_dc, lp_dc, vca_i, vca_c, vca_ib, vca_vbe, vca_w, d22_i, out_lp, out_dc, line_dc;   /* vca_i: the current into IC11 (C35's); vca_c: Q19's emitter (C35's charge); vca_ib, vca_vbe: its base's current and Vbe; vca_w: its Vce over the rest point; d22_i: D22's current (INITIAL GAIN); out_dc: C33's charge; line_dc: LINE OUT's coupling capacitor */
    float fm_x, fm_y, hp_t, lp_t;                   /* kept between samples: the FM's exponential, the filters' tan(pi f / fs) */
    float hp_f, lp_f, vca_vx, mvca_c, mvca_g, d22_a, d22_g;   /* ... and what they were worked out from: the cutoffs' octaves,
                                                       the VCA's base drive (vca_ib, vca_vbe), the modulation VCA's LED current
                                                       (mvca_g, the cell's gain for it), D22's volts and its set's conductance
                                                       (d22_i): the same input, the same answer, not worked out again */
    float sm[MS_NPARAM];                            /* the knobs, smoothed (0..1) */
    float esp_v1, esp_c, esp_e[3], esp_fv[2], esp_t, esp_b;  /* esp_e: C1's volts and current, D4's volts (ms20_esp_env); esp_fv: the F-V low-pass's capacitors (ms20_esp_fv);  esp_v1: the first amplifier's output; esp_t: the F-V pulse (samples left); esp_b: last sample's band-passed signal */
    float esp_lc[4], esp_hc[4], esp_ic1;            /* LOW CUT's capacitors, volts and current each; HIGH CUT's one-poles (ms20_esp_lc, _hc); IC1b's output (TRIG) */
    float blk_k[4], blk_v[2];                       /* the block's knobs some constants were last worked out for (MG FREQUENCY and
                                                       WAVE FORM: the MG's steps, blk_v; the ESP's LOW CUT and HIGH CUT: espf) */
    ms20_espf_t espf;
    float dec[64];                                  /* the decimator's history (two copies of 32) */
    uint32_t dec_i;
    ms20_nets_t nets;                               /* the jacks' sets as they are (ms20_nets_mk, _sel) */
    ms20_nsw_t nsw;
    /* the screen's scope: two signals, every scope_div-th sample at 88.2 kHz, in millivolts. scope_src[] (the main
     * loop sets them): 0 = off, a jack's output (SRC_*), or MS_SCOPE_MIX / _HP / _LP, the filters' inputs and outputs.
     * scope_trig (1 = VCO 1, 2 = VCO 2): where in the record that oscillator last began a cycle (scope_wrap[], the
     * newest at scope_wn - 1) and its phase step (scope_inc: a cycle is 2^32 / scope_inc samples), so the screen can
     * hold the picture still, as a scope's external trigger would */
    int16_t scope[2][MS_SCOPE_N];
    volatile uint32_t scope_w, scope_wn;
    uint32_t scope_wrap[8], scope_inc;
    uint16_t scope_div, scope_n;
    uint8_t scope_src[2], scope_trig;
} ms20_t;

/* ---- arithmetic without libm */
static inline float ms_clamp(float x, float a, float b) { return x < a ? a : x > b ? b : x; }

/* 2^x, relative error below 2e-7 (single precision, from -60 to 60), and rising. 2^f on 0 .. 1 is a polynomial of degree
 * 5 fitted for the least relative error there with 2^1 exact (so 2^x is continuous across the integers); it was the Taylor
 * series to degree 7: 7.5e-7 (0.0012 cents short of the octave as f -> 1), and two products and sums longer */
static inline float ms_exp2(float x)
{
    union { float f; uint32_t u; } s;
    int32_t i;
    float f;
    x = ms_clamp(x, -60.f, 60.f);
    i = (int32_t)x;
    if ((float)i > x)
        i--;
    f = x - (float)i;
    s.u = (uint32_t)(i + 127) << 23;
    return s.f * (1.f + f * (0.693151739f + f * (0.240159272f + f * (0.0558186755f + f * (0.00899099586f + f * 0.00187931827f)))));
}

static inline float ms_log2(float x)                /* x > 0: log2 x, absolute error below 2e-5 */
{
    union { float f; uint32_t u; } s;
    float e, t;
    s.f = x;
    e = (float)((int32_t)(s.u >> 23 & 255u) - 127);
    s.u = (s.u & 0x007fffffu) | 0x3f800000u;      /* the mantissa, 1 .. 2 */
    t = s.f - 1.f;
    return e + t * (1.44188f + t * (-0.7088652f + t * (0.4152456f + t * (-0.1935165f + t * 0.04526829f))));
}

static inline float ms_tan(float x)                 /* 0 <= x < 1.4: Pade (5, 4), error below 1e-4 */
{
    float x2 = x * x;
    return x * (945.f - 105.f * x2 + x2 * x2) / (945.f - 420.f * x2 + 15.f * x2 * x2);
}

/* ---- Potentiometer tapers
 * "B" pots are linear. "A" pots (times, modulation intensities, VCO levels, VOLUME) use a standard
 * 15% midpoint audio taper (giving 0.17 s EG2 decay at 1.6, matching MS-20 mini measurements). */
static inline float ms_taper(float v) { return (ms_exp2(v * 5.0048f) - 1.f) * (1.f / 31.11f); }
/* an RC's step a sample: the pot's `r_max` ohms at 10, `r_min` in series, a capacitor of `c` farads */
static inline float ms_rc(float v, float r_max, float r_min, float c) { return 1.f / (1.f + (ms_taper(v) * r_max + r_min) * c * MS_FS); }
/* an intensity pot (100 k, A) whose wiper feeds a summing resistor of 100 k * `load`: what reaches the sum, of what a
 * wire in the pot's place would give. The load bends the taper further. */
static inline float ms_amount(float v, float load) { float a = ms_taper(v); return a / (1.f + a * (1.f - a) / load); }
/* a level pot (100 k, A) fed from a source of `rs` (in units of 100 k), its wiper into the mixer's 100 k */
static inline float ms_level(float v, float rs) { float a = ms_taper(v), p = a / (a + 1.f); return p / (rs + 1.f - a + p); }
/* PEAK (VR19 / VR22, 10 k B, with 2.2 k from its top to its wiper) into R106 5.6 k + R107 220: the part of the
 * filter's output that reaches the bottom of the 3300 p capacitor. 1 / 26.5 at 10. */
static inline float ms20_peak(float v)
{
    float top = (1.f - v) * 10e3f, bot = v * 10e3f;
    top = top * 2.2e3f / (top + 2.2e3f);
    bot = bot * 5.82e3f / (bot + 5.82e3f);
    return bot / (top + bot + 1e-3f) * (220.f / 5820.f);
}

/* ---- the signal diodes. Every one in the MS-20 is a 1S1555 (the parts list, service manual p. 7: "1S-1555 x 33"; the
 * power supply's are 1S-1885). Toshiba's 1S1553-1S1555 data sheet, IF-VF at 25 C, read at 0.12 .. 3 mA: Is 3.1 nA,
 * n 1.74 (within 2 mV of the curve there). Most of them carry a few uA to a few hundred uA, under the curve's 0.1 mA:
 * the same law, taken on down (A: the sheet draws nothing lower). Used by D9 / D10, D20 / D21 (the KORG35s), D22, D14,
 * D1, D4 (the ESP), D11, D25, D28, D30, D27 / D31, D23 / D24, D2 / D3 (VCO 1's triangle) and the pitch-hold diode
 * before Q13. */
#define D1555_IS 3.11e-9f
#define D1555_NVT (1.739f * 0.02569f)               /* n VT at 25 C: 44.67 mV */
/* (a drop at a fixed current, nVT ln(1 + i / Is), is written out as a number where it is used: EG_VD28, KT_VD27 ..;
 * tests/ms20_test.c works each one out again from the curve) */

/* ---- the KORG35 filter.
 *
 *            R1            R2
 *   in o---/\/\/---+A----/\/\/---+B------[ buffer ]---[ amplifier: 1 + 270 k / 4.7 k, two diodes across the 270 k ]--+-- y
 *                  |             |                                                                                   |
 *                 === C1 3300 p === C2 1000 p                                                                        |
 *                  |             |                                                                                   |
 *                  F             o ground (low-pass)  /  the input (high-pass, `in` then grounded)                   |
 *                  +------------------------------------------- beta * y, by PEAK -----------------------------------+
 *
 * R1 and R2 are the chip's two transistors in reverse saturation: their resistance is set by the cutoff current, and
 * by the few millivolts of signal across them (g ~ exp(-v / VT)), which is why the KORG35 rings more on one half of
 * the wave than the other (Stinchcombe 2006, section 4).
 * Solved before the sample (trapezoidal, zero delay) for the diodes' voltage x = vd / nVT:
 *   vB = Rg (vd / Rf + 2 Is sinh x),   y = vB + vd,   and the network gives  (a - beta) vB - beta vd = c.
 * P1 = T / (2 R1 C1), P2 = T / (2 R2 C1); the self-oscillation is at tan(pi f / fs) = sqrt(P1 * 3.3 P2).
 * It is solved for vB's step from where C2's state puts it (s2, the low-pass; s2 + in, the high-pass), not for vB:
 * c holds s2 (1 + P1 + P2) / 3.3 P2, some 7 V at CUTOFF 0 against a step of nanovolts, and in floats that rounding
 * froze the filter (vB exactly on s2, so va on vB, every state fixed: a low-pass singing at 13 Hz stopped dead within
 * seconds, with either diode). The same equations, with the large terms taken out before they are formed. */
#ifndef MS20_K35_R
#define MS20_K35_R 1.5f                             /* R2 / R1. Not on the diagram (the chip's inside): docs/MS20-CIRCUIT.md */
#define MS20_K35_P 0.6742f                          /* sqrt(MS20_K35_R / 3.3): P1 = tan(pi f / fs) * this */
#endif
#ifndef MS20_K35_ASYM
#define MS20_K35_ASYM 1.0f                          /* how much of v / VT moves the transistors' conductance */
#endif
#ifndef MS20_K35_ITER
#define MS20_K35_ITER 2
#endif
#ifndef MS20_CUT_SPAN
#define MS20_CUT_SPAN 5.266f                        /* CUTOFF's octaves either side of 500 Hz (see the cutoffs, below) */
#endif
#define MS20_CUT_OCTV (MS20_CUT_SPAN * 0.31333f)    /* a volt through 100 k against CUTOFF's 15 V through 470 k */
/* The ESP's F-V pulse, in samples. C2 (12000 p) charges through R16 220 k and R23 22 k (from IC2 pin 14's pull-ups,
 * R27 + R32) until it reaches IC2 pin 9, which R17 2.2 M, R24 100 k and VR2 100 k B + R25 100 k (to IC2 pin 13, held low)
 * set: 0.19 ms with VR2 at 0, 0.31 ms at 100 k. VR2 is a factory trimmer, and the service manual's adjustment
 * procedure has no step for it. INFERRED: set so that at CV ADJUST 10 the converter gives the keyboard's own volts for
 * the same pitch at 8' (1 V for 130.81 Hz), the target the trimmer's range brackets (VR2 about 60 k). Two pulses a cycle,
 * 15 V each, through R36 / VR4 / R38 (11 k of 11.47 k): 2 * 15 * width * 11 / 11.47 = 1 / 130.81 V a hertz: 0.266 ms */
#define MS20_FV_W ((11.47f / 11.f) / (2.f * 15.f * 130.81f) * MS_FS)
/* the diodes across the 270 k (HP: D9 / D10; LP: D20 / D21) are 1S1555s: D1555_IS, D1555_NVT (Toshiba's curve). Small
 * signal they are 7.18 M across the 270 k (nVT / 2 Is): the amplifier's gain at rest is 1 + 260.2 k / 4.7 k, 56.4 */
#define K35_NVT D1555_NVT
#define K35_A (4.7e3f / 270e3f * D1555_NVT)         /* Rg / Rf * nVT:  4.7 k / 270 k, 7.777e-4 */
#define K35_B (D1555_IS * 4.7e3f)                   /* Is * Rg:        3.11 nA * 4.7 k, 1.4617e-5 */
#define K35_GAIN 58.447f                            /* 1 + 270 k / 4.7 k */

/* Newton on F(x) = al (vB(x) - s2p) - ga x - c, al = k / q2 + m: F and F' times q2 e (e = exp x, both positive) are
 * L (vB(x) e - s2p e) - q2 e (ga x + c) and L (A e + B (e^2 + 1)) - q2 ga e, L = k + m q2, sinh and cosh with no 1 / e
 * and al with no 1 / q2: a division an iteration, the same steps. e is carried with x from step to step and from sample
 * to sample: after a step d, e exp(-d), the exponential as a series while |d| <= 1/8 (within 6e-9; past that, or with x
 * at its stop, 2^(x log2 e) again). So that the products' roundings do not wander (each within a last bit), the second
 * step's is worked out afresh at the first sample of a block (fresh): over 64 samples it strays from exp x by 5e-7 on
 * the average, 7e-6 at the most (the torture patches, the demo pieces: ms_exp2's own error is 7.5e-7), which moves y
 * by a few of its last bits.
 * (Inline in both places: a call costs the FM-1 its registers saved and restored, and hp is then a constant) */
static inline __attribute__((always_inline)) float ms20_k35(ms20_k35_t *f, float in, float P1, float P2, float beta, int hp, int fresh)
{
    float z1 = (hp ? f->va : in + f->va) * (-0.5f * MS20_K35_ASYM / 0.02585f);
    float z2 = (f->va + f->vb) * (-0.5f * MS20_K35_ASYM / 0.02585f);
    float p1, p2, q2, k, m, c, ga, L, la, lb, lc, lq, t, x = f->x, e = f->e, d = 0.f, s2p, dv, vb, y, va, w;
    int i;
    z1 = ms_clamp(z1, -1.f, 1.f);
    z2 = ms_clamp(z2, -1.f, 1.f);
    p1 = P1 * (1.f + z1 + 0.5f * z1 * z1);
    p2 = P2 * (1.f + z2 + 0.5f * z2 * z2);
    q2 = 3.3f * p2;                                 /* T / (2 R2 C2) */
    k = 1.f + p1 + p2;
    m = 1.f + p1 - beta;
    L = k + m * q2;                                 /* (a - beta) q2 */
    s2p = hp ? f->s2 + in : f->s2;                  /* (vB with no current in C2) */
    c = hp ? f->s1 - s2p * m : f->s1 + p1 * in - s2p * m;   /* c - al s2p */
    ga = beta * K35_NVT;
    la = L * K35_A - q2 * ga;                       /* F = e (la x - lc) + lb (e^2 - 1), F' = e la + lb (e^2 + 1) */
    lb = L * K35_B;
    lc = L * s2p + q2 * c;
    lq = 1e-9f * q2;                                /* (F' over 1e-9 at the least, as ever: it has been times q2 e) */
    for (i = 0; i < MS20_K35_ITER; i++) {           /* Newton, from the last sample's answer */
        float be, F, D;
        if (i) {                                    /* (the step's exponential from the last: see above) */
            if (fresh || d > 0.125f || d < -0.125f) e = ms_exp2(x * 1.442695f);
            else { float g = -d; e *= 1.f + g * (1.f + g * 0.5f * (1.f + g * (1.f / 3.f) * (1.f + g * 0.25f * (1.f + g * 0.2f)))); }
        }
        be = lb * (e * e);
        F = e * (la * x - lc) + (be - lb);
        D = e * la + (be + lb);
        d = ms_clamp(F / (D > lq * e ? D : lq * e), -4.f, 4.f);
        x -= d;
    }
    if (x > 22.f || x < -22.f || d > 0.125f || d < -0.125f) {
        x = ms_clamp(x, -22.f, 22.f);
        f->e = ms_exp2(x * 1.442695f);
    } else {
        d = -d;
        f->e = e * (1.f + d * (1.f + d * 0.5f * (1.f + d * (1.f / 3.f) * (1.f + d * 0.25f * (1.f + d * 0.2f)))));
    }
    t = (c + ga * x) / L;                           /* (the network's equation holds exactly, whatever x's last digit) */
    dv = q2 * t;                                    /* dv = (c + ga x) / al */
    vb = s2p + dv;
    y = vb + K35_NVT * x;
    va = vb + t;                                    /* (vB (1 + q2) - s2p) / q2 */
    w = va - beta * y;
    f->s1 = w + w - f->s1;
    f->s2 += dv + dv;                               /* 2 (vB - s2p) + s2 */
    f->va = va;
    f->vb = vb;
    f->x = x;
    return y;
}

/* ---- oscillators: a 32-bit phase, polyBLEP at the steps */
static inline float ms_blep(uint32_t ph, uint32_t inc)   /* the correction around a step at phase 0 */
{
    float t, dt = (float)(inc >> 8);
    if (ph < inc) {
        t = (float)(ph >> 8) / dt;
        return t + t - t * t - 1.f;
    }
    if (ph > 0u - inc) {
        t = ((float)(ph >> 8) - 16777216.f) / dt;
        return t * t + t + t + 1.f;
    }
    return 0.f;
}
static inline float ms_saw(uint32_t ph, uint32_t inc)    /* -1..1, rising */
{
    return (float)(int32_t)(ph - 0x80000000u) * (1.f / 2147483648.f) - ms_blep(ph, inc);
}
static inline float ms_pulse(uint32_t ph, uint32_t inc, uint32_t w)   /* high for the first w of the cycle */
{
    return (ph < w ? 1.f : -1.f) + ms_blep(ph, inc) - ms_blep(ph - w, inc);
}
static inline float ms_noise(uint32_t *s)           /* white, -1..1 */
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return (float)(int32_t)*s * (1.f / 2147483648.f);
}

/* VCO 1 triangle: full-wave rectified sawtooth with diodes D2/D3 in series, flattening one peak around 0 V.
 * Table maps |saw| (0..3.84 V, 64 steps) to voltage after diode drop into 100 k: v + nVT ln(1 + v / (100 k Is)) = |saw|,
 * D2 / D3 1S1555s (D1555_IS, D1555_NVT; it was a 1N4148's law, Is 2.52 nA, n 1.752: 3.409 V at the top, now 3.424) */
static const float MS20_TRI[66] = {
    0.0000f, 0.0009f, 0.0039f, 0.0128f, 0.0322f, 0.0627f, 0.1013f, 0.1453f, 0.1927f, 0.2425f, 0.2939f, 0.3465f, 0.4001f,
    0.4544f, 0.5093f, 0.5647f, 0.6205f, 0.6766f, 0.7331f, 0.7897f, 0.8466f, 0.9037f, 0.9610f, 1.0184f, 1.0759f, 1.1336f,
    1.1914f, 1.2493f, 1.3072f, 1.3653f, 1.4234f, 1.4816f, 1.5399f, 1.5983f, 1.6567f, 1.7151f, 1.7736f, 1.8322f, 1.8908f,
    1.9494f, 2.0081f, 2.0668f, 2.1255f, 2.1843f, 2.2431f, 2.3020f, 2.3608f, 2.4197f, 2.4787f, 2.5376f, 2.5966f, 2.6556f,
    2.7146f, 2.7736f, 2.8327f, 2.8918f, 2.9509f, 3.0100f, 3.0691f, 3.1283f, 3.1874f, 3.2466f, 3.3058f, 3.3650f, 3.4242f,
    3.4242f};
/* The VCA's transistor (Q19, 2SC945, "C945 SELECTED", KLM-127). Its base resistor goes with its hFE rank: the table on
 * the schematic's page puts R124 1 M in for a Green or Blue Q19, R126 680 k for an Orange or Yellow one (the other is
 * not fitted). The colours read as the 2SC945's O / Y / GR / BL hFE classes, 70-140, 120-240, 200-400, 350-700 at 6 V,
 * 1 mA (A: no source ties Korg's colours to them; the names and their order are the same). Modelled: a Green part,
 * hFE (bF) 283, the middle of its class (200-400 is also NEC's own P class), so R124 1 M. Its reverse beta (bR) 5 and
 * Is 2e-14 A are A: no data sheet gives them.
 * EG2 (IC21's output, a TL081 follower) comes through R125 100 k to R122 1 M to ground: 0.909 of it behind 90.9 k,
 * then R124 to the base. The base current Ib: Vth = Ib (R124 + 90.9 k) + VT ln(1 + m Ib / Is), m = bF bR / (bF + bR + 1)
 * (Ebers-Moll: the base-emitter junction's current is m Ib while the emitter carries nothing). The table: log2 of Ib
 * in microamps, Vth 0 .. 10.24 V in steps of 0.04 (the VCA refines it with a Newton step). The knee: Vbe 0.45 .. 0.55 V.
 * With R126 (Orange, Yellow) and the same bR, Ib is 1.41 times as much (5.68 against 4.02 uA at EG2's peak, 5.42 V):
 * 2.5 dB louder, a reverse limit 5.11 V out of IC11 against 3.62 V; Korg's table says those parts need it, which reads as bR
 * going down with the rank about as much (A). */
#define VCA_BF 283.f                                /* Q19's hFE: GR, 200-400 (the geometric middle) */
#define VCA_BR 5.f                                  /* (A) */
#define VCA_RB 1e6f                                 /* R124 (Green / Blue); R126 680 k for Orange / Yellow, not fitted */
#define VCA_RTH (100e3f * 1e6f / 1.1e6f)            /* R125 || R122 */
#define VCA_RS (6200.f * 220.f / 6420.f)            /* R123 || R121, the collector's source */
#define VCA_R120 100e3f                             /* R120, Q19's emitter to ground */
#define VCA_LN1BF 0.0035273f                          /* ln(1 + 1 / bF): the rest point, -VT of it */
/* a 1S1555 in series with r, a volts across the two (a > 0): the diode's volts x, a - x = r Is (e^(x / nVT) - 1). Newton
 * from x's upper bound, nVT ln(1 + a / (r Is)) or a, the smaller (the right side is concave and falling: Newton comes
 * down to the root monotonically); four steps: the current within 0.01 % from 0.1 V to 25 V across 1 k .. 7 k (three,
 * from the log bound alone, gave a negative current at 0.2 .. 0.35 V, where the bound is past a) (D22, D14, D1, D4, D11) */
static inline float ms_d1555(float a, float r)
{
    float x = D1555_NVT * 0.6931472f * ms_log2(1.f + a / (r * D1555_IS)), e;
    uint32_t it;
    if (x > a) x = a;                               /* (the diode can have no more than all of a: under ~0.5 V the bound is past it) */
    for (it = 0; it < 4u; it++) {
        e = D1555_IS * ms_exp2(x * (1.442695f / D1555_NVT));
        x -= (a - x - r * (e - D1555_IS)) / (-1.f - r * e * (1.f / D1555_NVT));
    }
    return x;
}
/* the same, from xp, the last sample's answer while the diode conducted (a warm start; xp 0: none): Newton from there,
 * until a step is under 10 uV (the error after it is under its square over 2 nVT, 1.2 nV); from the bound as above when
 * the first step goes up by more than 10 mV (the current up by over a quarter: from below Newton overshoots, and from far
 * below to near a, where the exponential is steep and it comes down slowly) or six do not settle. The envelope
 * follower's D4 moves under 1 mV a sample 97 % of the time it conducts with the ESP clipping: two or three steps */
static inline float ms_d1555w(float a, float r, float xp)
{
    float x = xp, e, d;
    uint32_t it;
    if (xp > 0.f && xp < a)
        for (it = 0; it < 6u; it++) {
            e = D1555_IS * ms_exp2(x * (1.442695f / D1555_NVT));
            d = (a - x - r * (e - D1555_IS)) / (-1.f - r * e * (1.f / D1555_NVT));
            x -= d;
            if (d > -1e-5f && d < 1e-5f) return x;
            if (!it && d < -0.01f) break;
        }
    return ms_d1555(a, r);
}
static const float MS20_VCA[258] = {
    -40.000f, -25.980f, -23.469f, -21.184f, -18.941f, -16.706f, -14.475f, -12.253f, -10.065f, -8.011f, -6.310f,
    -5.094f, -4.259f, -3.661f, -3.207f, -2.846f, -2.549f, -2.298f, -2.080f, -1.889f, -1.719f, -1.565f, -1.425f,
    -1.297f, -1.179f, -1.069f, -0.967f, -0.871f, -0.781f, -0.697f, -0.616f, -0.540f, -0.467f, -0.398f, -0.332f,
    -0.269f, -0.208f, -0.150f, -0.094f, -0.040f, 0.013f, 0.063f, 0.112f, 0.159f, 0.204f, 0.249f, 0.292f, 0.334f,
    0.374f, 0.414f, 0.452f, 0.490f, 0.526f, 0.562f, 0.597f, 0.631f, 0.664f, 0.697f, 0.729f, 0.760f, 0.790f, 0.820f,
    0.849f, 0.878f, 0.906f, 0.934f, 0.961f, 0.987f, 1.014f, 1.039f, 1.065f, 1.089f, 1.114f, 1.138f, 1.161f, 1.184f,
    1.207f, 1.230f, 1.252f, 1.274f, 1.295f, 1.317f, 1.337f, 1.358f, 1.378f, 1.398f, 1.418f, 1.438f, 1.457f, 1.476f,
    1.495f, 1.513f, 1.531f, 1.549f, 1.567f, 1.585f, 1.602f, 1.619f, 1.636f, 1.653f, 1.670f, 1.686f, 1.702f, 1.718f,
    1.734f, 1.750f, 1.766f, 1.781f, 1.796f, 1.811f, 1.826f, 1.841f, 1.855f, 1.870f, 1.884f, 1.898f, 1.912f, 1.926f,
    1.940f, 1.954f, 1.967f, 1.981f, 1.994f, 2.007f, 2.020f, 2.033f, 2.046f, 2.058f, 2.071f, 2.083f, 2.096f, 2.108f,
    2.120f, 2.132f, 2.144f, 2.156f, 2.168f, 2.179f, 2.191f, 2.203f, 2.214f, 2.225f, 2.236f, 2.248f, 2.259f, 2.270f,
    2.280f, 2.291f, 2.302f, 2.313f, 2.323f, 2.334f, 2.344f, 2.354f, 2.365f, 2.375f, 2.385f, 2.395f, 2.405f, 2.415f,
    2.425f, 2.434f, 2.444f, 2.454f, 2.463f, 2.473f, 2.482f, 2.492f, 2.501f, 2.510f, 2.520f, 2.529f, 2.538f, 2.547f,
    2.556f, 2.565f, 2.574f, 2.583f, 2.591f, 2.600f, 2.609f, 2.617f, 2.626f, 2.634f, 2.643f, 2.651f, 2.660f, 2.668f,
    2.676f, 2.684f, 2.693f, 2.701f, 2.709f, 2.717f, 2.725f, 2.733f, 2.741f, 2.749f, 2.756f, 2.764f, 2.772f, 2.780f,
    2.787f, 2.795f, 2.802f, 2.810f, 2.817f, 2.825f, 2.832f, 2.840f, 2.847f, 2.854f, 2.862f, 2.869f, 2.876f, 2.883f,
    2.890f, 2.898f, 2.905f, 2.912f, 2.919f, 2.926f, 2.932f, 2.939f, 2.946f, 2.953f, 2.960f, 2.967f, 2.973f, 2.980f,
    2.987f, 2.993f, 3.000f, 3.007f, 3.013f, 3.020f, 3.026f, 3.033f, 3.039f, 3.045f, 3.052f, 3.058f, 3.064f, 3.071f,
    3.077f, 3.083f, 3.089f, 3.096f, 3.102f, 3.108f, 3.114f, 3.120f, 3.126f, 3.132f, 3.138f, 3.144f, 3.150f, 3.150f};

/* ---- the noise generator (KLM-128, NOISE GENERATOR, top left of the diagram)
 * +15 V -> R31 100 k -> C5 10 uF / 16 V to ground -> R32 1 M -> TR3 (2SC644R): its emitter-base junction held in reverse
 * breakdown, its base on ground, its collector free. The breakdown current, a few microamps, is the noise. C6 1 uF / 50 V
 * puts it into the base of TR2 (2SC1685): R34 4.7 k from +15 V to its collector, R33 2.2 M || C7 47 p from its collector
 * back to its base (shunt feedback, which also sets its bias). C8 10 uF / 16 V takes the collector through R36 10 k into
 * IC4's virtual ground (pins 5-7, 1/2 4558); VR3 100 k (trimmer, its wiper on the output) is the feedback. Pin 7 is
 * W.NOISE (J25, through R37 1 k, "5 V p-p"), VCO 1's NOISE, and the pink filter's input (R35 6.8 k).
 *
 * TR2's bias, with hFE = h. The parts list gives the rank: "2SC-1685S" (and "2SC-644R"); Matsushita's 2SC1684/1685 data
 * sheet classes S as hFE1 290 .. 460 (10 V, 2 mA):
 *   (15 - Vc) / R34 = (h + 1)(Vc - Vbe) / R33   ->   Vc = 8.70 V, Ic = 1.34 mA, gm = Ic / VT = 51.7 mS, r_pi = h / gm = 7.06 k
 * and C_pi = gm / (2 pi fT) - Cob = 51.3 p (the sheet: fT 150 MHz, Cob 3.5 pF typical). Small signal, the noise as a
 * current i into the base (R32 1 M to C5, an AC ground, in parallel with it; C6 in series), the collector loaded by R34 and
 * R36 (C8 a short, R36 on a virtual ground):
 *   Vc / i = (Yf - gm) / (Yf (GL + g_pi + gm) + GL g_pi),   Yf = 1/R33 + s (C7 + Cob),   GL = 1/R34 + 1/R36,
 *   g_pi = 1/r_pi + 1/R32 + s C_pi
 * Its loop gain is small: T = h (R34 || R36) / R33 = 0.53, so the gain is not R33 (2.2 M) but 757 k, and its pole not at
 * 1 / (2 pi R33 C7) = 1.54 kHz but (1 + T) / T times that, 4.10 kHz. (Its zero, gm / (C7 + Cob), and C_pi's second pole,
 * both about 163 MHz, are past TR2's fT, 150 MHz, where this model of it ends; below 20 kHz they move it by under
 * 0.01 dB: left out.) IC4 turns R36's current into volts: -VR3 / R36, flat in the audio band (a 4558's 3 MHz over a
 * noise gain of at most 11).
 * Below the audio band: C8 into R36 + the stage's output resistance (R34 || (R33 + r_pi') / (1 + gm r_pi') = 2.65 k,
 * r_pi' = r_pi || R32): 1.26 Hz; C6 into R32 + the stage's input resistance (r_pi || R33 / (1 + gm (R34 || R36)) =
 * 4.61 k): 0.158 Hz. Each a first-order high-pass; taken one after another their product is the circuit's within
 * 0.002 dB from 5 Hz up.
 * ASSUMED (docs/MS20-CIRCUIT.md, A): TR3's noise is a white current (the shot noise of the avalanche current, flat
 * through the audio band) from a junction whose own resistance is high against the 4.6 k it drives; the diagram gives
 * it no spectrum. hFE: where in the S rank's 290 .. 460 this unit's TR2 sits: 365, the geometric middle (the pole:
 * 4.79 kHz at 290, 3.55 kHz at 460). Vbe 0.65 V (0.6 .. 0.7 V moves Ic by 0.7 %). TR2's output resistance (the sheet
 * gives no hoe): none.
 * Digital: three one-pole filters, trapezoidal (prewarped at each pole), on the white source; against the circuit's
 * pole the response is within 0.06 dB to 6.3 kHz, then under it by 0.27 dB at 10 kHz, 0.90 at 16 kHz, 1.56 at 20 kHz
 * (the bilinear transform's squeeze toward 44.1 kHz). VR3 is the factory's: it is set so W.NOISE is 5 V p-p, which
 * FLAT-20 has always read as the peaks of the sum of two uniform sources, +-2.5 V: an rms of 5 / (2 sqrt 6) = 1.02 V.
 * The low-pass's power for white input is k / (1 + k) (k = tan(pi fp / fs)); the source is scaled by its inverse, so
 * the rms stays 1.02 V (the two high-passes take 0.03 % of the power: ignored).
 * The pink filter after it: R35 6.8 k into IC4 (pins 1-3) with R28 220 k || C2 0.022 uF: R28 / R35 = 32.35 below
 * 1 / (2 pi R28 C2) = 32.9 Hz, the same kind of trapezoidal one-pole (nz_gk). */
#define NZ_R32 1e6f
#define NZ_C6 1e-6f
#define NZ_R33 2.2e6f
#define NZ_C7 47e-12f
#define NZ_R34 4.7e3f
#define NZ_C8 10e-6f
#define NZ_R36 10e3f
#define NZ_H 365.f                                  /* 2SC1685S hFE: sqrt(290 * 460), the S rank (A: where in it) */
#define NZ_FT 150e6f                                /* 2SC1685 fT, typical */
#define NZ_COB 3.5e-12f                             /* 2SC1685 Cob, typical (10 V) */
#define NZ_VBE 0.65f                                /* (A) */
#define NZ_R35 6.8e3f
#define NZ_R28 220e3f
#define NZ_C2 0.022e-6f
static void ms20_noise_init(ms20_t *s)
{
    float vc = (15.f * NZ_R33 + (NZ_H + 1.f) * NZ_R34 * NZ_VBE) / (NZ_R33 + (NZ_H + 1.f) * NZ_R34);
    float gm = NZ_H * (vc - NZ_VBE) / NZ_R33 * (1.f / 0.02585f);
    float gpi = gm / NZ_H, cpi = gm * (1.f / (6.2831853f * NZ_FT)) - NZ_COB;
    float gp = gpi + 1.f / NZ_R32, gl = 1.f / NZ_R34 + 1.f / NZ_R36, rp = 1.f / gp, rl = 1.f / gl;
    float c0 = (gl + gp + gm) / NZ_R33 + gl * gp;
    float c1 = (NZ_C7 + NZ_COB) * (gl + gp + gm) + cpi * (1.f / NZ_R33 + gl);
    float zo = 1.f / (1.f / NZ_R34 + (1.f + gm * rp) / (NZ_R33 + rp));       /* the stage's output resistance */
    float zi = 1.f / (gpi + (1.f + gm * rl) / (NZ_R33 + rl));               /* and its input resistance */
    float k = ms_tan(c0 / c1 * (0.5f / MS_FS));                             /* tan(pi fp / fs), fp = c0 / (2 pi c1) */
    float k8 = ms_tan(0.5f / (MS_FS * NZ_C8 * (NZ_R36 + zo))), k6 = ms_tan(0.5f / (MS_FS * NZ_C6 * (NZ_R32 + zi)));
    s->nz_gp = k / (1.f + k);
    s->nz_g8 = k8 / (1.f + k8);
    s->nz_g6 = k6 / (1.f + k6);
    s->nz_g = 1.25f * ms_exp2(0.5f * ms_log2((1.f + k) / k));
    k = ms_tan(0.5f / (MS_FS * NZ_R28 * NZ_C2));                           /* the pink filter's pole */
    s->nz_gk = k / (1.f + k);
}
/* a sample of it, volts at IC4 pin 7: white -> TR2's pole -> C8 -> C6 (all linear, so their order is no matter) */
static inline float ms20_noise(ms20_t *s)
{
    float x = (ms_noise(&s->rng) + ms_noise(&s->rng)) * s->nz_g, v, y;
    float *z = s->nz_z;
    v = (x - z[0]) * s->nz_gp; y = v + z[0]; z[0] = y + v;           /* low-pass, TR2 */
    v = (y - z[1]) * s->nz_g8; x = v + z[1]; z[1] = x + v; y -= x;   /* high-pass, C8 */
    v = (y - z[2]) * s->nz_g6; x = v + z[2]; z[2] = x + v;           /* high-pass, C6 */
    return y - x;
}

/* ---- The keyboard's trigger (KLM-127). The key contacts put +15 V on a tap of the ladder (403 / 427 / 61.9 k, 6.8 k at
 * its foot; the highest key closed wins, since it holds its tap at +15 V); the ladder's top (VR4 100 k B + R33 68 k to
 * ground, R34 2.94 k / R35 4.27 k into IC4, the KBD CV's follower) is at 0 V with no key and at KBD CV x (R34 + R35) /
 * R35 = 1.69 V (the lowest C) .. 13.5 V (the highest) with one.
 *  - IC13 (1/2 4558) compares it (through R141 100 k, pin 2) with R88 33 k / R87 1 k off +15 V (pin 3): 0.441 V. No
 *    key: its output is high; any key: low. There is no hysteresis and no RC before it: it follows the contacts. A
 *    second key while one is held moves the ladder from one key's voltage to another's, never under 0.441 V, so IC13
 *    does not move: the MS-20 does not trigger again on legato.
 *  - IC13's output, through R85 1 M, charges C17 0.01 uF, which IC18 (the other 1/2 4558, pin 6 on ground) reads through
 *    R84 1 M with R83 10 M from its output (pin 7) to pin 5: a comparator with hysteresis. Pin 5 is C17 x 10 / 11 +
 *    IC18's output x 1 / 11, so it turns at C17 = -IC18 / 10: -1.35 V on the way down, +1.35 V on the way back.
 *    C17 sees R85 to IC13 and R84 + R83 (11 M) to IC18: tau = C17 (R85 || 11 M) = 9.17 ms, toward (11 IC13 + IC18) / 12.
 *    From rest (+13.5 V) after a key: toward -11.25 V, across -1.35 V after tau ln(24.75 / 9.9) = tau ln 2.5 = 8.40 ms;
 *    the same after the key is let go (the circuit is symmetric). The output swing cancels out of that (any +-V gives
 *    ln 2.5): R85, R83, R84 and C17 alone set it. A key shorter than that never triggers; a gap shorter than that
 *    between two keys does not end the trigger (no retrigger).
 *  - IC18's output: through D11 (1S1555) and R82 4.3 k / R81 2.7 k to TRIG OUT (J32): 13.5 V less D11's drop at the
 *    current it carries (1.84 mA open: 0.594 V), x 2.7 / 7.0 = 4.98 V behind 1.66 k idle, solved with whatever is
 *    patched (ms20_dout, as D14 and D1); with a key D11 is off and J32 is R81 2.7 k to ground, 0 V. Through R80 100 k to
 *    EXT TRIG IN's (J27) switch, so with nothing in J27 its tip, and EG1 TRIG IN's (J20) with nothing in that, is R80's
 *    end: each EG's input (R193 / R158 220 k from +15 V, D31 / D24 to the jack, D27 / D23, R187 / R157 100 k, R186 /
 *    R156 33 k into Q22 / Q20) turns at 2.594 V on the jack (MS_VTRIG), where its diode carries 34.8 uA into R80
 *    (KT_IEG): the EGs are triggered while IC18 is under 2.594 - n x 100 k x 34.8 uA, n the EG inputs on the node:
 *    -4.37 V with both, -0.89 V with a plug in EG1 TRIG IN.
 *  - IC18 also lights LED2 (R89 4.7 k from +15 V, LED2 to IC18): the panel's TRIG lamp, lit while IC18 is low (at
 *    rest IC18's +13.5 V leaves 1.5 V across LED2 and R89, under a LED's drop: dark).
 *  - The pitch: IC13's output, through R86 47 k and a diode into Q13's base (R133 100 k to its emitter, which R134 4.7 k
 *    to ground and R132 6.8 k to -15 V hold at -6.13 V), turns Q13 on while it is high; Q13's collector takes the gate
 *    of Q23 (K30A) down and C6 holds. Q13 turns on (Vbe 0.65 V, A) with IC13's output above -6.13 + 0.65 + the diode
 *    + 47 k x 0.65 / 100 k; the diode then carries R133's 6.5 uA: 0.342 V (a 1S1555: the scan gives it no designator, and
 *    every signal diode on the parts list is one): -4.83 V (KT_Q13). So C6 follows the keys at once and holds at once; the trigger comes 8.4 ms after, when the pitch has
 *    settled. (Q16, C21, C19, Q15 / Q14, D12 / D13 also turn Q13 on, briefly, at any step of the ladder's voltage:
 *    not modelled, see docs/MS20-CIRCUIT.md.)
 * The 4558's swing: +-13.5 V (A: NJM4558, +-13 V typ. into 2 k, +-14 V into 10 k, at +-15 V); its slew: 1 V/us typ. */
#define KT_VSAT 13.5f
#define KT_SLEW (1e6f / MS_FS)                      /* 1 V/us: 11.3 V a sample */
#define KT_LADDER ((2.94e3f + 4.27e3f) / 4.27e3f)   /* R34, R35: the ladder's volts a KBD CV volt */
#define KT_VREF (15.f * 1e3f / (33e3f + 1e3f))      /* R88 33 k, R87 1 k: IC13 pin 3, 0.441 V */
#define KT_R85 1e6f
#define KT_R84 1e6f
#define KT_R83 10e6f
#define KT_C17 0.01e-6f
#define KT_VBE 0.65f                                /* a 2SC1685's Vbe where it comes on (Q22, Q20, Q13, the ESP's TR5; A: the
                                                       Matsushita sheet has no VBE figure or curve) */
/* A trigger input (EG2: R193 220 k from +15 V, D31 to the jack, D27, R187 100 k, R186 33 k into Q22's base; EG1: R158,
 * D24, D23, R157, R156, Q20): with the jack low D31 takes R193's current and Q22 is off (the EG is triggered); Q22
 * comes on as its base reaches Vbe, i.e. with D27's cathode at Vbe (R187 + R186) / R186 = 2.620 V and R186's 19.7 uA
 * through D27 (0.391 V: D27's anode, D31's, at 3.011 V); R193 brings (15 - 3.011) / 220 k = 54.5 uA, so D31 carries
 * the other 34.8 uA (KT_IEG) and drops 0.416 V: the jack at 3.011 - 0.416 = 2.594 V. D27 and D31 are 1S1555s at those
 * currents (Toshiba's curve, D1555_IS / D1555_NVT): their drops differ by 25 mV and do not cancel. */
#define KT_VD27 0.3911f                             /* D27 (D23) at Vbe / R186, 19.7 uA */
#define KT_VD31 0.4165f                             /* D31 (D24) at KT_IEG, 34.8 uA */
#define KT_VB27 (KT_VBE * (100e3f + 33e3f) / 33e3f + KT_VD27)   /* D27's anode at the turn: 3.011 V */
#define MS_VTRIG (KT_VB27 - KT_VD31)                /* 2.594 V */
#define KT_R82 4.3e3f
#define KT_R81 2.7e3f
#define KT_K81 (KT_R81 / (KT_R82 + KT_R81))
#define KT_VDQ13 0.3416f                            /* the pitch-hold diode (a 1S1555, unlabelled) at R133's 6.5 uA */
#define KT_Q13 (-15.f * 4.7e3f / (6.8e3f + 4.7e3f) + KT_VBE + KT_VDQ13 + 47e3f * KT_VBE / 100e3f)   /* R134, R132, R86, R133: -4.83 V */
#define KT_IEG ((15.f - KT_VB27) / 220e3f - KT_VBE / 33e3f)   /* R193, R186 (EG1: R158, R156): D31's current at the turn, 34.8 uA */
#define KT_TH2 (MS_VTRIG - 2.f * 100e3f * KT_IEG)   /* R80: both EGs on the node */
#define KT_TH1 (MS_VTRIG - 100e3f * KT_IEG)         /* R80: EG2 alone (a plug in EG1 TRIG IN) */

/* ---- The envelope generators (KLM-127). "+" on this board is +15 V (IC16, 7815); the CMOS (IC19, IC22 CD4007; IC23
 * CD4069) runs from +15 V and ground. Each EG's input transistor (Q20 / Q22, see MS_VTRIG) is on at rest and off while
 * its input is triggered.
 * The switches. The CD4007's third pair (gate 10, P source 11, N source 9, common drain 12) and IC22's other two
 * N-channels are used as analog switches into the timing capacitors. Their on-resistance is not on the data sheet as
 * such; its static table gives, at 25 C, typical, the current at a small voltage across a channel with its gate at the
 * supply: 1 mA at 0.4 V (VDD 5), 2.6 mA at 0.5 V (10), 6.8 mA at 1.5 V (15), the same for both kinds (IOL, IOH; the
 * CD4069UB's table is the same). EG_RON: the voltage over the current at the row whose gate drive is nearest, linear in
 * conductance between rows: 400, 192, 221 ohms at 5, 10, 15 V (15 V's figure is taken at 1.5 V across, a little into the
 * curve's bend: Fig. 5 has its slope at the origin some 25 % steeper. A: the table's number). Where a switch's resistance
 * matters (its pot near 0) the voltage across it is volts and the channel leaves the linear region (Fig. 5: some
 * 27 mA at VGS 15 V): EG1's ATTACK at 0 then takes 0.15 ms longer to its middle; not modelled. A P-channel here has its
 * source below the supply (IC19 pin 11 at 10 V, IC22 pin 11 at 8.87 V) with its substrate on +15 V: the body effect
 * raises its threshold and its resistance some; the data sheet does not give it (A: not modelled).
 * The thresholds. A CD4007 / CD4069 inverter turns at half its supply, 7.5 V (A: the typical transfer curves are
 * centred there; the table bounds it to 2.5 .. 12.5 V). The diodes are 1S1555s (D1555_IS, D1555_NVT). */
#define EG_VTH 7.5f
static inline float eg_ron(float vgs)
{
    return 1.f / (vgs < 10.f ? 2.5e-3f + (vgs - 5.f) * (2.6e-3f / 0.5f - 2.5e-3f) * 0.2f
                             : 2.6e-3f / 0.5f + (vgs - 10.f) * (6.8e-3f / 1.5f - 2.6e-3f / 0.5f) * 0.2f);
}
/* a 1S1555 across a node fed I0 through conductance G: its volts u, G u + Is (e^(u / nVT) - 1) = I0. Newton down from an
 * upper bound (convex: it comes down monotonically): u's last value while the node only falls (a warm start, one step),
 * or, new, the smaller of I0 / G and the diode taking it all (three). eg_dlin(G) has what the block needs for it: 1 / G,
 * and the diode as a conductance, Is / nVT, which it is while u is small: its curve departs from that line by
 * Is (e^t - 1 - t) ~ Is t^2 / 2 (t = u / nVT), under half a float's last bit (2^-25) of I0 while u is under
 * nVT 2^-24 (G + Is / nVT) / Is. Then u is I0 / (G + Is / nVT) to the last bit, with no exponential (a capacitor
 * long empty, or a node held near 0 V by a small resistance: DELAY or HOLD at 0) */
typedef struct { float ig, il, ul; } eg_dlin_t;
static inline eg_dlin_t eg_dlin(float g)
{
    eg_dlin_t d;
    float gl = g + D1555_IS / D1555_NVT;
    d.ig = 1.f / g;
    d.il = 1.f / gl;
    d.ul = gl * (D1555_NVT * 5.9604645e-8f / D1555_IS);
    return d;
}
static inline float eg_diode(float g, const eg_dlin_t *dl, float i0, float u, uint32_t warm)
{
    float e, top = i0 * dl->ig, ul = i0 * dl->il;
    uint32_t it, n = warm ? 1u : 3u;
    if (i0 <= 0.f) return top;                      /* (reverse: the diode carries nothing) */
    if (ul <= dl->ul) return ul;                    /* (small: the diode a conductance, eg_dlin) */
    if (!warm) { u = D1555_NVT * 0.6931472f * ms_log2(1.f + i0 * (1.f / D1555_IS)); }
    if (u > top) u = top;
    for (it = 0; it < n; it++) {
        e = D1555_IS * ms_exp2(u * (1.442695f / D1555_NVT));
        u -= (g * u + e - D1555_IS - i0) / (g + e * (1.f / D1555_NVT));
    }
    return u;
}
/* EG1 (KLM-127, bottom right).
 *  - DELAY: Q20's collector (R155 2.2 k from +15 V) is node X; VR27 (DELAY, 2 M A) and D25 (anode on Y) both join X to
 *    node Y; R194 3.3 k from Y to C39 6.8 uF; R167 1 M from Y to IC19's first inverter (pins 6 -> 13 / 8), whose output
 *    goes through the second (3 -> 1 / 5); R166 10 M from that output back to pin 6: a Schmitt trigger, pin 6 = (10 Y +
 *    out) / 11, turning up at Y = 8.25 V and down at 6.75 V. At rest Q20 is on (X low: C39 is emptied through R194 and
 *    D25, and through VR27). Triggered, Q20 lets go: C39 charges through R155 + VR27 + R194, and Y stands above it by
 *    R194's share: (15 - C39) x 3.3 k / (5.5 k + VR27); at C39 = 0 that is 9.0 V with VR27 at 0, over 8.25 V, so DELAY
 *    at 0 is no delay. Y's last 11 M (R167 + R166, to the output, low until it turns) is in it. At 10 (2 M) the attack
 *    starts 12.1 s after the trigger. Q20 at rest: its base gets (15 - Vbe - D23) through R158 + R157 (D23 a 1S1555 at
 *    43.5 uA: 0.427 V), 43.5 uA, less R156's 0.65 V / 33 k: 23.8 uA; at hFE 365 (2SC1685S: 290 .. 460) that is 8.7 mA,
 *    over R155's 6.8 mA (saturated at any hFE once C39 is empty) but under R155's plus C39's 3.7 mA at most: emptying a
 *    full C39, Q20 comes out of saturation until C39's current is under 1.9 mA, some 15 ms (not modelled).
 *  - IC19's output is the gate of the third pair (pin 10): high, the N-channel (pin 9, VR28 ATTACK 2 M A to ground)
 *    takes C38 3.3 uF down to 0 V; low, the P-channel (pin 11, VR29 RELEASE 2 M A from R159 1 k / R160 2 k: 10 V behind
 *    667 ohms) takes it back to 10 V.
 *  - IC18a (TL082) follows C38: R164 / R165 2.7 k halve it to REV OUT (J11: +5 V .. 0, 1.35 k). IC18b (R163 20 k,
 *    R162 15 k) gives -0.75 of it, -7.5 V at rest, 0 V at the top, to the KLM-128: R1 1 k / R2 2 k to ground, to the VCOs'
 *    FREQ normal (-5 .. 0 V behind 667 ohms); R19 1 k / R18 2 k to +15 V, EG1 OUT (J12: 0 .. +5 V, 667 ohms); R20 10 k /
 *    R21 20 k to +15 V, the modulation VCA's CONTROL normal (0 .. +5 V behind 6.67 k). */
#define EG_R155 2.2e3f
#define EG_R194 3.3e3f
#define EG_C39 6.8e-6f
#define EG_R11M (10e6f + 1e6f)                      /* R166 + R167 (EG1), R188 + R190 (EG2's HOLD) */
#define EG_C38 3.3e-6f
#define EG_R1VCO (1e3f * 2e3f / 3e3f)               /* R1 / R2: FREQ's normal; R19 / R18 the same (MS_ROUT) */
#define EG_RMVCA (10e3f * 20e3f / 30e3f)            /* R20 / R21: CONTROL INPUT's normal */
/* EG2 (KLM-127, left).
 *  - Its input (Q22) and HOLD: Q22's collector (R185 10 k from +15 V), high while triggered, feeds IC23 (CD4069) pin 1;
 *    that inverter's output (pin 2) charges C42 10 uF through VR34 (HOLD TIME, 2 M A) and empties it at once through D30
 *    (VR34 bridged). C42 goes through R190 1 M to an inverter with R188 10 M back from the next one's output, a Schmitt
 *    trigger (8.25 V up, 6.75 V down, as IC19's); R189 100 k between them. With the input triggered, C42 is low: the
 *    gate is on; let go, C42 rises through VR34 and the gate ends when it reaches 8.25 V: 17.4 s at 10 (R188 + R190's
 *    11 M to the then-low output in it), from the bottom D30 left it at.
 *  - An edge pulse: C43 .022 uF from Q22's collector to R191 1 M (to ground) and D28 into R192 1 M and IC23 pin 13; its
 *    output (12) pulls the Schmitt's second input (R189's end) low through D29 while pin 13 is over 7.5 V: as Q22 lets
 *    go C43 throws pin 13 up to 14.7 V - D28 and it decays with C43 (R185 + R191 || R192), 11.2 ms; D28 drops 0.348 V at
 *    the 7.5 uA it carries there (pin 13 at 7.5 V through R192): 7.17 ms. All that time the gate is held off: at every
 *    new trigger EG2's gate opens 7.17 ms late (also when HOLD had kept it on: a gap, and so a new attack). After the
 *    trigger ends C43 empties through R191 (22 ms): a trigger soon after the last gets a shorter pulse.
 *  - The gate (the third inverter's output, high = on) is the gate of IC22's decay switch (pins 3 / 4 / 5) and, through
 *    C41 .0033 uF and D26, Q21's latch: R184 100 k from +15 V to Q21's collector, R200 47 k, R183 100 k into IC23 pin 11,
 *    whose output (10) drives IC22's third pair (pin 10) and R182 100 k back to Q21's base. The gate's rising edge throws
 *    pin 11 up through C41 (R200 x C41 = 0.16 ms, against the CMOS's tenths of a us): pin 10 goes low, R182 takes Q21's
 *    base down, Q21 lets go, R184 holds pin 11 up: the attack (pin 11 the P-channel, from R180 470 / R179 680, 8.87 V
 *    behind 278 ohms, through VR33 ATTACK 2 M A). Q21's base also has R181 43 k from IC21 (C40's follower) and R176
 *    150 k from -15 V: it comes on, ending the attack, at IC21 = 43 k (0.65 V (1 / 43 k + 1 / 150 k + 1 / 100 k) +
 *    15 V / 150 k) = 5.42 V (Vbe 0.65 V, A; its base current, 75 uA / hFE into 25 k, adds 5 mV: not counted). Then pin
 *    10 is high, R182 holds Q21 on whatever EG2 does, and C40 goes through the N-channel (pin 9), the decay switch
 *    (pins 5 -> 4), R178 1 k and VR32 (DECAY, 1 M A) to SUSTAIN's wiper. The gate low pulls pin 11 down through D26
 *    (ending an attack too) and turns on IC22's first N-channel (pins 6 / 7 / 8: gate from the Schmitt's output): C40
 *    goes to ground through VR30 (RELEASE, 1 M A; the scan prints "VR31 1MA" here and "VR31 10KB" at SUSTAIN: by the
 *    panel's order, HOLD VR34 .. RELEASE VR30, RELEASE is VR30).
 *  - SUSTAIN: VR31 10 k B with R168 2.7 k across it, under R169 from +15 V (the scan reads 43 k, which gives 0 .. 0.71 V;
 *    4.3 k gives the 0 .. 4.96 V the rest of the circuit asks for: A); its wiper also feeds IC20a's + input through
 *    R171 100 k / R172 100 k (200 k to ground): open 0 .. 4.93 V, behind up to 2.8 k, which the decay current also
 *    crosses. IC20a (R177 100 k from IC21, R173 100 k back) gives wiper - EG2: REV OUT through R170 1 k (J23); IC20b
 *    (R174 / R175 10 k, + on ground) inverts it, EG2 - wiper, TO VCF through R161 1 k: the filters' EG2 / EXT normals,
 *    both pots' tops in parallel while both jacks are empty. */
#define EG_C40 6.8e-6f
#define EG_VA (15.f * 680.f / 1150.f)               /* R180 470, R179 680: 8.87 V */
#define EG_RA (470.f * 680.f / 1150.f)              /* 278 ohms */
#define EG_TH2 (43e3f * (0.65f * (1.f / 43e3f + 1.f / 150e3f + 1.f / 100e3f) + 15.f / 150e3f))   /* R181, R176, R182: 5.42 V */
#define EG_C42 10e-6f
#define EG_C43 0.022e-6f
#define EG_R185 10e3f
#define EG_R191 1e6f
#define EG_R192 1e6f
#define EG_VD28 0.3479f                             /* D28 at 7.5 uA: nVT ln(1 + 7.5 uA / Is) */
#define EG_R161 1e3f

static void ms20_init(ms20_t *s)
{
    uint32_t i;
    uint8_t *b = (uint8_t *)s;
    for (i = 0; i < sizeof *s; i++)
        b[i] = 0;
    ms20_noise_init(s);
    s->rng = 0x2F6E2B1u;
    s->cv = 0.f;                                    /* C6, the keyboard's hold capacitor, discharged: no key yet */
    s->kt13 = s->kt17 = s->kt18 = KT_VSAT;          /* no key: IC13 high, C17 charged to it, IC18 high (TRIG OUT +5 V) */
    s->c42 = 15.f;                                  /* HOLD's capacitor charged, its Schmitt's output high: EG2's gate off */
    s->e2nb = 1;
    s->mg_up = 1;
    s->fm_y = 1.f;
    s->hp_t = s->lp_t = 0.01f;
    s->hp.e = s->lp.e = 1.f;                        /* (x 0) */
    s->hp_f = s->lp_f = s->vca_vx = s->mvca_c = s->d22_a = -1e30f;   /* (none yet) */
    for (i = 0; i < 4u; i++) s->blk_k[i] = -1e30f;
    s->esp_ic1 = KT_VSAT;                           /* the ESP at rest: IC1b high (TRIG OUT +5 V) */
}

/* ---- The modulation generator (KLM-127, page 3).
 *  - IC14 (TL081, pin 3 on ground: the "PW" box under its ground symbol names the ground's return, as "FG-1" does at J6)
 *    integrates into C22 0.1 uF. IC15a (1/2 4558, pin 2 on ground) is a Schmitt trigger: R149 20 k from IC14's output
 *    and R150 100 k from its own to pin 3, so it turns where IC14 is at -/+ R149 / R150 x 13.5 V: +-2.7 V, the
 *    triangle's peaks. IC15a high (+13.5 V): the integrator's input is positive and the triangle falls.
 *  - FREQUENCY: IC15a's output across R147 2.2 k, VR25 10 k B and R148 48 to ground; the wiper (lo = R148 + p VR25 under
 *    it, hi = R147 + (1 - p) VR25 over it) is a source of 13.5 lo / 12248 behind lo || hi, through R154 8.2 k to the
 *    node joining Q17's and Q18's channels. The other end of Q17's channel is one end of VR26 (WAVE FORM, 1 M B), of
 *    Q18's the other; VR26's wiper is IC14's pin 2. One FET conducts at a time: the current goes through the part of
 *    VR26 on its side (w 1 M for Q17, (1 - w) 1 M for Q18), the other part hangs from the wiper and carries nothing.
 *  - Q17 / Q18: 2SK30A. The schematic gives no rank; the parts list has 2SK-30(O) x 4 and 2SK-30(GR) x 4, and the others
 *    drawn are F1 (KLM-128), Q23, Q1, Q12 "K30A(GR)" and Q5, Q8 "K30A(O)": Q17 and Q18 are the last two O's. Q18's gate:
 *    R153 10 M from IC15a's output; Q17's: R151 10 M from IC15b's (IC15b, pin 5 on ground, inverts IC15a: it also
 *    drives R152 4.7 k and LED1 to -15 V, the panel's MG lamp, lit while IC15b is high: IC15a low, the triangle rising;
 *    at -13.5 V it leaves 1.5 V across R152 and LED1, under a LED's drop: dark. IC15a never sees that load). So Q18
 *    conducts while IC15a is high (the fall), Q17 while it is low (the rise); the other's gate is at -13.5 V, 2.5 V or
 *    more under its channel: off (VGS(off) is -0.95 V in the O rank). The conducting FET's gate, pulled up through 10 M,
 *    stands a junction's drop over the lower end of its channel, and (13.5 - MG_VGF - that end) / 10 M (1.3 uA) goes
 *    into the channel: in the fall it adds to the integrator's current, in the rise it takes from it. Its share is R154
 *    and the divider against VR26's part: at FREQUENCY 0 (53 mV from the divider) it is 20 % of the current, and the
 *    triangle rises for 60 % of the cycle at WAVE FORM 5 (0.092 Hz); at the ends of WAVE FORM the long half is 20 % slower
 *    or faster (0.077 .. 0.115 Hz). With the channel's resistance, WAVE FORM moves the rate 2.08 .. 2.12 Hz at
 *    FREQUENCY 1, 20.05 .. 20.10 Hz at 10 (without the FETs' parts the rate stands still).
 *  - The channel: Toshiba's 2SK30ATM sheet, IDSS 0.6 .. 1.4 mA in the O rank (A: the geometric middle, 0.917 mA), and
 *    its typical VGS(off) against IDSS (a straight line on log-log, 1.0 V at 1 mA, 0.5 V at 0.3 mA, 2.65 V at 6 mA):
 *    0.95 V. The square law with those (the sheet's ID - VDS curves at VGS 0, IDSS 2.75 mA, bear it out: 1.1 mA at
 *    0.4 V against 1.09), the gate MG_VGF over the source: ID = IDSS / Vp^2 (2 (Vp + Vgf) VDS - VDS^2), 340 ohms at
 *    the start, more as it carries (0.4 V at the 1.05 mA of FREQUENCY 10 with WAVE FORM at an end), saturating at
 *    2.1 mA (never reached). Solved for each half with the rest of the loop (ms20_mg_i). The TL081's offset (3 mV typ.,
 *    either sign) would tilt the slowest triangle some 6 %: not modelled (A: it is a unit's, not the circuit's).
 *  - The rectangle: IC15a's output through D14 (1S1555) and R145 4.3 k, R146 2.7 k to ground: J7. D14 conducts while
 *    IC15a is high: 13.5 V less D14's drop at the current it carries (1.84 mA open: 0.594 V, 4.98 V at J7 behind
 *    1.66 k; solved with whatever is patched, ms20_render); while IC15a is low D14 is off and J7 is R146 alone, 0 V
 *    behind 2.7 k.
 *  - The triangle: IC14's output through R144 1 k to J3 (MS_ROUT), whose tip is also TOTAL's normal (J4: R72 100 k to
 *    ground, R71 10 k into IC6, a follower): ms20_nets joins them while nothing is in J4. */
#define MG_C22 0.1e-6f
#define MG_TH (KT_VSAT * 20e3f / 100e3f)            /* R149, R150: the Schmitt's turns, +-2.7 V */
#define MG_R147 2.2e3f
#define MG_VR25 10e3f
#define MG_R148 48.f
#define MG_R154 8.2e3f
#define MG_VR26 1e6f
#define MG_RG 10e6f                                 /* R151 (Q17's gate), R153 (Q18's) */
#define MG_IDSS 0.9165e-3f                          /* 2SK30A, O rank: sqrt(0.6 x 1.4) mA (A: where in it) */
#define MG_VP 0.95f                                 /* its VGS(off), the sheet's typical line at that IDSS */
#define MG_VGF 0.5f                                 /* a gate junction forward at ~1.3 uA (A: no sheet gives it; +-0.1 V moves the gate's current 0.8 %) */
#define MG_R145 4.3e3f
#define MG_R146 2.7e3f
#define MG_K146 (MG_R146 / (MG_R145 + MG_R146))
#define MG_R144 1e3f
#define MG_R72 100e3f                               /* TOTAL's (J4) R72, on J3's tip through its normal */
/* the current into C22 in one half: vth the divider's volts (its size), rs R154 plus its resistance, ra VR26's part on
 * the conducting FET's side; up: Q17 (the rise, the gate's current against the divider's), else Q18. x the channel's
 * volts: the node's current law, I (1 + ra / rs + ra / RG) = vth / rs +- (13.5 - Vgf) / RG - x (1 / rs [+ 1 / RG
 * rising]), against the square law I = b x (2 Vo - x): concave and rising in x, so Newton from 0 climbs to it */
static float ms20_mg_i(float vth, float rs, float ra, uint32_t up)
{
    const float b = MG_IDSS / (MG_VP * MG_VP), vo = MG_VP + MG_VGF, ig = (KT_VSAT - MG_VGF) / MG_RG;
    float d = 1.f + ra / rs + ra / MG_RG, k = vth / rs + (up ? -ig : ig), c = 1.f / rs + (up ? 1.f / MG_RG : 0.f), x = 0.f;
    uint32_t it;
    if (b * vo * vo * d - k + vo * c <= 0.f) return b * vo * vo;   /* (saturated: not with these parts) */
    for (it = 0; it < 6u; it++) x -= (b * x * (2.f * vo - x) * d - k + x * c) / (2.f * b * (vo - x) * d + c);
    return b * x * (2.f * vo - x);
}

/* ---- Patch panel network solver
 * Each output is a Thevenin source behind its output resistor; each plugged input sees its internal bias
 * voltage and impedance (normal broken). Connected jack groups resolve to sum(V / R) / sum(1 / R),
 * handling dummy plugs, the momentary switch, output loading, and arbitrary jack pairs uniformly.
 * Component values from the service manual (see docs/MS20-CIRCUIT.md). */
static const float MS_ROUT[MS_NSRC] = {             /* ohms */
    [SRC_KBD_CV] = 100.f,                           /* R46 */
    [SRC_KBD_TRIG] = 1660.f,                        /* (ms20_rout: with D11; R82 4.3 k, R81 2.7 k) */
    [SRC_MG_TRI] = 1000.f,                          /* R144 */
    [SRC_MG_RECT] = 1659.f,                         /* (ms20_rout: with D14; R145 4.3 k || R146 2.7 k, or R146 alone) */
    [SRC_EG1] = 667.f,                              /* R19 1 k, R18 2 k */
    [SRC_EG1_REV] = 1350.f,                         /* R164, R165 2.7 k */
    [SRC_EG2_REV] = 1000.f,                         /* R170 */
    [SRC_SH] = 1000.f,                              /* R7 */
    [SRC_MVCA] = 470.f,                             /* R23 */
    [SRC_WHITE] = 1000.f, [SRC_PINK] = 1000.f,      /* R37, R30 */
    [SRC_WHEEL] = 1.f,                              /* (ms20_rout: with the wheel's position) */
    [SRC_BUTTON] = 0.f,                             /* (a contact: see ms20_nets) */
    [SRC_SIGNAL] = 655.f,                           /* (ms20_rout: with VOLUME; R119 1 k, VOLUME 10 k B, the phones' 2.35 k) */
    [SRC_PHONES] = 220.f,                           /* R43, R46 */
    [SRC_ESP_AMP] = 2405.f,                         /* R47 22 k || R46 2.7 k */
    [SRC_ESP_BPF] = 2126.f,                         /* R39 10 k || R40 2.7 k */
    [SRC_ESP_FV] = 451.f,                           /* (ms20_rout: with CV ADJUST; R36 470, VR4 10 k A, R38 1 k) */
    [SRC_ESP_ENV] = 1350.f,                         /* R11, R35 2.7 k */
    [SRC_ESP_TRIG] = 1659.f,                        /* (ms20_rout: with D1; R9 4.3 k || R34 2.7 k, or R34 alone) */
    [SRC_VCO1] = 1000.f, [SRC_VCO2] = 1000.f,       /* (not on an MS-20: taken as 1 k) */
};
/* The output stage (KLM-127, KLM-128): IC11's output through C33 1 uF and R119 1 k to the top of VOLUME, 10 k B (the
 * parts list's 24 mm 10KB, with the power switch: every other pot there is another knob's). Its wiper is SIGNAL OUT
 * (J35) and the headphone amplifier's input: R42 and R47, 4.7 k each, into IC5's two inverting halves, a load of
 * 2.35 k to ground that is always there. At v (0 .. 1) of the track: 1 k + (1 - v) 10 k above the wiper, v 10 k and the
 * 2.35 k below it */
#define MS_PH_R (4.7e3f * 0.5f)
static inline float ms20_vol_rs(float v) { return 1e3f + (1.f - v) * 10e3f; }
static inline float ms20_vol_rp(float v) { float r = v * 10e3f; return r * MS_PH_R / (r + MS_PH_R); }
/* LINE OUT: a mixer's line input, taken as 10 k, normalled to SIGNAL OUT (a lead in SIGNAL OUT: ms20_nets joins them
 * when nothing is in LINE OUT), so it loads VOLUME's wiper as a lead would. Its channel's gain (the FM-1's, no part of
 * the MS-20): VOLUME at 10 gives 10 / 11 of IC11's output at the FM-1's output, as FLAT-20 has always played it */
/* The ESP's first amplifier (IC7, pins 1-3): SIGNAL LEVEL (VR7, 1 M B) has one end on the input (after R51 2.2 k), the
 * other on the output (through C16), and its wiper on the inverting input; R53 1 M and C17 100 p also from the output
 * to it. Turning it up moves resistance from the input's side to the feedback's: at k (0 .. 1) the input sees
 * R51 + (1 - k) 1 M to the virtual ground, the feedback is k 1 M || R53. Gain 0 at 0, 0.66 at 5, 2.2 at 8, 227 at 10. */
static inline float ms20_esp_rin(float k) { return 2200.f + (1.f - k) * 1e6f; }
static inline float ms20_esp_rf(float k) { return k * 1e6f / (k + 1.f); }
/* ---- The ESP's filters (KLM-129). IC7's output (pin 7) through R55 680 over R56 1 k to ground: 0.595 of it behind
 * R55 || R56, 405 ohms, into LOW CUT, a unity-gain Sallen-Key high-pass on IC6a (pins 1-3, a follower): C12 .033 and
 * C10 .033 in series to pin 3; from between them R52 2 k and a gang of VR6 to IC6a's output, from pin 3 R45 2 k and
 * another gang to ground. Then HIGH CUT, two unity-gain Sallen-Key low-passes: R44 2 k and a gang of VR5, a gang and
 * R42 2 k to IC6b's pin 5 (C9 .015 to ground), C8 .015 from between the gangs to IC6b's output (pin 7, on pin 6); the
 * same again on IC5a (R43, VR5, VR5, R41, C5 to pin 1, C7 to ground). IC5a's output is the band-passed signal (the
 * F-V converter's, through R33 10 k), and through R39 10 k over R40 2.7 k, J17 BAND PASS OUT.
 *  - Each section has equal resistors and equal capacitors (VR5 and VR6 are "100KCx4": four gangs of one pot): a
 *    Sallen-Key with those is critically damped, Q 1/2, two real poles at 1 / (2 pi R C), so HIGH CUT is four of
 *    them: 104 Hz .. 5.3 kHz (R 102 k .. 2 k), -3 dB at 0.435 of that. C5 reads "0.15" on the scan; it is taken as
 *    .015 (A): the other three capacitors of HIGH CUT are .015, the gangs make the sections alike, and the
 *    specification's "100 ~ 5,000 Hz" is the .015's range (0.15 would put the second section at 1.68 kHz with a Q of
 *    1.58, a 4.4 dB peak, at HIGH CUT 10).
 *  - LOW CUT is not quite: R55 || R56 is in series with C12, and the section is
 *    H = k s^2 C^2 R^2 / (s^2 C^2 R (R + Rs) + s C (2 R + Rs) + 1), k = R56 / (R55 + R56), Rs = R55 || R56:
 *    in band (C12, C10 shorted) the divider's 405 ohms work into R45's 2 k + gang, so it passes R / (R + Rs) of k:
 *    -1.6 dB at LOW CUT 10 (R 2 k), -0.03 dB at 0; its poles 2.20 kHz (Q 0.498) .. 47.2 Hz.
 *  - The pots, "C" (the reverse of an "A": ms_taper from the other end): each gang is used as a variable resistor, and
 *    turning the knob up raises the cut, so the part in circuit is 100 k ms_taper(1 - knob) (A: which end is in
 *    circuit, and the gangs alike). The sections are each driven by an op-amp's output and into a follower's input:
 *    none loads another. VR6's other two gangs are the F-V converter's smoothing (10 k + gang, C11 / C6 .056).
 *  - Realisation, trapezoidal and prewarped at each section's w0 (the bilinear transform of the circuit's response,
 *    exact at its corner). LOW CUT is solved node by node with trapezoidal companions for C12 and C10 (conductance
 *    g = C w0 / tan(w0 / 2 fs)), their volts and currents kept, because IC6a can clip: each edge of a clipped preamp's
 *    square is a 16 V step at the divider (2 x 8.04 V), and the high-pass passes it (LOW CUT 0: 0.996 of it; the
 *    worst input inside the rails gives 15 .. 18 V); its output then sits at the rail and pin 3 is solved without the
 *    follower. A HIGH CUT section is exactly (1 + s R C)^-2, whose bilinear transform is two prewarped trapezoidal
 *    one-poles (the same filter as its nodal solve, without the nodal solve's cancellation in single precision); it
 *    cannot clip (its impulse response is positive: nothing out of it exceeds what went in, and IC6a's output is
 *    within the rails). */
#define ESP_R55 680.f
#define ESP_R56 1e3f
#define ESP_KS (ESP_R56 / (ESP_R55 + ESP_R56))     /* 0.595 */
#define ESP_RS (ESP_R55 * ESP_R56 / (ESP_R55 + ESP_R56))   /* 405 ohms */
#define ESP_CL 0.033e-6f                            /* C12, C10 */
#define ESP_CH 0.015e-6f                            /* C8, C9; C5 (A, see above), C7 */
#define ESP_R2K 2e3f                                /* R52, R45; R44, R42; R43, R41 */
#define ESP_VR 100e3f                               /* VR6, VR5: 100 k C, four gangs each */
#define ESP_R37 10e3f                              /* the F-V low-pass (ms20_esp_fv) */
#define ESP_R54 10e3f
#define ESP_CF 0.056e-6f                            /* C11, C6 */
/* a section's companion conductance: C w0 / tan(w0 / 2 fs) */
static inline float ms20_esp_g(float c, float w0) { return c * w0 / ms_tan(w0 * (0.5f / MS_FS)); }
/* the filters' constants for LOW CUT and HIGH CUT at lo, hi (0 .. 1): LOW CUT's resistance r (each side), its
 * capacitors' conductance g, ql, qs (ms20_esp_lc); HIGH CUT's r and its one-poles' k / (1 + k), k = tan(w0 / 2 fs);
 * the F-V low-pass's (ms20_esp_fv, on VR6's other gangs, so LOW CUT's knob) */
static void ms20_esp_filters(ms20_espf_t *f, float lo, float hi)
{
    float r = ESP_R2K + ESP_VR * ms_taper(1.f - lo), g, a, e;
    g = ms20_esp_g(ESP_CL, 1.f / (ESP_CL * ms_exp2(0.5f * ms_log2(r * (r + ESP_RS)))));   /* w0 = 1 / (C sqrt(R (R + Rs))) */
    a = 1.f / (g * r);
    e = 1.f + g * ESP_RS;
    f->lg = g;
    f->lr = r;
    f->lql = 1.f / (e * (1.f + a) / r + g * (1.f + a));   /* the follower working */
    f->lqs = 1.f / (e * (2.f + a) / r + g * (1.f + a));   /* IC6a at a rail */
    f->le = e;
    f->lie = 1.f / e;
    f->lig = 1.f / g;
    f->lir = 1.f / r;
    r = ESP_R2K + ESP_VR * ms_taper(1.f - hi);
    g = ms_tan(0.5f / (MS_FS * r * ESP_CH));            /* w0 = 1 / (R C) */
    f->hr = r;
    f->hk = g / (1.f + g);
    {                                               /* the F-V low-pass: R37 + a gang + the CD4069's channel; a gang + R54 */
        float r1 = f->lr - ESP_R2K + ESP_R37 + eg_ron(15.f), r2 = f->lr - ESP_R2K + ESP_R54, w0, k, q;
        w0 = 1.f / (ESP_CF * ms_exp2(0.5f * ms_log2(r1 * r2)));
        k = ms_tan(w0 * (0.5f / MS_FS)) / (w0 * ESP_CF);   /* each capacitor: s + k i (prewarped at w0) */
        q = k / r1;
        f->fk = k;
        f->fir1 = 1.f / r1;
        f->fr2 = r2;
        f->fql = 1.f / ((r2 + k) * (1.f + q));          /* IC3 following */
        f->fqs = 1.f / ((r2 + k) * (1.f + q) + k);      /* IC3 at a rail */
    }
}
/* LOW CUT, a sample. st: C12's volts (A, R55 / R56's node, less B, between the capacitors) and current, C10's (B less
 * pin 3, P); vg k x IC7's output; g the capacitors' conductance, r R52 + its gang (= R45 + its gang); ql, qs: the
 * reciprocals of P's coefficient with the follower working and with IC6a at a rail (ms20_esp_filters). Node by node: at P,
 * C10's current is P / r, so B - P = u = P / (g r) + h2 / g; at A, (1 + g Rs) i1 = g (vg - B) - h1; at B, i1 = P / r +
 * (B - out) / r. Returns IC6a's output */
static inline float ms20_esp_lc(float *st, float vg, const ms20_espf_t *f)
{
    const float g = f->lg, er = f->lir * f->le;    /* (1 + g Rs) / r */
    float h1 = g * st[0] + st[1], h2 = g * st[2] + st[3], b = h2 * f->lig, c = g * vg - h1 - h2;
    float p = (c - b * er) * f->lql, vo = p, u, i1;
    if (p > KT_VSAT || p < -KT_VSAT) {              /* IC6a at its rail: pin 3 no longer follows it */
        vo = p > 0.f ? KT_VSAT : -KT_VSAT;
        p = (c - (b - vo) * er) * f->lqs;
    }
    u = p * f->lir * f->lig + b;
    i1 = (g * (vg - p - u) - h1) * f->lie;
    st[0] = vg - ESP_RS * i1 - p - u;
    st[1] = i1;
    st[2] = u;
    st[3] = p * f->lir;
    return vo;
}
/* HIGH CUT, one section (IC6b; IC5a), a sample: (1 + s R C)^-2 as two trapezoidal one-poles (st: their states), vi
 * the section's input (an op-amp's output). Returns the follower's output */
static inline float ms20_esp_hc(float *st, float vi, const ms20_espf_t *f)
{
    float v = (vi - st[0]) * f->hk, y = v + st[0];
    st[0] = y + v;
    v = (y - st[1]) * f->hk;
    y = v + st[1];
    st[1] = y + v;
    return y;
}
/* The F-V converter's low-pass (KLM-129): IC4's last inverter (CD4069, pin 12: 0 / 15 V behind its channel, eg_ron(15),
 * 221 ohms) through R37 10 k and a gang of VR6 to X, C11 .056 from X to IC3's output (a TL081 follower, pins 2, 6), a
 * gang and R54 10 k from X to pin 3, C6 .056 to ground: a unity-gain Sallen-Key with equal capacitors, exactly
 * 1 / ((1 + s R1 C) (1 + s R2 C)), R1 = 10 k + gang + 221, R2 = 10 k + gang: 25.8 Hz .. 284 Hz (278 Hz for R1) (LOW CUT 0 .. 10). VR1
 * (10 k B) and R22 4.7 k to -15 V on pins 1 and 5 are the TL081's offset null, trimmed out (A: to zero). IC3 stops at its
 * rail (13.5 V), below the pulses' 15 V when they join: then C11 is on 13.5 V, not on pin 3, solved without the
 * follower. Each capacitor as s + k i (trapezoidal, prewarped at 1 / (C sqrt(R1 R2))), st their s; at pin 3 (P)
 * i2 = (X - P) / R2, at X i1 = (vin - X) / R1 - i2 */
static inline float ms20_esp_fv(float *st, float vin, const ms20_espf_t *f)
{
    const float k = f->fk, q = k * f->fir1;
    float i2 = (st[0] + q * (vin - st[1])) * f->fql, p = st[1] + k * i2, vo = p, x, i1;
    if (p > KT_VSAT || p < -KT_VSAT) {              /* IC3 at its rail */
        vo = p > 0.f ? KT_VSAT : -KT_VSAT;
        i2 = (vo + st[0] + q * vin - st[1] * (1.f + q)) * f->fqs;
        p = st[1] + k * i2;
    }
    x = p + f->fr2 * i2;
    i1 = (vin - x) * f->fir1 - i2;
    st[0] = x - vo + k * i1;
    st[1] = p + k * i2;
    return vo;
}
/* The envelope follower (KLM-129): IC7's output through D4 (1S1555) and R48 1 k into C1 1 uF, R3 22 k across it; IC1a
 * (pins 1-3, R4 100 k / R2 100 k: x 2) reads it. C1 charges through D4 at the current it carries (ms_d1555) and
 * R48, and lets go through R3 alone (22 ms). A sample: C1 as a trapezoidal companion (2 C fs, h) in parallel with R3
 * is vt = h rt behind rt = 1 / (2 C fs + 1 / R3); D4 and R48 + rt across a - vt (ms_d1555w, from D4's last volts). st:
 * C1's volts and current, D4's volts (0: off). Returns C1's volts. A step of 10 V from rest: D4 at 9.4 mA, 0.67 V, at
 * first, 0.41 mA, 0.53 V, settled at 9.06 V; 63 % of that in 0.96 ms ((R48 || R3 + D4's dynamic resistance) C1, growing as the current falls). Let go, 22 ms. A 50 Hz
 * tone of 10 V: C1 tops up to 8.66 V at each peak and sags 4.36 V between (ENV OUT carries half of that ripple). The top: IC7 at 13.5 V
 * held, C1 at (13.5 - 0.54) x 22 / 23 = 12.4 V (D4 at 0.56 mA), IC1a at its rail from C1's 6.75 V: ENV OUT's top is
 * 6.75 V (the specification says 0 ~ +5 V) */
#define ESP_R48 1e3f
#define ESP_R3 22e3f
#define ESP_C1 1e-6f
static inline float ms20_esp_env(float *st, float a)
{
    const float gc = 2.f * ESP_C1 * MS_FS, rt = 1.f / (gc + 1.f / ESP_R3), ir = 1.f / (ESP_R48 + rt);
    float h = gc * st[0] + st[1], vt = h * rt, d = a - vt, i = 0.f, v, x = 0.f;
    if (d > 0.f) {
        x = ms_d1555w(d, ESP_R48 + rt, st[2]);      /* (D4's volts: st[2] the last, 0 while it was off) */
        i = (d - x) * ir;
    }
    st[2] = x;
    v = vt + rt * i;
    st[1] = gc * v - h;
    st[0] = v;
    return v;
}
/* ---- The ESP's outputs. AMP OUT (J9): IC7's output through R47 22 k over R46 2.7 k, 0.1093 behind 2.40 k. BAND PASS
 * OUT (J17): IC5a's through R39 10 k over R40 2.7 k, 0.2126 behind 2.13 k. ENV OUT (J29): IC1a's through R11 2.7 k over
 * R35 2.7 k, half, behind 1.35 k.
 * TRIG OUT (J30): IC1b (pins 5-7, 1/2 4558) compares the envelope (IC1a's output, on pin 6) with THRESHOLD: VR3 10 k
 * (the parts list's "Printed 10KB": linear) between R20 680 from +15 V and R1 820 to ground, its wiper through R21
 * 3.3 k to pin 5, and R19 100 k from pin 7 to pin 5. At w of the track the wiper is 15 (820 + w 10 k) / 11.5 k
 * (1.07 .. 14.11 V) behind (820 + w 10 k) || (680 + (1 - w) 10 k), so pin 5 is (vw R19 + vo rt) / (R19 + rt), rt
 * R21 + that: the turns move with the output, up at 1.56 V and back at 0.50 V with THRESHOLD at 0, 7.94 / 6.36 V at 5,
 * 14.09 / 13.07 V at 10 (past the envelope's 13.5 V: never). Pin 7 high (the envelope under the threshold) is TRIG OUT
 * high: 13.5 V through D1 (1S1555) and R9 4.3 k over R34 2.7 k, 4.98 V behind 1.66 k open (D1 at 1.84 mA, 0.594 V;
 * solved with whatever is patched, ms20_render); pin 7 low, D1 is off and TRIG OUT is R34 alone, 0 V behind 2.7 k. The
 * output slews (KT_SLEW). The TRIG lamp (the LED and R8 4.7 k from +15 V to pin 7) is lit while pin 7 is low; with pin
 * 7 high it has 1.5 V across it and R8, under the LED's knee: no current.
 * PEAK: TR5 (2SC1685) with its base on R5 100 k from IC1a's output and R6 150 k to -15 V, R7 2.7 k and the LED in its
 * collector: the base is 0.6 env - 6 V (60 k), and TR5 conducts from Vbe 0.65 V (KT_VBE), 11.08 V of envelope. */
#define ESP_R9 4.3e3f
#define ESP_R34 2.7e3f
#define ESP_K34 (ESP_R34 / (ESP_R9 + ESP_R34))
#define ESP_R19 100e3f
#define ESP_PEAK ((KT_VBE + 15.f * 100e3f / 250e3f) * 250e3f / 150e3f)   /* R5, R6: 11.08 V */
/* THRESHOLD at w (0 .. 1): IC1b's pin 5 is *vw + *kw x pin 7 */
static void ms20_esp_thr(float w, float *vw, float *kw)
{
    float lo = 820.f + w * 10e3f, hi = 11500.f - lo, rt = 3.3e3f + lo * hi * (1.f / 11500.f);   /* R1 + VR3's lower part; R20 + its upper */
    *vw = 15.f * lo * (1.f / 11500.f) * ESP_R19 / (ESP_R19 + rt);
    *kw = rt / (ESP_R19 + rt);
}
#define MS_LINE_R 10e3f
#define MS_LINE_RL10 (1.f / (1.f / 10e3f + 1.f / MS_PH_R + 1.f / MS_LINE_R))   /* below the wiper at 10, with the lead */
#define MS_LINE_GAIN ((10.f / 11.f) * (1e3f + MS_LINE_RL10) / MS_LINE_RL10)
static const float MS_TERM[MS_NDST][2] = {          /* volts, ohms */
    [DST_TOTAL] = {0.f, 100e3f},                    /* R72 */
    [DST_FREQ] = {0.f, 100e3f},                     /* EG1 / EXT, 100 k A (ms20_rterm: with its knob) */
    [DST_VCO_CV] = {0.27f, 393e3f},                 /* the SCALE ladder (~400 k) to IC3's virtual ground; R207 22 M to +15 V */
    [DST_VCO2_CV] = {0.27f, 393e3f},                /* (VCO 2's ladder, the same; R205 / R206) */
    [DST_EXT_IN] = {0.f, 50e3f},                    /* R90 100 k, R75 100 k to IC8's virtual ground */
    [DST_HP_CUT] = {0.f, 100e3f}, [DST_LP_CUT] = {0.f, 100e3f},   /* EG2 / EXT, 100 k A (ms20_rterm: with its knob) */
    [DST_GAIN] = {0.f, 0.f},                        /* none: J22's tip goes only to D22's anode (R122 is behind it, on node B); D22 is solved in ms20_render */
    [DST_TRIG] = {15.f, 220e3f},                    /* R193, up (ms20_rterm: with R158 too, EG1 TRIG IN empty) */
    [DST_EG1_TRIG] = {15.f, 220e3f},                /* R158, up */
    [DST_SH_IN] = {0.f, 100e3f},                    /* R10 */
    [DST_SH_CLOCK] = {4.69f, 68.75e3f},             /* R38 220 k up, R13 100 k down */
    [DST_MVCA_IN] = {0.f, 100e3f},                  /* R17 to IC3's virtual ground */
    [DST_MVCA_CTL] = {0.f, 110e3f},                 /* R22 10 k, R25 100 k */
    [DST_ESP_IN] = {0.f, 1.0022e6f},                /* R51 2.2 k and SIGNAL LEVEL at 0 (ms20_rterm: with its knob) */
    [DST_LINE_OUT] = {0.f, MS_LINE_R},              /* (not on an MS-20: a mixer's line input) */
};

static inline float ms20_knob01(const ms20_patch_t *pt, uint32_t k) { return (float)ms20_knob(pt, k) * (1.f / (float)MS_KNOB_MAX); }
/* An output's resistance where a knob, the wheel or a diode sets it (MS_ROUT has the rest). SIGNAL OUT: see MS_PH_R.
 * KBD TRIG OUT: d11, IC18 high, D11 conducting (R82 || R81, 1.66 k), or not (D11 off: R81 2.7 k alone; see KT_VSAT).
 * MG OUT (rectangle): d14, IC15a high, D14 conducting (R145 || R146, 1.66 k), or not (R146 2.7 k alone; see MG_C22).
 * ESP TRIG OUT: d1, IC1b high, D1 conducting (R9 || R34, 1.66 k), or not (R34 2.7 k alone; see ESP_R9).
 * F-V CV OUT: R36 470 from IC3 to CV ADJUST's top, VR4 10 k A, R38 1 k under it; the wiper sees both sides: 451 ohms
 * at 10, 913 at 0, 2.9 k between. WHEEL: a 10 k B pot from +15 V to -15 V with its middle tap on ground (the
 * KLM-128's CONTROL WHEEL); the wiper is on one half, u = |V| / 15 of the way from the tap: 5 k u (1 - u), so 0 at
 * rest (the tap itself: taken as a contact, 1 ohm, as the momentary switch is) and 1.11 k at +-5 V */
static float ms20_rout(uint32_t i, const ms20_patch_t *pt, float wheel_v, uint32_t d11, uint32_t d14, uint32_t d1)
{
    if (i == SRC_ESP_TRIG)                          /* J30: R9 || R34 through D1, or R34 alone with D1 off */
        return d1 ? ESP_R9 * ESP_K34 : ESP_R34;
    if (i == SRC_MG_RECT)                           /* J7: R145 || R146 through D14, or R146 alone with D14 off */
        return d14 ? MG_R145 * MG_K146 : MG_R146;
    if (i == SRC_KBD_TRIG)                          /* TRIG OUT: R82 4.3 k || R81 2.7 k through D11, or R81 alone with D11 off */
        return d11 ? KT_R82 * KT_R81 / (KT_R82 + KT_R81) : KT_R81;
    if (i == SRC_ESP_FV) {
        float x = 10e3f * ms_taper(ms20_knob01(pt, P_ESP_CV));
        return (470.f + 10e3f - x) * (1e3f + x) * (1.f / 11470.f);
    }
    if (i == SRC_WHEEL) {
        float u = (wheel_v < 0.f ? -wheel_v : wheel_v) * (1.f / 15.f), r = 5e3f * u * (1.f - u);
        return r > 1.f ? r : 1.f;
    }
    if (i == SRC_SIGNAL) {                          /* VOLUME's wiper: what is above it || what is below (0 at 0: 1 ohm) */
        float v = ms20_knob01(pt, P_VOLUME), a = ms20_vol_rs(v), b = ms20_vol_rp(v), r = a * b / (a + b);
        return r > 1.f ? r : 1.f;
    }
    return MS_ROUT[i];
}
/* An input's resistance to its bias where a knob sets it (MS_TERM has the rest). ESP SIGNAL IN: ms20_esp_rin. FREQ
 * and the filters' CUTOFF FREQ inputs: the jack is the top of a 100 k A pot (EG1 / EXT, EG2 / EXT) whose wiper is
 * loaded as ms_amount has it (100 k; 108.1 k): at a of the track, 100 k ((1 - a) + a L / (a + L)), 100 k at 0 down to
 * 50 k (FREQ) or 52 k (the filters) at 10 */
static float ms20_rterm(uint32_t d, const ms20_patch_t *pt)
{
    float a, l;
    if (d == DST_TRIG) {                            /* EG1 TRIG IN's switch hangs EG1's input (R158 220 k up) on TRIG IN's tip */
        uint32_t i, j = MS_JACK_IN(DST_EG1_TRIG);
        for (i = 0; i < MS_NCABLE; i++)
            if (pt->cable[i][0] == j || pt->cable[i][1] == j)
                return MS_TERM[d][1];               /* a plug in EG1 TRIG IN: R193 alone */
        return MS_TERM[d][1] * 0.5f;                /* R193 || R158: 110 k */
    }
    if (d == DST_ESP_IN) return ms20_esp_rin(ms20_knob01(pt, P_ESP_LEVEL));
    if (d == DST_FREQ) a = ms_taper(ms20_knob01(pt, P_FM_EG)), l = 1.f;
    else if (d == DST_HP_CUT) a = ms_taper(ms20_knob01(pt, P_HP_EG)), l = 1.081f;
    else if (d == DST_LP_CUT) a = ms_taper(ms20_knob01(pt, P_LP_EG)), l = 1.081f;
    else return MS_TERM[d][1];
    return 100e3f * ((1.f - a) + a * l / (a + l));
}

static const uint8_t MS_DSRC[3] = {SRC_KBD_TRIG, SRC_MG_RECT, SRC_ESP_TRIG};   /* the diode outputs: D11, D14, D1 */
/* the sets with every diode off (D11, D14, D1: ms20_nsw_t), and in sw what it takes to sum a set again (ms20_nets_row) */
static void ms20_nets(ms20_nets_t *nt, ms20_nsw_t *sw, const ms20_patch_t *pt, uint32_t btn, float wheel_v)
{
    uint8_t root[MS_NJACK], used[MS_NJACK], id[MS_NJACK];
    uint32_t i, j;
    for (i = 0; i < MS_NJACK; i++) { root[i] = (uint8_t)i; used[i] = 0; id[i] = 255; sw->jnet[i] = 255; }
    for (i = 0; i < MS_NDST; i++) nt->plug[i] = 0;
    for (i = 0; i < MS_NSRC; i++) nt->onet[i] = 255;
    nt->nnet = 0;
    for (i = 0; i < MS_NCABLE; i++) {               /* union the cables' ends */
        uint32_t a = pt->cable[i][0], b = pt->cable[i][1];
        if (a >= MS_NJACK || b >= MS_NJACK) continue;
        if (a) used[a] = 1;
        if (b) used[b] = 1;
        if (a && b) {
            while (root[a] != a) a = root[a];
            while (root[b] != b) b = root[b];
            if (a != b) root[b] = (uint8_t)a;
        }
    }
    {                                               /* LINE OUT's normal: nothing in it, the mixer's lead is in SIGNAL OUT */
        uint32_t a = MS_JACK_OUT(SRC_SIGNAL), b = MS_JACK_IN(DST_LINE_OUT);
        if (!used[b]) {
            used[a] = used[b] = 1;
            while (root[a] != a) a = root[a];
            root[b] = (uint8_t)a;
        }
    }
    {                                               /* TOTAL's normal (J4): nothing in it, its tip is J3's (R72 on the MG's triangle) */
        uint32_t a = MS_JACK_OUT(SRC_MG_TRI), b = MS_JACK_IN(DST_TOTAL);
        if (!used[b]) {
            used[a] = used[b] = 1;
            while (root[a] != a) a = root[a];
            root[b] = (uint8_t)a;
        }
    }
    for (i = 1; i < MS_NJACK; i++) {                /* each set: its conductances and the voltages behind them */
        uint32_t r = i, k;
        float g;
        if (!used[i]) continue;
        while (root[r] != r) r = root[r];
        if (id[r] == 255) {
            if (nt->nnet >= MS_NCABLE * 2 + 1u) continue;
            id[r] = nt->nnet++;
            nt->nout[id[r]] = 0;
            nt->c[id[r]] = 0.f;
            nt->w[id[r]][0] = 0.f;                  /* (w[k][0] holds the set's total conductance until the end) */
        }
        k = id[r];
        if (i < MS_NSRC) {                          /* an output */
            if (i == SRC_BUTTON) {                  /* the momentary switch: a contact to ground, or nothing */
                sw->jnet[i] = (uint8_t)k;
                if (btn) nt->w[k][0] += 1.f;           /* (1 ohm to 0 V: c gains nothing) */
            } else if (nt->nout[k] < MS_NCABLE * 2 - 1u) {
                nt->onet[i] = (uint8_t)k;
                g = 1.f / ms20_rout(i, pt, wheel_v, 0u, 0u, 0u);
                sw->jnet[i] = (uint8_t)k;
                sw->g[i] = g;
                nt->out[k][1u + nt->nout[k]] = (uint8_t)i;
                nt->w[k][1u + nt->nout[k]] = g;
                nt->nout[k]++;
                nt->w[k][0] += g;
            }
        } else {                                    /* an input: its pull-up or pull-down */
            uint32_t d = i - (MS_NSRC - 1u);
            g = ms20_rterm(d, pt);
            g = g > 0.f ? 1.f / g : 0.f;            /* (0 ohms in MS_TERM: no termination) */
            sw->jnet[i] = (uint8_t)k;
            sw->g[i] = g;
            nt->c[k] += MS_TERM[d][0] * g;
            nt->w[k][0] += g;
            nt->plug[d] = 1;
            nt->net[d] = (uint8_t)k;
        }
    }
    nt->npl = 0;
    for (i = 1; i < MS_NDST; i++) if (nt->plug[i]) nt->pl[nt->npl++] = (uint8_t)i;
    for (i = 0; i < 3u; i++)                        /* the diode outputs in a set, their diode on */
        if (nt->onet[MS_DSRC[i]] != 255u) sw->gd[i] = 1.f / ms20_rout(MS_DSRC[i], pt, wheel_v, 1u, 1u, 1u);
    for (i = 0; i < nt->nnet; i++) {                /* divide through by the set's conductance */
        float gs = nt->w[i][0], inv = gs > 0.f ? 1.f / gs : 0.f;
        sw->cr[i] = nt->c[i];
        nt->c[i] *= inv;
        for (j = 1; j <= nt->nout[i]; j++) nt->w[i][j] *= inv;
    }
}
/* set k with the diodes in state d (bits 1 D11, 2 D14, 4 D1): its constant part *c and its w[], summed as ms20_nets
 * sums them (the jacks in order: the same numbers, the same result) */
static void ms20_nets_row(const ms20_nets_t *nt, const ms20_nsw_t *sw, uint32_t k, uint32_t btn, uint32_t d, float *c, float *w)
{
    uint32_t i, n, q = 1;
    float gs = 0.f, inv, g;
    for (i = 1; i < MS_NJACK; i++) {
        if (sw->jnet[i] != k) continue;
        if (i == SRC_BUTTON) { if (btn) gs += 1.f; continue; }
        g = sw->g[i];
        for (n = 0; n < 3u; n++) if (i == MS_DSRC[n] && (d >> n & 1u)) g = sw->gd[n];
        if (i < MS_NSRC) w[q++] = g;
        gs += g;
    }
    inv = gs > 0.f ? 1.f / gs : 0.f;
    *c = sw->cr[k] * inv;
    w[0] = gs;
    for (q = 1; q <= nt->nout[k]; q++) w[q] *= inv;
}
/* the diodes' state d into the sets the render uses: their sets' rows for it (a copy, whatever the patch), and their
 * solves (ms20_dout) no longer good: the set's shares are another's */
static void ms20_nets_sel(ms20_t *s, uint32_t d)
{
    ms20_nets_t *nt = &s->nets;
    ms20_nsw_t *sw = &s->nsw;
    uint32_t j, q;
    d &= sw->mask;                                  /* (a diode whose jack is empty is in no set: its state is no matter) */
    if (d == sw->cur) return;
    sw->cur = (uint8_t)d;
    sw->dok &= (uint8_t)~sw->mask;
    for (j = 0; j < sw->nrow; j++) {
        uint32_t m = sw->row[j];
        nt->c[m] = sw->c[d][j];
        for (q = 0; q <= nt->nout[m]; q++) nt->w[m][q] = sw->w[d][j][q];
    }
}
/* the sets for the patch: made again when what they depend on is not what they were made from (a cable; a knob that
 * sets a jack's resistance, ms20_rout and ms20_rterm; the momentary switch or the wheel, in a set), each patched diode
 * output's sets with them, for every state; then the diodes' state d */
static void ms20_nets_mk(ms20_t *s, const ms20_patch_t *pt, uint32_t btn, float wheel_v, uint32_t d)
{
    static const uint8_t K[6] = {P_ESP_CV, P_VOLUME, P_ESP_LEVEL, P_FM_EG, P_HP_EG, P_LP_EG};
    ms20_nets_t *nt = &s->nets;
    ms20_nsw_t *sw = &s->nsw;
    union { float f; uint32_t u; } wb;
    uint32_t i, j, q, same = sw->ok;
    wb.f = wheel_v;
    for (i = 0; i < MS_NCABLE && same; i++) same = sw->cable[i][0] == pt->cable[i][0] && sw->cable[i][1] == pt->cable[i][1];
    for (i = 0; i < 6u && same; i++) same = sw->kp[i] == pt->p[K[i]] && sw->kf[i] == pt->f[K[i]];
    if (same && sw->jnet[SRC_BUTTON] != 255u) same = sw->btn == (btn != 0u);
    if (same && sw->jnet[SRC_WHEEL] != 255u) same = sw->wheel == wb.u;
    if (!same) {
        ms20_nets(nt, sw, pt, btn, wheel_v);
        for (i = 0; i < MS_NCABLE; i++) { sw->cable[i][0] = pt->cable[i][0]; sw->cable[i][1] = pt->cable[i][1]; }
        for (i = 0; i < 6u; i++) { sw->kp[i] = pt->p[K[i]]; sw->kf[i] = pt->f[K[i]]; }
        sw->btn = (uint8_t)(btn != 0u);
        sw->wheel = wb.u;
        sw->mask = sw->nrow = 0;
        for (i = 0; i < 3u; i++) {                  /* the patched diode outputs, their sets, where they are in them */
            uint32_t m = nt->onet[MS_DSRC[i]];
            sw->dnet[i] = (uint8_t)m;
            if (m == 255u) continue;
            sw->mask |= (uint8_t)(1u << i);
            for (j = 0; j < sw->nrow && sw->row[j] != m; j++) ;
            if (j == sw->nrow) sw->row[sw->nrow++] = (uint8_t)m;
            sw->drow[i] = (uint8_t)j;
            for (q = 1; nt->out[m][q] != MS_DSRC[i]; q++) ;
            sw->dq[i] = (uint8_t)q;
        }
        for (i = 0; i < 8u; i++) {                  /* each state of them: their sets' rows, each one's share */
            if (i & ~(uint32_t)sw->mask) continue;
            for (j = 0; j < sw->nrow; j++) ms20_nets_row(nt, sw, sw->row[j], btn, i, &sw->c[i][j], sw->w[i][j]);
            for (j = 0; j < 3u; j++) if (sw->mask >> j & 1u) sw->dw[i][j] = sw->w[i][sw->drow[j]][sw->dq[j]];
        }
        sw->ok = 1;
        sw->cur = 255;                              /* (nt has every diode off: ms20_nets_sel puts the state's rows in) */
        sw->dok = 0;
    }
    ms20_nets_sel(s, d);
}

/* an input's voltage: what its cable's jacks settle at, or `normal` (what the jack's switch connects) with no plug in it */
#define MS_IN(d, normal) (nets->plug[d] ? s->jv[d] : (normal))
/* a trigger input: on while its voltage is under MS_VTRIG, 2.594 V (D31, D27, R187 100 k / R186 33 k into Q22's base) */
#define MS_TRIG(d, normal) (nets->plug[d] ? s->jv[d] < MS_VTRIG : (normal))

/* What a VCO does with no control voltage. R203 220 k / R201 1 k off +15 V into R202 10 M (VCO 2: R205, R204, R206)
 * put 6.79 nA into the integrator whatever the keyboard says. The adjustment procedure (7-2) trims each VCO at 8' with
 * two screws: the high one sets the gain (VR1, VR6: the exponential pair's bias), the low one is the TL081's offset null
 * (VR2, VR5), which puts the summing node at d = 6.79 nA / (1 / R8' + 1 / 10 M): the trickle cancels at 8' exactly. At
 * the other footages it does not: in volts on the CV, R x 6.79 nA - d (1 + R / 10 M), R the SCALE resistance
 * (800 k / 2^n; n8: the position that is 8'). VCO 1 at 32': +4.0 mV, its lowest C 7 cents sharp (the procedure allows
 * 10 off 8'); with no key yet (0 V) it creeps at 0.13 Hz there and stands at 8'. */
static inline float ms20_voff(uint32_t n, uint32_t n8)
{
    const float i0 = 15.f * 1e3f / 221e3f / 10e6f, r = 800e3f / (float)(1u << n), r8 = 800e3f / (float)(1u << n8);
    const float d = i0 / (1.f / r8 + 1e-7f);
    return r * i0 - d * (1.f + r * 1e-7f);
}

/* A diode output (KBD TRIG OUT: IC18, D11, R82, R81; MG OUT's rectangle: IC15a, D14, R145, R146; ESP TRIG OUT: IC1b,
 * D1, R9, R34; n its place in MS_DSRC): an op-amp's vo through
 * a 1S1555 and rd, over rg to ground (k = rg / (rd + rg)), the jack on their node, solved with the set it is in (its
 * voltage j0 without the jack, the jack's share w of its conductance): J = j0 + w k (vo - x), so the diode carries
 * (vo - x - J) / rd = (A - x) / r, r = rd / (1 - w k), A = vo - j0 / (1 - w k). Sets the output's volts and the set's.
 * The answer depends on vo and j0 alone while the sets stay as they are (w, r): with the same two (bit for bit) it is
 * the last one, not solved again. An empty jack is j0 0, w 1: with the op-amp at its rail (KT_VSAT; the MG's IC15a
 * always) the diode is solved once, not every sample (ms20_nsw_t). That check is inline where it is made (three
 * places, every sample: a call costs more than it), the solve (ms20_dsolve) not */
static void ms20_dsolve(ms20_nsw_t *sw, uint32_t n, float vo, float j0, float w, float rd, float k)
{
    float r = rd / (1.f - w * k), a = vo - j0 * r * (1.f / rd), x;
    union { float f; uint32_t u; } bv, bj;
    x = a > 0.f ? ms_d1555(a, r) : a;               /* (a <= 0: something holds the jack over it; the diode carries nothing) */
    sw->dsv[n] = (vo - x) * k;
    bv.f = vo;
    bj.f = j0;
    sw->dvo[n] = bv.u;
    sw->dj0[n] = bj.u;
    sw->dok |= (uint8_t)(1u << n);
}
static inline __attribute__((always_inline)) void ms20_dout(ms20_t *s, float *nv, uint32_t n, float vo, float rd, float k)
{
    ms20_nsw_t *sw = &s->nsw;
    uint32_t m = sw->dnet[n], src = MS_DSRC[n];
    float w = 1.f, j0 = 0.f;
    union { float f; uint32_t u; } bv, bj;
    if (m != 255u) {
        w = sw->dw[sw->cur][n];
        j0 = nv[m];
    }
    bv.f = vo;
    bj.f = j0;
    if (!(sw->dok >> n & 1u) || bv.u != sw->dvo[n] || bj.u != sw->dj0[n])
        ms20_dsolve(sw, n, vo, j0, w, rd, k);       /* (the solve, out of line: the answer as it was, inline) */
    s->sv[src] = sw->dsv[n];
    if (m != 255u) nv[m] += w * s->sv[src];
}

/* the ESP at rest, as it is with nothing in it for longer than its slowest capacitor: everything discharged, IC1b high */
static void ms20_esp_rest(ms20_t *s)
{
    uint32_t i;
    s->esp_v1 = s->esp_c = s->esp_e[0] = s->esp_e[1] = s->esp_e[2] = s->esp_fv[0] = s->esp_fv[1] = s->esp_t = s->esp_b = 0.f;
    for (i = 0; i < 4u; i++) s->esp_lc[i] = 0.f;
    for (i = 0; i < 4u; i++) s->esp_hc[i] = 0.f;
    s->esp_ic1 = KT_VSAT;
    s->esp_gate = s->esp_pk = s->esp_pos = 0;
}

/* n mono samples at 44.1 kHz into out: what reaches the mixer, LINE OUT (SIGNAL OUT unless a plug is in it), / MS_VFS */
static void ms20_render(ms20_t *s, const ms20_patch_t *pt, const ms20_ctl_t *ctl, float *out, uint32_t n)
{
    /* the half-band decimator: 23 taps (Kaiser 7), -0.3 dB at 16 kHz, -50 dB from 30 kHz (what folds below 14 kHz) */
    static const float HB[6] = {0.3098484f, -0.0830214f, 0.0314702f, -0.0105175f, 0.0024218f, -0.0001716f};
    ms20_nets_t *const nets = &s->nets;
    float *sm = s->sm;
    float kbd, porta, r_e1a, r_e1r, r_e2a, r_e2d, r_e2r, e1_ga, e1_rp, e1_g, e2_rd, e2_gd, e2_go, e2_gc, sus, sus_r, k_freq, k_mvca, k_vcf, mg_su, mg_sd, be_hp, be_lp, pw_v, vol, vol_k;
    float c1, c2, e2f, hp_base, lp_base, a_fm_mg, a_fm_eg, a_hp_mg, a_hp_eg, a_lp_mg, a_lp_eg, lv1, lv2, rs1, rs2, sc = 0.f, sc2 = 0.f, voff1, voff2;
    const ms20_espf_t *const espf = &s->espf;
    eg_dlin_t e1_dl, e2_dl;
    float e2_kw;
    float esp_g, esp_k17, esp_vw, esp_kw, esp_adj, wheel_v = (float)ctl->wheel * (5.f / 127.f);
    uint32_t i, w1 = pt->p[P_V1WAVE] >> 5, w2 = pt->p[P_V2WAVE] >> 5, pw, esp_on, kgate = ctl->gate, btn = ctl->button;
    uint32_t ph1 = s->ph1, ph2 = s->ph2, d11 = s->kt18 > 0.f, d14 = !s->mg_up, d1 = s->esp_ic1 > 0.f;
    /* C17's step a sample (see KT_VSAT): it sees R85 to IC13 and R84 + R83 to IC18, so e^(-1 / (fs C17 (R85 || 11 M))) */
    const float kt_e = ms_exp2(-1.442695f / (MS_FS * KT_C17 * (KT_R85 * (KT_R84 + KT_R83) / (KT_R85 + KT_R84 + KT_R83))));

    ms20_nets_mk(s, pt, btn, wheel_v, d11 | d14 << 1 | d1 << 2);   /* (the sets: made again only if the patch has changed) */
    kbd = (float)n * (1.f / 900.f);                 /* the knobs glide to their places in some 20 ms (a detent is a step otherwise) */
    if (kbd > 1.f)
        kbd = 1.f;
    for (i = 0; i < MS_NPARAM; i++) {
        float want = (float)ms20_knob(pt, i) * (1.f / (float)MS_KNOB_MAX);   /* (f 0: exactly p / 127, as ever) */
        sm[i] = s->ok ? sm[i] + (want - sm[i]) * kbd : want;
    }

    /* The keyboard: a ladder of 1 % resistors, a semitone a step, so its voltage is proportional to the frequency.
     * 1 V at the lowest C (C3 at 8'), 8 V at the highest (the specifications; the adjustment procedure halves it an
     * octave down). MIDI note 48 is that lowest C. */
    kbd = ms_exp2(((float)ctl->note * (1.f / 256.f) - 48.f) * (1.f / 12.f));
    s->ok = 1;
    porta = ms_rc(sm[P_PORTA], 2e6f, 680.f, 0.22e-6f);   /* VR10 2 M A + R30 680 into C6 0.22 uF: up to 0.44 s */

    /* The envelope generators (see EG_VTH), their pots and switches for the block. EG1: ATTACK VR28 and the N-channel
     * (gate +15 V, source near ground); RELEASE VR29, R159 / R160's 667 ohms and the P-channel (its source at 10 V). */
    r_e1a = ms_rc(sm[P_E1_ATK], 2e6f, eg_ron(15.f), EG_C38);
    r_e1r = ms_rc(sm[P_E1_REL], 2e6f, 1e3f * 2e3f / 3e3f + eg_ron(10.f), EG_C38);
    e1_ga = 1.f / (EG_R155 + ms_taper(sm[P_E1_DELAY]) * 2e6f);   /* R155 + VR27: C39's way up (a conductance) */
    e1_rp = 1.f / (e1_ga + 1.f / EG_R194 + 1.f / EG_R11M);          /* ... and Y's resistance then */
    e1_g = 1.f / EG_R194 + 1.f / (ms_taper(sm[P_E1_DELAY]) * 2e6f + 1.f) + 1.f / EG_R11M;   /* Y's conductance with X down (+1 ohm: a guard, Q20's Vce is a few) */
    e1_dl = eg_dlin(e1_g);
    /* EG2: ATTACK VR33 from 8.87 V behind 278 ohms and the P-channel (source at 8.87 V); RELEASE VR30 and an
     * N-channel. SUSTAIN's wiper (VR31 10 k B, s of the track below it) behind what is above it (R169 4.3 k from +15 V,
     * R168 2.7 k, the track over it) and below it, loaded by R171 + R172: sus volts behind sus_r. DECAY: VR32, R178 1 k,
     * two N-channels (sources near sus) and the wiper's own sus_r. */
    r_e2a = ms_rc(sm[P_E2_ATK], 2e6f, EG_RA + eg_ron(EG_VA), EG_C40);
    r_e2r = ms_rc(sm[P_E2_REL], 1e6f, eg_ron(15.f), EG_C40);
    {
        const float r1 = 4.3e3f * 2.7e3f / 7e3f, v1 = 15.f * 2.7e3f / 7e3f;   /* R169, R168 */
        float lo = sm[P_E2_SUS] * 10e3f, vt = v1 * lo / (r1 + 10e3f), rt = (r1 + 10e3f - lo) * lo / (r1 + 10e3f);
        sus = vt * 200e3f / (200e3f + rt);
        sus_r = rt * 200e3f / (200e3f + rt);
        e2_rd = 1e3f + ms_taper(sm[P_E2_DEC]) * 1e6f + 2.f * eg_ron(15.f - sus);
        r_e2d = 1.f / (1.f + (e2_rd + sus_r) * EG_C40 * MS_FS);
        e2_kw = sus_r / (sus_r + e2_rd);            /* (the decay current's share across sus_r) */
    }
    e2_gd = ms_taper(sm[P_E2_HOLD]) * 2e6f + 1.f;        /* VR34 (+1 ohm: a guard, with D30 across it at 0) */
    e2_go = 1.f / eg_ron(15.f);                          /* IC23's output channel (pin 2), a conductance */
    e2_gc = 1.f / (e2_gd + 1.f / e2_go);                 /* C42's way up: VR34 and the channel */
    e2_gd = 1.f / e2_gd + e2_go;                         /* ... and down, the node between VR34 || D30 and the channel */
    e2_dl = eg_dlin(e2_gd);
    /* The EGs' normals as their inputs load them: EG1 to FREQ (R1 / R2, 667 ohms, into the top of EG1 / EXT), EG1 to
     * CONTROL INPUT (R20 / R21, 6.67 k), EG2 TO VCF (R161 1 k into the EG2 / EXT pots of the filters whose jacks are empty) */
    k_freq = ms20_rterm(DST_FREQ, pt);
    k_freq = k_freq / (k_freq + EG_R1VCO);
    k_mvca = MS_TERM[DST_MVCA_CTL][1] / (MS_TERM[DST_MVCA_CTL][1] + EG_RMVCA);
    {
        float g = (nets->plug[DST_HP_CUT] ? 0.f : 1.f / ms20_rterm(DST_HP_CUT, pt)) + (nets->plug[DST_LP_CUT] ? 0.f : 1.f / ms20_rterm(DST_LP_CUT, pt));
        k_vcf = 1.f / (1.f + EG_R161 * g);
    }

    /* The modulation generator (see MG_C22): C22's current in each half, through FREQUENCY's divider (VR25 between
     * R147 and R148, off IC15a's +-13.5 V), R154, the conducting FET (Q17 rising, Q18 falling) with its gate's current
     * (R151 / R153), and its part of WAVE FORM (VR26). 0.092 .. 20.07 Hz at WAVE FORM 5. */
    if (sm[P_MG_RATE] != s->blk_k[0] || sm[P_MG_WAVE] != s->blk_k[1]) {   /* (the knobs as they were: the same steps) */
        const float rt = MG_R147 + MG_VR25 + MG_R148;
        float p = sm[P_MG_RATE], w = sm[P_MG_WAVE];
        float lo = MG_R148 + p * MG_VR25, hi = MG_R147 + (1.f - p) * MG_VR25;
        float vth = KT_VSAT * lo / rt, rs = MG_R154 + lo * hi / rt;
        s->blk_k[0] = p;
        s->blk_k[1] = w;
        s->blk_v[0] = ms20_mg_i(vth, rs, w * MG_VR26, 1u) * (1.f / (MG_C22 * MS_FS));          /* volts a sample, rising */
        s->blk_v[1] = ms20_mg_i(vth, rs, (1.f - w) * MG_VR26, 0u) * (1.f / (MG_C22 * MS_FS));
    }
    mg_su = s->blk_v[0];
    mg_sd = s->blk_v[1];

    be_hp = ms20_peak(sm[P_HP_PEAK]);
    be_lp = ms20_peak(sm[P_LP_PEAK]);
    /* PW: the comparator's threshold, from 0 V to the top of VR9 (1 M B under R10 300 k from +15 V, R11 100 k across):
     * 3.49 V of the sawtooth's 3.75. Half the cycle down to a sliver of 3.5 % */
    pw_v = 0.5f + sm[P_V1PW] * (3.49f / 7.5f);
    pw = (uint32_t)(pw_v * 4294967040.f);
    {                                               /* VOLUME (MS_PH_R): C33's far side to the open wiper; C33 through R119 and the track above */
        float a = ms20_vol_rs(sm[P_VOLUME]), b = ms20_vol_rp(sm[P_VOLUME]);
        vol = b / (a + b);
        vol_k = 1.f / (a * 1e-6f * MS_FS);
    }

    /* A VCO's frequency is its control voltage through the SCALE resistors (100 k x 8, 0.1 %: 800 k .. 100 k) as a
     * current into C2 6200 p (VCO 1) or C11 3000 p (VCO 2): 130.81 Hz a volt at 8' on VCO 1. c1, c2: phase steps a volt.
     * MASTER TUNE: +-15 V through R36 10 M into the FM amplifier (R39 110 k), R40 5.11 k / R38 100: +-3.17 mV on the
     * pair's base, +-0.177 octave. PITCH: +-15 V through R55 75 k onto R47 100: +-20 mV, +-1.115 octave, 21.07 cents a
 * step of 127; here 20 cents exactly (127 / 60 octaves end to end: -12.8 .. +12.6 semitones, 5 % short of the circuit),
 * so that five steps are a semitone and the FM-1's knob can land on intervals (flat20.c: turn). */
    c1 = ms_exp2(22.6029f + ((float)(pt->p[P_V1SCALE] >> 5) - 2.f) + (sm[P_TUNE] - 0.5039f) * 0.3536f);
    c2 = ms_exp2(22.6029f + ((float)(pt->p[P_V2SCALE] >> 5) - 1.f) + (sm[P_TUNE] - 0.5039f) * 0.3536f
               + (sm[P_V2PITCH] - 64.f / 127.f) * (127.f / 60.f));
    voff1 = ms20_voff((pt->p[P_V1SCALE] >> 5) & 3u, 2u);
    voff2 = ms20_voff((pt->p[P_V2SCALE] >> 5) & 3u, 1u);
    /* FM: 1 V on a knob at 10 is 1.1 * 100 / 5210 = 21.1 mV on the base: 1.178 octaves (17.92 mV an octave at 300 K) */
    a_fm_mg = ms_amount(sm[P_FM_MG], 1.f) * 1.178f;
    a_fm_eg = ms_amount(sm[P_FM_EG], 1.f) * 1.178f;
    /* The cutoffs. CUTOFF's +-15 V through 470 k, the two intensity pots through 100 k each, summed on 10 k (R95),
     * times 22.3 (R94 100 k, R97 4.7 k) into the KORG35's control pin. The chip turns that into octaves; how many a
     * volt depends on the chip (0.91 here: a vintage MS-20's low-pass sings from 13 Hz at 0, and the adjustment
     * procedure puts 5 at 500 Hz). So CUTOFF spans +-5.27 octaves around 500 Hz, and 1 V on EG2 / EXT at 10 is
     * 1.65 octaves (Korg's sheet: "2 oct / V"). CUTOFF's wiper is loaded by its 470 k: a little bow in the scale. */
    hp_base = MS20_CUT_SPAN * (2.f * sm[P_HP_CUT] - 1.f) / (1.f + 0.2128f * sm[P_HP_CUT] * (1.f - sm[P_HP_CUT]));
    lp_base = MS20_CUT_SPAN * (2.f * sm[P_LP_CUT] - 1.f) / (1.f + 0.2128f * sm[P_LP_CUT] * (1.f - sm[P_LP_CUT]));
    a_hp_mg = ms_amount(sm[P_HP_MG], 1.081f) * MS20_CUT_OCTV;
    a_hp_eg = ms_amount(sm[P_HP_EG], 1.081f) * MS20_CUT_OCTV;
    a_lp_mg = ms_amount(sm[P_LP_MG], 1.081f) * MS20_CUT_OCTV;
    a_lp_eg = ms_amount(sm[P_LP_EG], 1.081f) * MS20_CUT_OCTV;
    /* The mixer: each VCO's level pot (100 k A) is fed from its waveform's source resistance and loaded by the
     * mixer's 100 k. The sawtooths come through 100 k (R4), the others from dividers of a few k */
    rs1 = w1 == 0 ? 0.0909f : w1 == 1 ? 1.f : w1 == 2 ? 0.0637f : 0.01f;
    rs2 = w2 == 0 ? 1.f : w2 == 3 ? 0.041f : 0.0637f;
    lv1 = ms_level(sm[P_MIX1], rs1);
    lv2 = ms_level(sm[P_MIX2], rs2);

    /* The external signal processor (KLM-129). The first amplifier (ms20_esp_rin, _rf: SIGNAL LEVEL) and C17 across its
     * feedback (3.2 kHz at 10, higher below), then C15 / C16, then x22 (R50 10 k, R49 220 k), each clipping at its
     * rails. LOW CUT and HIGH CUT: ms20_esp_lc, _hc (see ESP_R55); the frequency-to-voltage converter's smoothing
     * (0.056 uF, 10 k + VR6's other gangs) follows LOW CUT. It runs while anything is plugged into it, in or out (with
     * nothing in SIGNAL IN, IC7's input is open: the ESP at rest, TRIG OUT high); with nothing, it is set at rest. */
    esp_on = nets->plug[DST_ESP_IN] || nets->onet[SRC_ESP_AMP] != 255u || nets->onet[SRC_ESP_BPF] != 255u
          || nets->onet[SRC_ESP_FV] != 255u || nets->onet[SRC_ESP_ENV] != 255u || nets->onet[SRC_ESP_TRIG] != 255u;
    {
        float rf = ms20_esp_rf(sm[P_ESP_LEVEL]);
        esp_g = rf / ms20_esp_rin(sm[P_ESP_LEVEL]);
        esp_k17 = 1.f / (1.f + rf * 100e-12f * MS_FS);
    }
    if (sm[P_ESP_LOW] != s->blk_k[2] || sm[P_ESP_HIGH] != s->blk_k[3]) {
        s->blk_k[2] = sm[P_ESP_LOW];
        s->blk_k[3] = sm[P_ESP_HIGH];
        ms20_esp_filters(&s->espf, sm[P_ESP_LOW], sm[P_ESP_HIGH]);
    }
    ms20_esp_thr(sm[P_ESP_THR], &esp_vw, &esp_kw);
    esp_adj = (1.f + 10.f * ms_taper(sm[P_ESP_CV])) * (1.f / 11.47f); /* CV ADJUST: VR4 10 k A over R38 1 k, R36 470 above */
    if (!esp_on) ms20_esp_rest(s);

    for (i = 0; i < 2u * n; i++) {
        float v_tb, v_freq, cv, cv2, fm, o1, o2, sq1, x, y, g, e1v, vw, white, pink, f, u, vx, v;
        uint32_t inc1, inc2, g1, g2;

        /* the modulation generator */
        if (s->mg_up) {
            s->mg += mg_su;
            if (s->mg >= MG_TH) { s->mg = MG_TH - (s->mg - MG_TH) * (mg_sd / mg_su); s->mg_up = 0; }
        } else {
            s->mg -= mg_sd;
            if (s->mg <= -MG_TH) { s->mg = -MG_TH + (-MG_TH - s->mg) * (mg_su / mg_sd); s->mg_up = 1; }
        }
        if ((s->mg_up == 0u) != d14) {             /* IC15a turns: D14 with it, J7's resistance, the set it is in */
            d14 = !d14;
            ms20_nets_sel(s, d11 | d14 << 1 | d1 << 2);
        }

        /* The noise generator (ms20_noise: TR3's junction through TR2 and IC4, 5 V p-p at W.NOISE). "Pink" is IC4's
         * output through R35 6.8 k into an integrator leaking through R28 220 k (C2 0.022 uF): 6 dB an octave from 33 Hz on, not 3. */
        white = ms20_noise(s);
        u = (white * (NZ_R28 / NZ_R35) - s->pk) * s->nz_gk;     /* (trapezoidal; s->pk its state) */
        pink = u + s->pk;
        s->pk = pink + u;
        pink = ms_clamp(-pink, -13.5f, 13.5f);

        /* The keyboard's trigger (see KT_VSAT): a key on the ladder (the lowest is 1.69 V, over IC13's 0.441 V: every
         * key is a key; FLAT-20's notes under the keyboard's lowest C are taken as keys the same) swings IC13, whose
         * output charges C17 through R85; IC18 reads C17 through R84 with R83's hysteresis. Both outputs slew. */
        {
            float v18 = s->kt18, t;
            t = (kgate ? KT_LADDER : 0.f) > KT_VREF ? -KT_VSAT : KT_VSAT;
            s->kt13 += ms_clamp(t - s->kt13, -KT_SLEW, KT_SLEW);
            t = (s->kt13 * (KT_R84 + KT_R83) + v18 * KT_R85) * (1.f / (KT_R85 + KT_R84 + KT_R83));
            s->kt17 = t + (s->kt17 - t) * kt_e;
            t = s->kt17 * KT_R83 + v18 * KT_R84 > 0.f ? KT_VSAT : -KT_VSAT;   /* pin 5 (times R83 + R84) against pin 6, 0 V */
            s->kt18 = v18 + ms_clamp(t - v18, -KT_SLEW, KT_SLEW);
            if ((s->kt18 > 0.f) != d11) {           /* D11 turns: TRIG OUT's resistance changes, so does the set it is in */
                d11 = !d11;
                ms20_nets_sel(s, d11 | d14 << 1 | d1 << 2);
            }
        }
        /* the triggers. TRIG IN's switch puts R80 (IC18) on its tip, EG1 TRIG IN's puts TRIG IN's tip on its own (so with
         * EG1 TRIG IN empty, EG1 reads TRIG IN's net, and that net carries EG1's input: ms20_rterm) */
        g2 = nets->plug[DST_TRIG] ? s->jv[DST_TRIG] < MS_VTRIG : s->kt18 < (nets->plug[DST_EG1_TRIG] ? KT_TH1 : KT_TH2);
        g1 = MS_TRIG(DST_EG1_TRIG, g2);
        /* EG1's DELAY (EG_R155): node Y over C39, read by IC19's Schmitt (pin 6 = (10 Y + its output) / 11). With Q20 off,
         * R155 + VR27 from +15 V, R194 to C39 and the 11 M to the output; with Q20 on, X is down and VR27 and D25 take Y
         * to it. IC19's output high: the attack */
        {
            float vo = s->e1g ? 15.f : 0.f, y;
            if (g1)
                y = (15.f * e1_ga + s->c39 * (1.f / EG_R194) + vo * (1.f / EG_R11M)) * e1_rp;
            else
                y = eg_diode(e1_g, &e1_dl, s->c39 * (1.f / EG_R194) + vo * (1.f / EG_R11M), s->y39, i && !s->gate1);
            s->y39 = y;
            s->c39 += (y - s->c39) * (1.f / (EG_R194 * EG_C39 * MS_FS));
            s->e1g = (uint8_t)((y * 10e6f + vo * 1e6f) * (1.f / EG_R11M) > EG_VTH);
        }
        /* EG2's input, HOLD and the edge pulse (see EG_C40). Q22's collector, n1, is high while triggered: C43 into R191
         * and D28 + R192 (D28 as at the 7.5 uA where pin 13 turns), pin 13 over 7.5 V is the pulse */
        {
            float e, i43, pin3;
            uint32_t pulse;
            if (g2) {
                e = (15.f - s->c43 + EG_R185 * EG_VD28 / EG_R192) * (1.f / (1.f + EG_R185 / EG_R191 + EG_R185 / EG_R192));
                if (e <= EG_VD28) e = (15.f - s->c43) * (1.f / (1.f + EG_R185 / EG_R191));
            } else
                e = -s->c43;                        /* Q22 on: its collector at ground */
            i43 = e * (1.f / EG_R191) + (e > EG_VD28 ? (e - EG_VD28) * (1.f / EG_R192) : 0.f);
            s->c43 += i43 * (1.f / (EG_C43 * MS_FS));
            pulse = g2 && e - EG_VD28 > EG_VTH;
            /* C42: IC23 pin 2 (n1 inverted) high charges it through VR34; low, VR34 and D30 together empty it into the
             * output's channel (eg_ron at 15 V); u42 the volts across them. R190 + R188 (11 M) to the Schmitt's output,
             * its other load */
            if (!g2)
                s->c42 += ((15.f - s->c42) * e2_gc - (s->c42 - (s->e2nb ? 15.f : 0.f)) * (1.f / EG_R11M))
                          * (1.f / (EG_C42 * MS_FS));
            else {
                float u = eg_diode(e2_gd, &e2_dl, s->c42 * e2_go, s->u42, i && s->gate2);
                s->u42 = u;
                s->c42 -= ((s->c42 - u) * e2_go + (s->c42 - (s->e2nb ? 15.f : 0.f)) * (1.f / EG_R11M)) * (1.f / (EG_C42 * MS_FS));
            }
            pin3 = (s->c42 * 10e6f + (s->e2nb ? 15.f : 0.f) * 1e6f) * (1.f / EG_R11M);
            s->e2nb = (uint8_t)(pulse || pin3 > EG_VTH);
            /* the gate: its rising edge sets Q21's latch through C41; low, D26 clears it; Q21 ends the attack at 5.42 V */
            if (s->e2nb) s->e2l = 0;
            else if (!s->e2g) s->e2l = 1;
            if (s->e2l && s->e2 >= EG_TH2) s->e2l = 0;
            s->e2g = (uint8_t)!s->e2nb;
        }
        s->gate1 = (uint8_t)g1;
        s->gate2 = (uint8_t)g2;

        /* EG1: C38 at +10 V at rest; IC19's output high lets it down to 0 V through ATTACK, low back up through RELEASE.
         * e1: 0 at rest, 1 at the top */
        if (s->e1g) s->e1 += (1.f - s->e1) * r_e1a;
        else s->e1 -= s->e1 * r_e1r;
        /* EG2 (C40): the attack toward 8.87 V while the latch holds; then, the gate on, to SUSTAIN's wiper; the gate off,
         * to ground. The wiper as IC20a sees it: sus, moved by the decay current across sus_r */
        vw = sus;
        if (s->e2l) { s->e2 += (EG_VA - s->e2) * r_e2a; s->e2_st = 1; }
        else if (s->e2g) {
            vw = sus + (s->e2 - sus) * e2_kw;
            s->e2 += (sus - s->e2) * r_e2d;
            s->e2_st = 2;
        } else {
            s->e2 -= s->e2 * r_e2r;
            s->e2_st = 3;
            if (s->e2 < 1e-6f) { s->e2 = 0.f; s->e2_st = 0; }
        }
        e1v = s->e1 * 5.f - 5.f;                    /* EG1 as the VCOs get it (IC18b, R1 1 k / R2 2 k): -5 V at rest, 0 V at the top */
        /* EG2 reaches the filters' EG2 / EXT knobs and REV OUT through IC20a: EG2 minus SUSTAIN's wiper. With SUSTAIN
         * up, CUTOFF is where the filter sits while a key is held; before and after, it is below */
        e2f = s->e2 - vw;

        /* The keyboard's voltage reaches C6 through PORTAMENTO and a FET (Q23) that conducts while Q13 is off, which is
         * while IC13's output is low (KT_Q13: a key is down): a glide stops where it is when the key is let go, and
         * the pitch is held there. */
        if (s->kt13 < KT_Q13)
            s->cv += (kbd - s->cv) * porta;

        /* the panel's voltages */
        s->sv[SRC_KBD_CV] = s->cv;
        s->sv[SRC_KBD_TRIG] = 0.f;                  /* (D11: solved with the sets, below) */
        s->sv[SRC_MG_TRI] = s->mg;
        s->sv[SRC_MG_RECT] = 0.f;                   /* (D14: solved with the sets, below) */
        s->sv[SRC_ESP_TRIG] = 0.f;                  /* (D1: the same) */
        s->sv[SRC_EG1] = e1v + 5.f;                 /* EG1 OUT (IC18b, R19 1 k, R18 2 k to +15 V) and the panel's legend: 0 V, up to +5 V */
        s->sv[SRC_EG1_REV] = -e1v;                  /* IC18a, R164 / R165: C38's half, +5 V at rest, down to 0 V */
        s->sv[SRC_EG2_REV] = -e2f;                  /* IC20a, R170: SUSTAIN at 0, 0 V down to -5.42 V */
        s->sv[SRC_WHITE] = white;
        s->sv[SRC_PINK] = pink;
        s->wheel += (wheel_v - s->wheel) * 0.00075f;   /* its steps (an encoder's detents, a MIDI CC) slewed: 15 ms */
        s->sv[SRC_WHEEL] = s->wheel;
        s->sv[SRC_BUTTON] = 0.f;                    /* (a contact to ground: ms20_nets) */
        /* every set of joined jacks settles: the plugged inputs' voltages for this sample (the outputs set later in the
         * sample, S&H to VCO 2, count with last sample's: a cable is a sample long) */
        {
            uint32_t k, q;
            float nv[MS_NCABLE * 2 + 1];
            for (k = 0; k < nets->nnet; k++) {
                const float *wk = nets->w[k];
                const uint8_t *ok = nets->out[k];
                uint32_t no = nets->nout[k];
                float v2 = nets->c[k];
                for (q = 1; q <= no; q++) v2 += wk[q] * s->sv[ok[q]];
                nv[k] = v2;
            }
            /* MG OUT's rectangle (J7, see MG_C22), IC15a high: 13.5 V through D14 and R145, R146 to ground (ms20_dout;
             * nothing in J7: 7 k, 1.84 mA, 0.594 V, 4.98 V). ESP TRIG OUT (J30, see ESP_R9), IC1b's output through D1
             * and R9, R34 */
            if (d11) ms20_dout(s, nv, 0u, s->kt18, KT_R82, KT_K81);   /* KBD TRIG OUT: IC18, D11, R82, R81 */
            if (d14) ms20_dout(s, nv, 1u, KT_VSAT, MG_R145, MG_K146);
            if (d1) ms20_dout(s, nv, 2u, s->esp_ic1, ESP_R9, ESP_K34);
            /* INITIAL GAIN (J22): D22 into node B, solved here as the set it is in sees it: the set's own voltage vn
             * behind its resistance rn, then the diode, then node B: R125 to EG2, R122 to ground and R124 to the base
             * (at Vbe), 83.3 k to vb0. A - x = (rn + 83.3 k) Is (exp(x / nVT) - 1), A = vn - vb0, x D22's volts:
             * Newton from x's upper bound nVT ln(1 + A / (R Is)), which it comes down from monotonically. Every input
             * in the set sees the diode's current through rn. */
            if (nets->plug[DST_GAIN]) {
                uint32_t m = nets->net[DST_GAIN];
                float gs = nets->w[m][0];
                if (gs > 0.f) {
                    const float rb = 1.f / (1.f / 100e3f + 1.f / 1e6f + 1.f / VCA_RB);   /* R125, R122, R124 */
                    float a = nv[m] - rb * (s->e2 * (1.f / 100e3f) + s->vca_vbe * (1.f / VCA_RB));
                    if (a != s->d22_a || gs != s->d22_g) {   /* (the same volts across the same: the same current) */
                        s->d22_a = a;
                        s->d22_g = gs;
                        s->d22_i = 0.f;
                        if (a > 0.f) {
                            float r = 1.f / gs + rb;
                            s->d22_i = (a - ms_d1555(a, r)) / r;
                        }
                    }
                    if (s->d22_i != 0.f) nv[m] -= s->d22_i / gs;
                } else {
                    s->d22_i = 0.f;
                    s->d22_a = -1e30f;                  /* (none: worked out again when it is in a set) */
                }
            } else {
                s->d22_i = 0.f;
                s->d22_a = -1e30f;
            }
            for (q = 0; q < nets->npl; q++) { k = nets->pl[q]; s->jv[k] = nv[nets->net[k]]; }
        }

        /* "Sample and hold": a FET (F1) between a buffer and C1 0.1 uF, on while CLOCK IN is above 1.36 V (R6 10 k /
         * R9 1 k), which it is with nothing plugged in (R38 220 k to +15 V): it follows the input (through R4 470 and
         * the FET, 2 kHz) while the clock is high and holds while it is low. */
        if (!nets->plug[DST_SH_CLOCK] || s->jv[DST_SH_CLOCK] > 1.36f)
            s->sh += (MS_IN(DST_SH_IN, 0.f) - s->sh) * 0.137f;
        s->sv[SRC_SH] = s->sh;

        /* The modulation VCA: -0.75, then a photocell as the next amplifier's input resistor, lit by an LED whose
         * current is 0.94 mA a volt of CONTROL from 0.18 V up (TR1, R26 1 k, R27 33 k): 4.52 mA at 5 V. CONTROL is wired
         * to EG1 (0 V at rest, +5 V at the top, behind R20 / R21's 6.67 k: 4.71 V reach the input, k_mvca). TR1
         * saturates where its collector (15 V less the LED's 1.97 V and R24 1 k's drop) comes down to its emitter:
         * 6.7 mA, 1.49 of 5 V's, from 7.4 V of CONTROL (the KBD CV's top notes).
         * The photocoupler is Hamamatsu's P873-G35-201B (parts list); its data sheet's figure 5 (the cell's resistance
         * against the LED's current, 0.1 to 20 mA) is log10 R = 1.284 - 1.0252 L + 0.1473 L^2 (R in k, L = log10 mA).
         * The amplifier's gain is its feedback over R, trimmed (VR2) to pass a signal as it is at 5 V: at c of 5 V's
         * current, 2 ^ (l (0.8322 - 0.04434 l)), l = log2 c. Its slowness (3 ms on, 40 ms off) is a CdS cell's,
         * not from the data sheet (which times it only at 20 mA). */
        if (nets->plug[DST_MVCA_IN]) {
            float c = MS_IN(DST_MVCA_CTL, s->e1 * 5.f * k_mvca), want = 0.f, d;
            c = ms_clamp(c * 0.2072f - 0.0363f, 0.f, 1.49f);      /* the LED's current, of what 5 V gives */
            if (c != s->mvca_c) {                   /* (CONTROL standing still: the same gain) */
                s->mvca_c = c;
                if (c > 1e-6f) {
                    float l = ms_log2(c);
                    want = ms_exp2(l * (0.8322f - 0.04434f * l));
                }
                s->mvca_g = want;
            }
            want = s->mvca_g;
            d = want - s->mvca;
            s->mvca += d * (d > 0.f ? 0.003773f : 0.0002834f);
            s->sv[SRC_MVCA] = ms_clamp(s->jv[DST_MVCA_IN] * s->mvca, -13.5f, 13.5f);
        }

        /* the external signal processor */
        if (esp_on) {
            float a, b, r, k, h;
            s->esp_v1 += (-MS_IN(DST_ESP_IN, 0.f) * esp_g - s->esp_v1) * esp_k17;   /* (inverting; C17 across the feedback) */
            s->esp_v1 = ms_clamp(s->esp_v1, -13.5f, 13.5f);
            s->esp_c += (s->esp_v1 - s->esp_c) * 0.00227f;  /* C15 / C16 (0.5 uF) into R50 10 k: 32 Hz */
            a = ms_clamp(-22.f * (s->esp_v1 - s->esp_c), -13.5f, 13.5f);   /* R49 220 k / R50 10 k, inverting again */
            s->sv[SRC_ESP_AMP] = a * (2.7e3f / 24.7e3f);   /* R47 22 k over R46 2.7 k */
            b = ms20_esp_lc(s->esp_lc, a * ESP_KS, espf);  /* R55 / R56, LOW CUT (IC6a) */
            b = ms20_esp_hc(s->esp_hc, b, espf);           /* HIGH CUT: IC6b */
            b = ms20_esp_hc(s->esp_hc + 2, b, espf);       /* IC5a */
            s->sv[SRC_ESP_BPF] = b * (2.7e3f / 12.7e3f);   /* R39 10 k over R40 2.7 k */
            /* the envelope follower (ms20_esp_env), off IC7's output; IC1a (pins 1-3) twice C1, at most its rails. ENV
             * OUT: half of that (R11 over R35, 2.7 k each) */
            r = ms_clamp(2.f * ms20_esp_env(s->esp_e, a), -KT_VSAT, KT_VSAT);
            s->sv[SRC_ESP_ENV] = r * 0.5f;
            {                                       /* TRIG: IC1b, pin 5 (THRESHOLD and R19 from pin 7) against pin 6; it slews */
                float v = s->esp_ic1, t = esp_vw + esp_kw * v > r ? KT_VSAT : -KT_VSAT;
                s->esp_ic1 = v + ms_clamp(t - v, -KT_SLEW, KT_SLEW);
                s->esp_gate = s->esp_ic1 < 0.f;     /* (its lamp: lit while pin 7 is low) */
                if ((s->esp_ic1 > 0.f) != d1) {     /* D1 turns: TRIG OUT's resistance changes, so does the set it is in */
                    d1 = !d1;
                    ms20_nets_sel(s, d11 | d14 << 1 | d1 << 2);
                }
            }
            s->esp_pk = r > ESP_PEAK;               /* PEAK: TR5 (see ESP_R9) */
            /* F-V: a voltage proportional to the frequency, as the VCOs want it. IC2 (pins 2, 4, 5) squares the band-
             * passed signal with +-68 mV of hysteresis (R29 220 k / R30 1 k from its +-15 V output) and IC2 (pins 1, 6,
             * 7) turns it over; C4 / D3 and C3 / D2 (220 p) put the rising edge of either into TR2's base: two
             * triggers a cycle. TR2 empties C2 whenever one comes, and the CD4069s give 15 V until C2 has charged
             * again (MS20_FV_W): a trigger inside a pulse starts it over, so from 1 / (2 MS20_FV_W), 1.9 kHz, up the
             * pulses join and the output stays at the top. The signal crosses inside a sample, and each sample counts
             * the part of it the pulse covers. Then the 2-pole low-pass, IC3 (a TL081 follower) stopping at its rail. */
            k = 2.f;                                /* where in this sample a trigger came: 0 its start .. 1 its end */
            h = b - s->esp_b;
            if (!s->esp_pos && b > 0.068f) { s->esp_pos = 1; k = h > 0.f ? ms_clamp((0.068f - s->esp_b) / h, 0.f, 1.f) : 0.f; }
            else if (s->esp_pos && b < -0.068f) { s->esp_pos = 0; k = h < 0.f ? ms_clamp((-0.068f - s->esp_b) / h, 0.f, 1.f) : 0.f; }
            s->esp_b = b;
            if (k <= 1.f) { h = (s->esp_t < k ? s->esp_t : k) + 1.f - k; s->esp_t = MS20_FV_W - (1.f - k); }
            else { h = s->esp_t < 1.f ? s->esp_t : 1.f; s->esp_t = s->esp_t > 1.f ? s->esp_t - 1.f : 0.f; }
            s->sv[SRC_ESP_FV] = ms20_esp_fv(s->esp_fv, 15.f * h, espf) * esp_adj;   /* (ms20_esp_fv: IC3) */
        }

        /* The VCOs. TOTAL (J4: R72 100 k to ground, R71 10 k into IC6, a follower: x 1; with nothing in it, J3's tip,
         * the MG's triangle behind R144, 0.990 of it: ms20_nets) to the three MG / T.EXT knobs; FREQ (wired to EG1) to EG1 / EXT. VCO 1 + 2 CV IN is wired to the keyboard,
         * VCO 2 CV IN to VCO 1 + 2 CV IN: a plug there gives VCO 2 a voltage of its own. Below its offset (ms20_voff:
         * about 0 V) a VCO stops. */
        v_tb = MS_IN(DST_TOTAL, s->mg * (MG_R72 / (MG_R72 + MG_R144)));
        v_freq = MS_IN(DST_FREQ, e1v * k_freq);
        cv = MS_IN(DST_VCO_CV, s->cv);
        cv2 = MS_IN(DST_VCO2_CV, cv);
        f = ms_clamp(v_tb * a_fm_mg + v_freq * a_fm_eg, -12.f, 6.f);
        if (f != s->fm_x) { s->fm_x = f; s->fm_y = ms_exp2(f); }     /* (with both FM knobs at 0 it never changes) */
        fm = s->fm_y;
        f = (cv + voff1) * c1 * fm;
        inc1 = (uint32_t)ms_clamp(f, 256.f, 2.0e9f);   /* (256: standing still, and the steps' corrections stay finite) */
        f = (cv2 + voff2) * c2 * fm;
        inc2 = (uint32_t)ms_clamp(f, 256.f, 2.0e9f);
        ph1 += inc1;
        ph2 += inc2;
        if (s->scope_trig && (s->scope_trig == 1u ? ph1 < inc1 : ph2 < inc2)) {   /* the scope's trigger */
            s->scope_wrap[s->scope_wn & 7u] = s->scope_w;
            s->scope_wn++;
            s->scope_inc = s->scope_trig == 1u ? inc1 : inc2;
        }
        /* VCO 1. The sawtooth is 7.5 V peak to peak (the block diagram's check point 10). The pulse is a comparator
         * on it (+-13.5 V through R2 100 k / R1 6.8 k: +-0.86 V); it also feeds the ring modulator whatever WAVE FORM says */
        sq1 = w1 == 2 || w2 == 3 ? ms_pulse(ph1, inc1, pw) : 0.f;   /* (only those two use it) */
        if (w1 == 0) {                              /* the triangle: the rectifier, then R6 10 k / R7 100 k to +15 V */
            float a = (float)(int32_t)(ph1 - 0x80000000u) * (3.75f / 2147483648.f), q;
            uint32_t k;
            a = a < 0.f ? -a : a;
            q = a * (64.f / 3.84f);
            k = (uint32_t)q;
            q -= (float)k;
            o1 = 1.364f - 0.909f * (MS20_TRI[k] + (MS20_TRI[k + 1u] - MS20_TRI[k]) * q);
        } else if (w1 == 1) {
            o1 = ms_saw(ph1, inc1) * 3.75f;
        } else if (w1 == 2) {
            o1 = sq1 * 0.86f;
        } else {
            o1 = white;
        }
        /* VCO 2: sawtooth; square and a pulse of 14 % from one comparator (its threshold 0 V, or 2.7 V from R70 100 k /
         * R69 22 k); RING: a 4011 as an exclusive-or of VCO 1's pulse and VCO 2's square, 0 / 15 V through R65 47 k
         * onto R67 4.7 k with R68 100 k to -15 V: +0.69 / -0.62 V */
        if (w2 == 0) o2 = ms_saw(ph2, inc2) * 3.75f;
        else if (w2 == 1) o2 = ms_pulse(ph2, inc2, 0x80000000u) * 0.86f;
        else if (w2 == 2) o2 = ms_pulse(ph2, inc2, 0xDC560000u) * 0.86f;
        else o2 = 0.0385f - 0.6535f * sq1 * ms_pulse(ph2, inc2, 0x80000000u);
        s->sv[SRC_VCO1] = o1;
        s->sv[SRC_VCO2] = o2;

        /* The mixer (IC8, inverting, 100 k all round; EXT SIGNAL IN is its third input), then R100 20 k / R104 47 down
         * to millivolts into the high-pass; its output through R108 2.2 k / R109 47 into the low-pass. The 33 uF after
         * each amplifier (C14, C32) takes the DC out. A little noise, as there is: it is what a filter starts singing from. */
        x = ms_clamp(-(o1 * lv1 + o2 * lv2 + MS_IN(DST_EXT_IN, 0.f)), -13.5f, 13.5f) + white * 2e-4f;
        /* (the cutoffs are worked out for every other sample, the high-pass's on one and the low-pass's on the next:
         * 44.1 kHz is fast enough for an oscillator patched into CUTOFF FREQ, and it is most of what a sample costs) */
        if (i & 1u) {
            f = hp_base + v_tb * a_hp_mg + MS_IN(DST_HP_CUT, e2f * k_vcf) * a_hp_eg;
            if (f != s->hp_f) {                     /* (a cutoff that stands still: as it was) */
                s->hp_f = f;
                g = 500.f * ms_exp2(ms_clamp(f, -8.f, 8.f));
                g = g / (1.f + g * (1.f / 75e3f));  /* (the chip runs out of current at the top: 15.3 kHz at 10) */
                s->hp_t = ms_tan(ms_clamp(g * (3.14159265f / MS_FS), 0.0002f, 1.2f)) * MS20_K35_P;
            }
        } else {
            f = lp_base + v_tb * a_lp_mg + MS_IN(DST_LP_CUT, e2f * k_vcf) * a_lp_eg;
            if (f != s->lp_f) {
                s->lp_f = f;
                g = 500.f * ms_exp2(ms_clamp(f, -8.f, 8.f));
                g = g / (1.f + g * (1.f / 75e3f));
                s->lp_t = ms_tan(ms_clamp(g * (3.14159265f / MS_FS), 0.0002f, 1.2f)) * MS20_K35_P;
            }
        }
        y = ms20_k35(&s->hp, x * (47.f / 20047.f), s->hp_t, s->hp_t * (1.f / MS20_K35_R), be_hp, 1, i == 0);
        s->hp_dc += (y - s->hp_dc) * 0.00019f;
        y -= s->hp_dc;
        if (s->scope_src[0] == MS_SCOPE_HP) sc = y;
        if (s->scope_src[1] == MS_SCOPE_HP) sc2 = y;
        y = ms20_k35(&s->lp, y * (47.f / 2247.f), s->lp_t, s->lp_t * (1.f / MS20_K35_R), be_lp, 0, i == 0);
        s->lp_dc += (y - s->lp_dc) * 0.0001f;
        y -= s->lp_dc;
        if (s->scope_src[0] && ++s->scope_n >= s->scope_div) {   /* the screen's scope */
            uint32_t a = s->scope_src[0], b = s->scope_src[1], w = s->scope_w & (MS_SCOPE_N - 1u);
            sc = a == MS_SCOPE_LP ? y : a == MS_SCOPE_MIX ? x : a < MS_NSRC ? s->sv[a] : sc;
            sc2 = b == MS_SCOPE_LP ? y : b == MS_SCOPE_MIX ? x : b && b < MS_NSRC ? s->sv[b] : sc2;
            s->scope[0][w] = (int16_t)ms_clamp(sc * 1000.f, -32000.f, 32000.f);
            s->scope[1][w] = (int16_t)ms_clamp(sc2 * 1000.f, -32000.f, 32000.f);
            s->scope_w++;
            s->scope_n = 0;
        }

        /* The VCA (KLM-127): R123 6.2 k / R121 220 put 3.4 % of the low-pass's output, behind 212 ohms, on Q19's collector
         * (the emitter's arrow is on the lead to C35). Its emitter has R120 100 k to ground and C35 10 uF to IC11's virtual
         * ground (pin 6): R118 180 k with C34 100 p across it (8.8 kHz), then C33 1 uF into R119 1 k and VOLUME. Neither
         * end has a supply: the base current alone (EG2 through R125 and R124, and INITIAL GAIN's through D22 when it
         * conducts) makes it a conductance. Ebers-Moll, Ie the emitter's current, w its Vce over the rest point
         * -VT ln(1 + 1/bF) (where Ie is 0 and the base current leaves by the collector):
         *   Ie = bR Ib (1 - exp(-w / VT)) / (exp(-w / VT) + bR / (bF + 1))
         * w > 0, forward: exponential, up to (bF + 1) Ib; w < 0, reversed: no more than bR Ib (3.6 V out of IC11 at the peak
         * of EG2, 5.42 V). The collector's current, Ie - Ib, drops across R123 || R121; Ie splits between R120 and C35. At rest
         * (no signal) the emitter sits at (Rs Ib + VT ln(1 + 1/bF)) g R120 / (1 + g (Rs + R120)): 0.85 mV at SUSTAIN 10's top;
         * a change of Ib moves the collector by Rs dIb, which reaches IC11 until C35 has followed (18 ms at the top, the
         * transistor's 1/g + Rs || R120); with the VCA shut, C35 lets go through R120 alone (1 s). A Newton step a sample,
         * from the last w. */
        vx = s->e2 * (1e6f / 1.1e6f) + s->d22_i * VCA_RTH;   /* R125, R122: EG2's Thevenin volts at R124's far end, 90.9 k
                                                                 behind; D22's current (INITIAL GAIN) into it */
        if ((i & 1u) && vx != s->vca_vx) {          /* (EG2 standing still, as at rest or at SUSTAIN: Ib as it was) */
            uint32_t k;
            s->vca_vx = vx;
            vx = ms_clamp(vx * 25.f, 0.f, 256.99f);
            k = (uint32_t)vx;
            u = 1e-6f * ms_exp2(MS20_VCA[k] + (MS20_VCA[k + 1u] - MS20_VCA[k]) * (vx - (float)k));
            /* (the table, then a Newton step on the base's equation: within 4 % of Ib becomes within 0.1 %) */
            v = u * (VCA_BF * VCA_BR / (VCA_BF + VCA_BR + 1.f) / 2e-14f);
            u -= (u * (VCA_RB + VCA_RTH) + 0.017918f * ms_log2(1.f + v) - vx * 0.04f)
                 / (VCA_RB + VCA_RTH + 0.02585f * v / (u * (1.f + v) + 1e-30f));
            s->vca_ib = u > 0.f ? u : 0.f;
            s->vca_vbe = 0.017918f * ms_log2(1.f + s->vca_ib * (VCA_BF * VCA_BR / (VCA_BF + VCA_BR + 1.f) / 2e-14f));
        }
        {
            /* w = the collector (the source less R123 || R121 times Ie - Ib) less the emitter (C35's charge) less the
             * rest point (-VT ln(1 + 1/bF)): a0 + Rs (Ib - Ie) - w = 0, Newton for w's step: dw (1 + Rs Ie') = a0 +
             * Rs (Ib - Ie), Ie and its slope Ie' at the last w. With sn = e + bR / (bF + 1) (e = exp(-w / VT)), Ie = b / sn
             * and Ie' = g / sn^2 (b, g below), so dw = sn (a sn - Rs b) / q, a = a0 + Rs Ib, q = sn^2 + Rs g: one division,
             * h = 1 / (sn q), gives both 1 / sn (q h) and 1 / q (sn h). (sn under 1e12, w over -0.71 V: always, in the
             * circuit; past it sn q would overflow, and the two divisions are made) */
            const float kf = VCA_BR / (VCA_BF + 1.f);
            float ib = s->vca_ib, w = s->vca_w, a, ie = 0.f, dw;
            a = y * (220.f / 6420.f) - s->vca_c + VCA_RS * ib + 0.02585f * VCA_LN1BF - w;
            dw = a;
            if (ib >= 1e-15f) {                     /* (Ib under 1 fA, shut: Ie under 0.3 pA, 50 nV at IC11, not worked out) */
                float e = ms_exp2(w * (-1.442695f / 0.02585f)), sn = e + kf, isn;
                float b = VCA_BR * ib * (1.f - e), gd = VCA_BR * ib * (1.f + kf) * e * (1.f / 0.02585f);
                float q = sn * sn + VCA_RS * gd;
                if (sn < 1e12f) {
                    float h = 1.f / (sn * q);
                    isn = q * h;
                    dw = (a * sn - VCA_RS * b) * (sn * sn * h);
                } else {
                    isn = 1.f / sn;
                    dw = sn * (a * sn - VCA_RS * b) / q;
                }
                ie = (b + gd * isn * dw) * isn;
            }
            s->vca_w = w + dw;
            /* R120 takes Ve / 100 k of Ie to ground; the rest goes through C35 into IC11: Ie + Ie' dw */
            s->vca_i = ie - s->vca_c * (1.f / VCA_R120);
        }
        s->vca_c += s->vca_i * 1.134f;              /* C35 10 uF between the emitter and IC11's virtual ground */
        y = -180e3f * s->vca_i;
        s->out_lp += (y - s->out_lp) * 0.4674f;
        y = ms_clamp(s->out_lp, -13.5f, 13.5f) - s->out_dc;   /* IC11's output (at its rails), less C33's charge */
        s->sv[SRC_SIGNAL] = y * vol;                /* VOLUME's wiper, nothing else on it (MS_PH_R) */
        /* the wiper as it is: in its set of jacks (with the mixer's lead, unless something is in LINE OUT), what they
         * settle at now (not a sample late). C33 charges with what flows through R119 and the track above the wiper:
         * 14.5 Hz with nothing below it, 61 Hz at VOLUME 10 into the phones and a 10 k lead. The headphone amplifier
         * (R41 27 k / R42 4.7 k, inverting) hears the wiper */
        {
            uint32_t q, m = nets->onet[SRC_SIGNAL];
            float wv = s->sv[SRC_SIGNAL];
            if (m != 255u) { wv = nets->c[m]; for (q = 1; q <= nets->nout[m]; q++) wv += nets->w[m][q] * s->sv[nets->out[m][q]]; }
            s->out_dc += (y - wv) * vol_k;
            s->sv[SRC_PHONES] = ms_clamp(wv * -5.74f, -13.5f, 13.5f);
        }

        /* two samples in, one out: the half-band filter over the last 23 (kept twice, so they lie in a row) */
        {
            uint32_t k = s->dec_i;
            float lo = s->sv[SRC_SIGNAL];
            if (nets->plug[DST_LINE_OUT]) {          /* the mixer's lead (in SIGNAL OUT when nothing is in LINE OUT): its jacks as they are now */
                uint32_t q, m = nets->net[DST_LINE_OUT];
                lo = nets->c[m];
                for (q = 1; q <= nets->nout[m]; q++) lo += nets->w[m][q] * s->sv[nets->out[m][q]];
                /* the mixer's input: a capacitor (5 Hz: a CV patched in is no DC at the FM-1's output), its rails */
                s->line_dc += (lo - s->line_dc) * 0.000356f;
                lo = ms_clamp((lo - s->line_dc) * MS_LINE_GAIN, -13.5f, 13.5f);
            } else {
                s->line_dc = 0.f;
            }
            s->dec[k] = s->dec[k + 32u] = lo * (1.f / MS_VFS);
            s->dec_i = k = (k + 1u) & 31u;
            if (i & 1u) {
                const float *d = s->dec + k + 9u;   /* d[0] .. d[22]: the oldest .. the newest */
                out[i >> 1] = 0.5f * d[11] + HB[0] * (d[10] + d[12]) + HB[1] * (d[8] + d[14]) + HB[2] * (d[6] + d[16])
                            + HB[3] * (d[4] + d[18]) + HB[4] * (d[2] + d[20]) + HB[5] * (d[0] + d[22]);
            }
        }
    }
    /* the panel's lamps (ms20_link.h): the MG's (LED1, lit by IC15b high: the triangle rising; see MG_C22), the
     * keyboard trigger's (LED2, lit by IC18 low: see KT_VSAT), the ESP's TRIG and PEAK */
    s->lamp = (uint8_t)((s->mg_up ? 1u : 0u) | (s->kt18 < 0.f ? 2u : 0u) | (esp_on && s->esp_gate ? 4u : 0u) | (esp_on && s->esp_pk ? 8u : 0u));
    if (!(s->out_lp - s->out_lp == 0.f)) {         /* not a number, whatever made it: the signal path starts again */
        ms20_k35_t z = {0.f, 0.f, 0.f, 0.f, 0.f, 1.f};
        s->hp = s->lp = z;
        s->hp_dc = s->lp_dc = s->vca_i = s->vca_c = s->vca_ib = s->vca_vbe = s->vca_w = s->d22_i = s->out_lp = s->out_dc = s->line_dc = s->pk = s->sh = s->mvca = 0.f;
        s->vca_vx = s->d22_a = -1e30f;
        ms20_esp_rest(s);
        for (i = 0; i < MS_NSRC; i++) s->sv[i] = 0.f;
        for (i = 0; i < 64u; i++) s->dec[i] = 0.f;
    }
    s->ph1 = ph1;
    s->ph2 = ph2;
}
#endif
