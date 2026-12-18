/* SPDX-License-Identifier: GPL-3.0-only */
/* tools/blockcount's driver: runs the firmware's app_audio (engine.c, instrumented) as platform.c's audio interrupt
 * does, 8 calls of 32 frames for each 256-frame block (the out buffer zeroed first), and prints the instructions each
 * block took (instrument.py's counter: ___bc_cnt[0]). Not instrumented itself.
 *
 *   driver EVENTS COUNTS [DUMP [SOUND]]
 *
 * EVENTS (run.py writes it), a line each:
 *   blocks N            how many 256-frame blocks to render
 *   warm N              the first N are the warm-up (rendered, counted, marked w in COUNTS); blocks are numbered from
 *                       its end (the warm-up's: -N .. -1), in COUNTS and DUMP and here
 *   patch P0..P35 F0..F35 A0 B0 .. A7 B7    the patch (knobs in steps and sixteenths, the cables), loaded at frame 0
 *                       (as the main loop loads a preset: the mailbox, flat20.c load_send)
 *   dump B              keep block B's per-basic-block counts for DUMP (as well as the lowest and highest block's)
 *   @C OP ...           at the first frame of 32-frame call C (block C / 8, call C % 8):
 *      midi ST D1 D2      a MIDI message from USB, into the MIDI in ring (notes, CCs, NRPN, the bender: ev_block)
 *      cables A0 B0 .. A7 B7   the cables (each end that moved, as the patch page and the link's CABLES send them)
 *      knob I N           knob I set to N sixteenths (as an encoder sends it)
 *      nan FIELD          a state variable made NaN before the call: out_lp (what the NaN reset tests), lp, hp
 *                         (the filters' first state)
 *      scope A B TRIG DIV the screen's scope (syn.scope_src, scope_trig, scope_div), as the main loop sets them
 * Events are stamped so that they are played at that frame (the firmware's EV_L after their arrival: bc_latency), and
 * handed to the rings before the half that plays them: the audio side reads them at the half's first call, as on the
 * FM-1. (Every frame would do; the scenarios keep to the calls' first.)
 *
 * COUNTS: "B TOTAL" a line per block (TOTAL: the instructions retired in the 8 calls), "w" after it in the warm-up;
 * the last line "hash H": FNV-1a of every sample app_audio wrote (the instrumented and the plain build must agree).
 * DUMP: for the lowest and highest block after the warm-up and each dump block: "block B TOTAL tag" then a line
 * "K RUNS" for each basic block K that ran in it (instrument.py's numbering; META.json says what each is).
 * SOUND: the left channel as app_audio wrote it, 16-bit little-endian raw, 44.1 kHz (to hear or check a scenario). */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ms20.h"

extern void (*const bc_audio)(int32_t *, uint32_t);
extern ms20_t *const bc_syn;
extern const uint32_t bc_frame_ticks, bc_half, bc_latency;
extern void bc_anchor(uint32_t t);
extern void bc_midi(uint8_t st, uint8_t d1, uint8_t d2, uint32_t t);
extern int bc_knob(uint32_t i, uint32_t v, uint32_t t);
extern int bc_cable(uint32_t c, uint32_t end, uint32_t jack, uint32_t t);
extern int bc_load(const ms20_patch_t *p, uint32_t t);
extern void bc_drain(void);
extern uint64_t __bc_cnt[];
extern const uint32_t __bc_nbb;
extern const uint32_t __bc_ninstr[];

enum { E_MIDI, E_CABLES, E_KNOB, E_NAN, E_SCOPE };
typedef struct { uint32_t call; int op; int32_t a[16]; } ev_t;

static void die(const char *m) { fprintf(stderr, "driver: %s\n", m); exit(2); }

/* the stamp that has an event played at the first frame of call C: half b = C / calls a half, its anchor (b + 1)
 * halves' ticks (as tests/host.c has it); bc_latency frames before, the middle of the frame */
static uint32_t stamp(uint32_t call)
{
    uint32_t calls = bc_half / 32u, b = call / calls, f = (call % calls) * 32u;
    return (b + 1u) * bc_half * bc_frame_ticks + (uint32_t)(((int32_t)f + (int32_t)bc_half - (int32_t)bc_latency) * (int32_t)bc_frame_ticks)
           + bc_frame_ticks / 2u;
}

static uint8_t cur_cab[MS_NCABLE][2];
static void set_cables(const int32_t *c, uint32_t t)
{
    uint32_t k, e;
    for (k = 0; k < MS_NCABLE; k++)
        for (e = 0; e < 2u; e++)
            if (cur_cab[k][e] != (uint8_t)c[2 * k + e]) {
                cur_cab[k][e] = (uint8_t)c[2 * k + e];
                if (bc_cable(k, e, cur_cab[k][e], t)) die("the main loop's ring is full");
            }
}

typedef struct { int64_t block; uint64_t total; uint64_t *runs; } snap_t;

static void keep(snap_t *s, int64_t block, uint64_t total, const uint64_t *delta, uint32_t nbb)
{
    if (!s->runs) s->runs = calloc(nbb + 1u, sizeof *s->runs);
    s->block = block;
    s->total = total;
    memcpy(s->runs, delta, (nbb + 1u) * sizeof *delta);
}

static void dump(FILE *f, const snap_t *s, const char *tag, uint32_t nbb)
{
    uint32_t k;
    if (!s->runs) return;
    fprintf(f, "block %lld %llu %s\n", (long long)s->block, (unsigned long long)s->total, tag);
    for (k = 1; k <= nbb; k++)
        if (s->runs[k]) fprintf(f, "%u %llu\n", k, (unsigned long long)s->runs[k]);
}

int main(int argc, char **argv)
{
    static int32_t out[512], mono[256];   /* (APP_MONO: app_audio writes mono; the hash and SOUND over both channels as before) */
    FILE *f, *fo, *fd = 0, *fs = 0;
    char line[1024];
    ev_t *ev = 0;
    size_t nev = 0, cap = 0, ei = 0;
    uint32_t nblocks = 0, warm = 0, b, c, k, i, nbb = __bc_nbb;
    int32_t pk[MS_NPARAM * 2 + MS_NCABLE * 2];
    int have_patch = 0;
    int32_t dumps[64];
    uint32_t ndump = 0;
    uint64_t *prev, *delta, hash = 1469598103934665603ull;
    snap_t lo = {-1, 0, 0}, hi = {-1, 0, 0}, ds[64];

    if (argc < 3) die("usage: driver EVENTS COUNTS [DUMP]");
    if (!(f = fopen(argv[1], "r"))) die("cannot read the events");
    while (fgets(line, sizeof line, f)) {
        char op[32];
        int n = 0, used;
        char *p = line;
        if (line[0] == '#' || line[0] == '\n') continue;
        if (line[0] == '@') {
            ev_t e;
            memset(&e, 0, sizeof e);
            if (sscanf(line + 1, "%u %31s%n", &e.call, op, &used) != 2) die(line);
            p = line + 1 + used;
            if (!strcmp(op, "midi")) e.op = E_MIDI;
            else if (!strcmp(op, "cables")) e.op = E_CABLES;
            else if (!strcmp(op, "knob")) e.op = E_KNOB;
            else if (!strcmp(op, "scope")) e.op = E_SCOPE;
            else if (!strcmp(op, "nan")) {
                e.op = E_NAN;
                while (*p == ' ') p++;
                e.a[0] = !strncmp(p, "lp", 2) ? 1 : !strncmp(p, "hp", 2) ? 2 : 0;
                goto add;
            } else die(line);
            while (n < 16 && sscanf(p, "%d%n", &e.a[n], &used) == 1) { n++; p += used; }
        add:
            if (nev == cap) { cap = cap ? 2 * cap : 1024; ev = realloc(ev, cap * sizeof *ev); }
            if (nev && ev[nev - 1].call > e.call) die("events out of order");
            ev[nev++] = e;
        } else if (sscanf(line, "%31s%n", op, &used) == 1) {
            p = line + used;
            if (!strcmp(op, "blocks")) nblocks = (uint32_t)atoi(p);
            else if (!strcmp(op, "warm")) warm = (uint32_t)atoi(p);
            else if (!strcmp(op, "dump") && ndump < 64) dumps[ndump++] = atoi(p);
            else if (!strcmp(op, "patch")) {
                while (n < (int)(sizeof pk / sizeof pk[0]) && sscanf(p, "%d%n", &pk[n], &used) == 1) { n++; p += used; }
                if (n != (int)(sizeof pk / sizeof pk[0])) die("patch: 36 knobs, 36 sixteenths, 16 jacks");
                have_patch = 1;
            } else die(line);
        }
    }
    fclose(f);
    if (!(fo = fopen(argv[2], "w"))) die("cannot write the counts");
    if (argc > 3 && !(fd = fopen(argv[3], "w"))) die("cannot write the dump");
    if (argc > 4 && !(fs = fopen(argv[4], "wb"))) die("cannot write the sound");
    for (i = 0; i < ndump; i++) ds[i].block = 0, ds[i].runs = 0;

    if (have_patch) {
        static ms20_patch_t p;
        for (k = 0; k < MS_NPARAM; k++) { p.p[k] = (uint8_t)pk[k]; p.f[k] = (uint8_t)pk[MS_NPARAM + k]; }
        memcpy(p.name, "BLOCKCOUNT", 11);
        for (k = 0; k < MS_NCABLE; k++) {
            p.cable[k][0] = cur_cab[k][0] = (uint8_t)pk[2 * MS_NPARAM + 2 * k];
            p.cable[k][1] = cur_cab[k][1] = (uint8_t)pk[2 * MS_NPARAM + 2 * k + 1];
        }
        if (bc_load(&p, stamp(0))) die("the preset's mailbox is busy");
    }
    prev = calloc(nbb + 1u, sizeof *prev);
    delta = calloc(nbb + 1u, sizeof *delta);
    for (b = 0; b < nblocks; b++) {
        uint64_t total;
        int32_t rel;
        memcpy(prev, __bc_cnt, (nbb + 1u) * sizeof *prev);
        memset(out, 0, sizeof out);                 /* (platform.c: the half buffer zeroed, then 8 calls of 32) */
        memset(mono, 0, sizeof mono);
        {                                           /* the half's events into the rings (the main loop's: what the
                                                       render does not count), its clock */
            uint64_t t0 = __bc_cnt[0];
            uint32_t ej;
            for (ej = ei; ej < nev && ev[ej].call < (b + 1u) * 8u; ej++) {
                const ev_t *e = &ev[ej];
                uint32_t t = stamp(e->call);
                switch (e->op) {
                case E_MIDI: bc_midi((uint8_t)e->a[0], (uint8_t)e->a[1], (uint8_t)e->a[2], t); break;
                case E_CABLES: set_cables(e->a, t); break;
                case E_KNOB: if (bc_knob((uint32_t)e->a[0], (uint32_t)e->a[1], t)) die("the main loop's ring is full"); break;
                }
            }
            bc_drain();
            bc_anchor((b + 1u) * bc_half * bc_frame_ticks);
            if (__bc_cnt[0] != t0) die("the main loop's work was counted: it reaches code the render runs");
        }
        for (c = 0; c < 8u; c++) {
            uint32_t call = b * 8u + c;
            uint64_t t0 = __bc_cnt[0];
            while (ei < nev && ev[ei].call <= call) {
                const ev_t *e = &ev[ei++];
                switch (e->op) {
                case E_NAN:
                    if (e->a[0] == 1) bc_syn->lp.s1 = NAN;
                    else if (e->a[0] == 2) bc_syn->hp.s1 = NAN;
                    else bc_syn->out_lp = NAN;
                    break;
                case E_SCOPE:
                    bc_syn->scope_src[0] = (uint8_t)e->a[0];
                    bc_syn->scope_src[1] = (uint8_t)e->a[1];
                    bc_syn->scope_trig = (uint8_t)e->a[2];
                    bc_syn->scope_div = (uint16_t)e->a[3];
                    break;
                }
            }
            if (__bc_cnt[0] != t0) die("the main loop's work was counted: it reaches code the render runs");
            bc_audio(mono + 32u * c, 32u);
        }
        for (i = 0; i < 256u; i++) out[2u * i] = out[2u * i + 1u] = mono[i];
        for (k = 0; k <= nbb; k++) delta[k] = __bc_cnt[k] - prev[k];
        total = delta[0];
        for (i = 0; i < 512u; i++) {
            uint32_t v = (uint32_t)out[i];
            for (k = 0; k < 4u; k++) { hash ^= (v >> (8u * k)) & 255u; hash *= 1099511628211ull; }
            if (fs && !(i & 1u)) {
                int32_t x = out[i] > 32767 ? 32767 : out[i] < -32767 ? -32767 : out[i];
                fputc(x & 255, fs);
                fputc((x >> 8) & 255, fs);
            }
        }
        rel = (int32_t)b - (int32_t)warm;
        fprintf(fo, "%d %llu%s\n", rel, (unsigned long long)total, rel < 0 ? " w" : "");
        if (fd && rel >= 0) {
            if (!lo.runs || total < lo.total) keep(&lo, rel, total, delta, nbb);
            if (!hi.runs || total > hi.total) keep(&hi, rel, total, delta, nbb);
        }
        if (fd)
            for (i = 0; i < ndump; i++)
                if (dumps[i] == rel) keep(&ds[i], rel, total, delta, nbb);
    }
    fprintf(fo, "hash %016llx\n", (unsigned long long)hash);
    fclose(fo);
    if (fd) {
        dump(fd, &lo, "min", nbb);
        dump(fd, &hi, "max", nbb);
        for (i = 0; i < ndump; i++) dump(fd, &ds[i], "asked", nbb);
        fclose(fd);
    }
    if (fs) fclose(fs);
    return 0;
}
