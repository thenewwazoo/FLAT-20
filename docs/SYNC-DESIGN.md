# FLAT-20 Design: Audio Sync Output (Pocket Operator / Volca) & MIDI Clock Sync

This document specifies how to add **analog audio click sync output** (Pocket Operator / Korg Volca compatible) and **MIDI clock (`0xF8`) sync** to FLAT-20 on the M-VAVE FM-1, covering the DSP engine, audio ISR, global settings UI, macOS companion app, and tests.

> **Revised (Dec 2026).** Section 1 is the design as built. The implementation notes from section 3 on predate the
> revision: `SYNC OUT` was `PATCH` / `MG` / `MIDI` (`sync_mode`), and `0xFA` fired a pulse. Where they differ, the
> code (`flat20.c`, `ms20.h`) and `tests/sync_test.py` are authoritative.

---

## 1. Goals & User-Facing Behavior

1. **Pocket Operator / Korg Volca audio sync output on the FM-1's stereo 3.5 mm jack:**
   - Standard PO/Volca stereo split: **Left channel = sync click**, **Right channel = mono synth audio** (PO Sync Mode `SY4`/`SY5` takes Left = sync, Right = audio pass-through).
   - **Full-scale click bypassing `MASTER`:** `platform.c` scales the DAC in software via `master_q12`. The sync pulse on Left must bypass `master_q12` and output full-scale (`+32767 << 7` for 2.5 ms = 110 frames @ 44.1 kHz, `0` otherwise) so turning `MASTER` down never drops the pulse below a PO/Volca's trigger threshold.
   - **USB audio stays pure mono:** `uac_tap1` continues to receive the mono synth audio (`q[]`), never sync clicks.
   - **Off by default:** When sync output is inactive, both Left and Right carry the mono synth signal as today.

2. **Full modular patch-panel integration (two new FM-1 jacks, marked `*`):**
   - **`MIDI CLK *` (`SRC_MIDI_CLK`, output):** 2 PPQN S-trigger output (+5 V idle, pulls to 0 V for 2.5 ms every 12 incoming `0xF8` MIDI clock ticks). `0xFA` Start only resets the count: the first `0xF8` after it is the downbeat and pulses (a pulse at the `0xFA` as well would step a PO twice at a start). Patchable anywhere on the panel: `TRIG IN` (clocked envelopes), `S&H CLOCK` (tempo-synced S&H).
   - **`SYNC OUT *` (`DST_SYNC_OUT`, input):** the left channel, as a jack. **Normalled to `MIDI CLK *`** (as `LINE OUT *` is to `SIGNAL OUT`): with nothing plugged in, it carries the incoming tempo at 2 PPQN. A cable overrides the normal: MS-20 S-trigger input (100 kΩ pull-up to +5 V, falling-edge Schmitt trigger at 2.0 V low / 2.5 V high), a 2.5 ms pulse on every downward crossing. Only while GLOBAL `SYNC OUT` is `ON`: with it `OFF` the left channel is the sound, cable or not, so loading a preset never turns it into clicks. Cables that make sense:
     - `MG OUT SQUARE` → `SYNC OUT *` (fires on +5 V → 0 V, in phase with `mg_up` 0 → 1 and LED1)
     - `MG OUT TRIANGLE` → `SYNC OUT *` (oscillates ±2.7 V, crosses 2.0 V once per cycle)
     - `KBD TRIG OUT` → `SYNC OUT *` (step-advances a PO/Volca on every key press)
     - `ESP TRIG OUT` → `SYNC OUT *` (audio-driven stepping)
     - `SWITCH` (`REC`) → `SYNC OUT *` (tap-to-step)
     - (`MIDI CLK *` → `SYNC OUT *`: the normal; no cable needed)

3. **Global settings overlay on `BTN_GLO` (convenience + MG MIDI clock sync):**
   - Pressing **`GLO`** toggles a global settings overlay (leaving `NPAGE = 10` and `PG_PATCH = 9` unchanged so `VIEW` SysEx and `fm1_record.py` replays stay compatible).
   - The FM-1 has one tempo: the incoming MIDI clock (USB or the TRS jack). Three settings, persisted in `set` (flash settings sector), each row showing all its options:
     - **`SYNC OUT` (`OFF` / `ON`, default `OFF`):** `ON`: the left channel is `SYNC OUT *` (above), the right the synth. It sends the tempo, never the MG: its pulse rate does not depend on `MG CLOCK` or the MG's knobs. (No MIDI clock out: the FM-1 has no tempo of its own to send.)
     - **`MG CLOCK` (`FREE` / `MIDI`, default `FREE`):**
       - `FREE`: 100% authentic free-running analog MG (0.1–20 Hz).
       - `MIDI`: `MG FREQUENCY` becomes `RATE`: a detent a note value, 13 of them (`4/1` four bars … `1/4` a beat … `1/32`; `D` dotted, `T` triplet), its scale on the screen and on the Mac's panel showing them. While `0xF8` clock arrives, the MG runs 3 % slow and starts over at each of its note value's downbeats, counted in clocks from `0xFA` Start (so a cycle always ends cut, never found already begun). **`MG WAVE FORM` still shapes the saw/tri/ramp asymmetry** by scaling `mg_su` and `mg_sd` together. Falls back to free-running analog if no `0xF8` arrives for ~1.5 s.
     - **`MG PHASE` (`START` / `PEAK`, default `START`):** what the downbeat is in the MG's cycle: the bottom, rising (`START`), or the top, falling (`PEAK`).
   - STATE's flags (`ms20_link.h`) carry `MG CLOCK` (bit 3) and `SYNC OUT` (bit 4): the Mac's panel draws the MG's scale to match and `SYNC OUT *`'s normal while it is in use.

---

## 2. Non-Negotiable Hardware & Build Rules

Read `docs/RULES.md` before editing. In particular:

- **NEVER modify `firmware/src/usb.c` (`sie_wr`/`sie_rd`) or `firmware/loader/*`.** Inlining or altering SIE timing in `usb.c` breaks EP1 RX in the update loader (`ota.bin`). `usb.c` and `midi_uart.c` *already* deliver `0xF8`, `0xFA`, `0xFB`, `0xFC` into `midi_in_q` (see `usb.c:763` and `midi_uart.c:42`).
- **`float` ONLY inside `app_audio()` and `ms20.h`.** The main loop and `fm1_timer5_irq` must stay strictly integer-only (ISRs do not save FPU state).
- **No `double`, no `libm`, no 64-bit division, no `memcpy` inside `FM1_HOT` (`.ram_code`) functions.**
- **RAM budget:** `RAM` (`.ram_code + .data + .bss`) is currently ~93.3 KB of 98,304 B (~5 KB free). Keep new state tiny; do not add large lookup tables to `.ram_rodata` or `.bss`.
- **CPU budget:** Keep worst-case per-block cost unchanged (`tests/run_tests.sh` enforces `tools/blockcount --limit 1250000`, currently ~1,076,509 on `retrig/CRAZY`). All new sync/clock logic must be O(1) integer or per-block arithmetic (~0% CPU).

---

## 3. Detailed Implementation Plan

### 3.1 DSP Engine (`firmware/src/ms20.h`)

#### A. New patch panel jacks
1. Append `SRC_MIDI_CLK` to the `SRC_*` enum right after `SRC_VCO2` (so `MS_NSRC` increases from 23 to 24; existing jack numbers stay identical):
   ```c
   SRC_VCO1, SRC_VCO2, SRC_MIDI_CLK, MS_NSRC
   ```
   In `MS_ROUT[MS_NSRC]`:
   ```c
   [SRC_MIDI_CLK] = 1000.f, /* FM-1 virtual MIDI clock S-trigger output (2 PPQN) */
   ```
2. Append `DST_SYNC_OUT` to the `DST_*` enum right after `DST_LINE_OUT` (so `MS_NDST` increases from 17 to 18):
   ```c
   DST_ESP_IN, DST_LINE_OUT, DST_SYNC_OUT, MS_NDST
   ```
   In `MS_TERM[MS_NDST][2]`:
   ```c
   [DST_SYNC_OUT] = {5.f, 100e3f}, /* FM-1 audio sync trigger input: 100 k pull-up to +5 V */
   ```
   Because `MS_JACK_IN(d) = MS_NSRC - 1 + d`, adding `SRC_MIDI_CLK` shifts input jack numbers by +1. All firmware, host tools (`tools/fm1_patch.py`), and generated Swift code derive jack IDs from `ms20.h` (see §3.4).

#### B. New fields in `ms20_t`
Add compact fields to `ms20_t` (zero-initialized by `ms20_init`, except `sync_hi = 1`):
```c
/* Audio sync output & MIDI clock */
uint32_t midi_clk_rem;  /* 88.2 kHz samples left in SRC_MIDI_CLK 2.5 ms low pulse (220 samples) */
uint32_t sync_rem;      /* 44.1 kHz frames left in Left-channel 2.5 ms sync pulse (110 frames) */
uint32_t sync_mask;     /* bit f (0..31) = 1 if frame f of last ms20_run call outputs sync pulse */
float mg_midi_hz;       /* incoming MIDI beat frequency (quarter-notes/sec); 0 = no clock */
uint8_t sync_hi;        /* DST_SYNC_OUT Schmitt trigger state (1 at rest >= 2.5 V) */
uint8_t sync_mode;      /* global SYNC OUT: 0 = PATCH, 1 = MG, 2 = MIDI */
uint8_t sync_on;        /* output flag for platform.c: Left channel carries sync this call */
uint8_t mg_midi_en;     /* global MG CLOCK: 0 = FREE, 1 = MIDI */
```
In `ms20_init(ms20_t *s)`: set `s->sync_hi = 1;`.

#### C. Musical clock divisions for MG MIDI sync
Define a static `FM1_HOTDATA` table of 13 monotonic beat-to-cycle multipliers (cycles per quarter-note beat), indexed by `(pt->p[P_MG_RATE] * 13u) >> 7` (clamped to `0..12`):

| Index | Division | Cycles / beat (`MG_DIV[i]`) | Label (for UI) |
| --- | --- | --- | --- |
| 0 | 4 bars (16 beats) | `0.0625f` | `"4/1"` |
| 1 | 2 bars (8 beats) | `0.125f` | `"2/1"` |
| 2 | 1 bar (4 beats) | `0.25f` | `"1/1"` |
| 3 | Half note | `0.5f` | `"1/2"` |
| 4 | Dotted quarter | `0.6666667f` | `"1/4D"` |
| 5 | Quarter note | `1.0f` | `"1/4"` |
| 6 | Dotted eighth | `1.3333333f` | `"1/8D"` |
| 7 | Quarter triplet | `1.5f` | `"1/4T"` |
| 8 | Eighth note | `2.0f` | `"1/8"` |
| 9 | Eighth triplet | `3.0f` | `"1/8T"` |
| 10 | Sixteenth note | `4.0f` | `"1/16"` |
| 11 | Sixteenth triplet | `6.0f` | `"1/16T"` |
| 12 | Thirty-second note | `8.0f` | `"1/32"` |

At the start of `ms20_run()`, after reading `mg_su = s->blk_v[0]; mg_sd = s->blk_v[1];`:
- If `s->mg_midi_en && s->mg_midi_hz > 0.f`:
  - `float f_want = ms_clamp(s->mg_midi_hz * MG_DIV[div_idx], 0.05f, 40.f);`
  - The analog MG's natural frequency from `mg_su`, `mg_sd` is `f_cur = (mg_su * mg_sd) / (2.f * MG_TH * (mg_su + mg_sd)) * MS_FS`.
  - Compute `float scale = f_want * (2.f * MG_TH * (mg_su + mg_sd)) / (mg_su * mg_sd * MS_FS);` (once per 32-frame call, not per sample!).
  - Multiply `mg_su *= scale; mg_sd *= scale;`.
  - This hits the exact MIDI-synced frequency while preserving the exact `MG WAVE FORM` rise/fall duty cycle!

#### D. Per-sample sync & `SRC_MIDI_CLK` inside `ms20_run()`
- Before the sample loop:
  ```c
  uint32_t smask = 0u, sync_plug = nets->plug[DST_SYNC_OUT];
  s->sync_on = (uint8_t)(sync_plug || s->sync_mode != 0u);
  ```
- Inside the 88.2 kHz sample loop:
  1. **MG rising edge (`s->mg_up` transitions `0 -> 1`):**
     ```c
     if (!sync_plug && s->sync_mode == 1u) s->sync_rem = 110u;
     ```
  2. **`SRC_MIDI_CLK` output voltage** (before net summing):
     ```c
     if (s->midi_clk_rem) { s->midi_clk_rem--; s->sv[SRC_MIDI_CLK] = 0.f; }
     else s->sv[SRC_MIDI_CLK] = 5.f;
     ```
  3. **`DST_SYNC_OUT` Schmitt trigger** (right after net summing):
     ```c
     if (sync_plug) {
         float sv = s->nv[nets->net[DST_SYNC_OUT]];
         if (s->sync_hi && sv < 2.0f) { s->sync_hi = 0; s->sync_rem = 110u; }
         else if (!s->sync_hi && sv > 2.5f) s->sync_hi = 1;
     }
     ```
  4. **Output frame pulse bitmask** (inside `if (i & 1u)` where `out[i >> 1]` is written):
     ```c
     if (s->sync_rem) {
         uint32_t fi = i >> 1;
         if (fi < 32u) smask |= 1u << fi;
         s->sync_rem--;
     }
     ```
- After the sample loop: `s->sync_mask = smask;`.

*(Note: verify `ms20_run` stays clean on `tools/blockcount`—when `sync_plug == 0` and `sync_rem == 0`, this adds ~4 instructions/sample.)*

---

### 3.2 Audio Output Split (`firmware/src/platform.c`)

In `fm1_alnk0_irq()` (around `platform.c:493`, inside `#ifdef APP_MONO`):
- Define optional hooks before `#include "platform.c"` in `flat20.c`:
  ```c
  #define APP_SYNC_ON()   (syn.sync_on)
  #define APP_SYNC_MASK() (syn.sync_mask)
  ```
- In `platform.c`, after `app_audio(q, 32u);`:
  ```c
  #ifdef APP_SYNC_ON
  uint32_t sync_on = APP_SYNC_ON();
  uint32_t sync_mask = sync_on ? APP_SYNC_MASK() : 0u;
  #endif
  for (i = 0; i < 32u; i++) {
      int32_t v = (q[i] * master_q12) >> 12;
      v = v > 32767 ? 32767 : v < -32767 ? -32767 : v;
      q[i] = v;
  #ifdef APP_SYNC_ON
      if (sync_on) {
          o[2u * b + 2u * i] = (sync_mask >> i & 1u) ? (32767 << 7) : 0; /* L: full-scale sync */
          o[2u * b + 2u * i + 1u] = v << 7;                              /* R: mono synth */
      } else
  #endif
      o[2u * b + 2u * i] = o[2u * b + 2u * i + 1u] = v << 7;
  }
  ```
- `UAC_ONLY(uac_tap1(q, 32u));` remains completely untouched, so USB audio always streams clean mono synth audio.
- **ROM-address check (`docs/RULES.md`):** Note `32767 << 7 = 0x003FFF80` (positive, well clear of `0xFFC00000..0xFFCFFFFF`).

---

### 3.3 MIDI Clock Tracking & `GLO` Settings UI (`firmware/src/flat20.c`)

#### A. MIDI Clock (`0xF8` / `0xFA` / `0xFB` / `0xFC`) in the audio ISR
In `usb.c:763` and `midi_uart.c:42`, realtime messages arrive in `midi_in_q` with `cin == 0xFu` (`cable = 0` USB, `cable = 1` TRS) and `st = p >> 8 & 255u` (`0xF8` Clock, `0xFA` Start, `0xFB` Continue, `0xFC` Stop), stamped with 24 MHz `TIMER4` ticks in `midi_in_t`.

Track MIDI clock state in `ev` (owned exclusively by the audio ISR):
- `uint32_t clk_last_t, clk_dt, clk_cnt, clk_seen;` (all integer ticks; `clk_dt` in TIMER4 ticks per `0xF8`, smoothed with IIR `clk_dt += ((int32_t)dt - (int32_t)clk_dt) >> 3`).
- In `ev_block()` (within the branchless slot loop or right after decoding `take` / `st` / `mn`):
  - `f8 = take & (mn ^ 1u) & (st == 0xF8u)`
  - `fa = take & (mn ^ 1u) & (st == 0xFAu)`
  - `fc = take & (mn ^ 1u) & (st == 0xFCu)`
  - Queue clock pulses / start resets for the corresponding 32-frame call (or record per-call flags in `ev.clk_pulse` / `ev.clk_start` bitmasks indexed by `ci = f >> 5` so they fire at the right 32-frame call!).
  - On `0xFA` (Start): `clk_cnt = 0`; set `syn.midi_clk_rem = 220u` (2.5 ms @ 88.2 kHz); if `syn.sync_mode == 2u && !syn.nets.plug[DST_SYNC_OUT]` set `syn.sync_rem = 110u`; if `syn.mg_midi_en` reset `syn.mg = -MG_TH; syn.mg_up = 1;`.
  - On `0xF8` (Clock):
    - If `clk_seen`: `dt = t - clk_last_t`; if `dt` is within valid BPM range (~20–300 BPM, i.e., `33333 <= dt <= 500000` ticks at 24 MHz): update smoothed `clk_dt` and publish `syn.mg_midi_hz = 1000000.f / (float)clk_dt;` (since `24e6 / (24 * clk_dt) = 1e6 / clk_dt` Hz).
    - `clk_last_t = t; clk_seen = 1; clk_timeout = 0;`
    - If `clk_cnt % 12u == 0u` (2 PPQN): set `syn.midi_clk_rem = 220u`, and if `syn.sync_mode == 2u && !syn.nets.plug[DST_SYNC_OUT]` set `syn.sync_rem = 110u`.
    - `clk_cnt++;`
  - Timeout: increment `clk_timeout` each half-buffer (5.8 ms); if `clk_timeout > 260u` (~1.5 s without `0xF8`), clear `syn.mg_midi_hz = 0.f; clk_seen = 0;`.
  - Publish `pub_bpm10` (volatile integer `BPM * 10`, e.g. `1200` for `120.0 BPM`, `0` when unlocked) from `ev_publish()` so the integer-only main loop can display BPM on the MG graph and `GLO` overlay without touching `float`.

#### B. Global Settings (`set`) & `BTN_GLO` Overlay
1. Extend `set` in `flat20.c:795`:
   ```c
   static struct { uint8_t oct, preset, sync_mode, mg_midi; } set = {0, 1, 0, 0};
   ```
   Validate on load (`set.sync_mode > 2u || set.mg_midi > 1u` → reset to defaults `0, 0`).
   Propagate `set.sync_mode` and `set.mg_midi` to `syn.sync_mode` / `syn.mg_midi_en` (via volatile fields or `EVM_GLO` event through `mr_*` ring, consistent with single-writer rules).
2. **`BTN_GLO` toggle (`glo_open`):**
   - Pressing `BTN_GLO` toggles `glo_open` (lights `BTN_GLO` LED while open; pressing any page jump button `HOME`/`FX`/`ENV`/`LFO`/`EDIT` or `SELECT` closes `glo_open`).
   - While `glo_open`:
     - Draw a clean MS-20-styled panel band + info area showing:
       - `KNOB 1`: `SYNC OUT` (`PATCH` / `MG` / `MIDI`)
       - `KNOB 2`: `MG CLOCK` (`FREE` / `MIDI`)
       - Status readout: current MIDI BPM (or `NO CLK`), and whether Left channel is active (`L: SYNC  R: AUDIO` vs `L+R: AUDIO`).
     - Turning `KNOB 1` / `KNOB 2` updates `set.sync_mode` / `set.mg_midi`, marks `set_dirty = 1`, and redraws.
   - Because `glo_open` is an overlay rather than a new `PAGE[]` entry, `NPAGE` stays `10` and `PG_PATCH` stays `9`, keeping `VIEW` SysEx, `tests/link_test.py`, and `tests/record_test.py` 100% compatible.
3. **MG Graph enhancement (`graph_mg`):**
   - When `set.mg_midi && pub_bpm10 > 0`, show the selected division (`"1/8"`, `"1/4T"`, etc.) and BPM in `gr_r` on the MG graph instead of free-running Hz.
4. **Patch jack names (`SRC_NAME`, `DST_NAME` in `flat20.c:568-575`):**
   - Append `"MIDI CLK *"` to `SRC_NAME` and `"SYNC OUT *"` to `DST_NAME`.

---

### 3.4 Companion App (`mac/`) & Schema Generation

1. **Regenerate Swift enums:**
   ```sh
   python3 tools/gen_link_swift.py --write
   ```
   This updates `mac/Sources/FlatLink/Generated.swift` (`Source.midiClk`, `Destination.syncOut`, `LinkFormat.sources = 24`, `LinkFormat.destinations = 18`).
2. **Place the two new jacks on the FM-1 strip (`mac/Sources/FlatPanelUI/Layout.swift`):**
   Currently at `y = 545`:
   - `VCO 1` at `x = 1040`, `VCO 2` at `x = 1110`, `LINE OUT` at `x = 1497`.
   - Add:
     - `.init(id: .output(.midiClk), center: CGPoint(x: 1180, y: 545), label: "MIDI CLK", legend: nil, extra: true)`
     - `.init(id: .input(.syncOut), center: CGPoint(x: 1380, y: 545), label: "SYNC OUT", legend: nil, extra: true, place: .at(-48, 0))` (adjust `x` / label offset if needed so it doesn't collide with `"TO THE MIXER"` text in `PanelView.swift:417`).
3. **Verify Mac app tests:** `cd mac && swift test` checks that every `Source` and `Destination` in `Generated.swift` has a `JackSpot` in `Layout.swift`.

---

### 3.5 Tests & Verification

1. **Engine unit tests (`tests/ms20_test.c`):**
   - **`DST_SYNC_OUT` with `MG OUT SQUARE`:** verify `sync_on == 1`, `sync_mask` fires a ~110-frame (2.5 ms) pulse once per MG cycle on the falling edge of `MG OUT SQUARE`, and `0` between pulses.
   - **`DST_SYNC_OUT` with `KBD TRIG OUT` and `SWITCH`:** verify a key press or momentary switch press fires a 2.5 ms sync pulse on `sync_mask`.
   - **`SRC_MIDI_CLK`:** verify idle voltage is +5 V, setting `midi_clk_rem = 220` pulls it to 0 V for 2.5 ms, and patching `SRC_MIDI_CLK -> DST_SYNC_OUT` fires `sync_mask`.
   - **MG MIDI clock sync:** with `mg_midi_en = 1` and `mg_midi_hz = 2.0f` (120 BPM), verify MG cycles at the exact divided rate (e.g. `1/4` = 2.0 Hz, `1/8` = 4.0 Hz) across multiple `P_MG_WAVE` settings while preserving waveform asymmetry.
   - **No regression:** all existing 197 checks pass with unchanged tolerances.
2. **Link & tool tests:**
   - `tests/link_test.py`: automatically reads `MS_NSRC` / `MS_NDST` from `ms20.h`; verify all 122 checks pass.
   - `tests/patch_tool_test.py`: lines 89–96 test an older firmware with `NDST - 1` inputs refusing the newest input jack—update the expected jack name check (`"SYNC OUT"` instead of `"LINE OUT"`, or test `NDST - 2` for `LINE OUT`).
3. **Full build + test suite (must pass with zero errors):**
   ```sh
   PATH="$PWD/.venv/bin:$PATH" ./build.sh
   PATH="$PWD/.venv/bin:$PATH" sh tests/run_tests.sh
   ```
4. **Hardware verification (FM-1):**
   - Flash with `.venv/bin/python -u tools/fm1_install.py build/flat20.fwsc --yes`.
   - Verify CPU load did not regress: `.venv/bin/python tools/fm1_cpu.py --builtin --patch tools/torture/crazy.json --retrigger --usb-audio --seconds 2`.
   - Verify sync click on Left channel and clean audio on Right channel (and clean mono over USB audio) with a Pocket Operator, Volca, or scope/recording.
