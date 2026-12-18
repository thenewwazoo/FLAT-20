# Engine CPU: optimization plan (draft, not committed)

## Where it stands

- The FM-1 shows **135 %** on the INIT preset with the `parts-audit` engine (4ede538). One 256-frame block over 100 % is an
  audible dropout, so the budget is the **peak**, not the average.
- Host timings (tests/render.c, Apple silicon, ms of CPU per second of audio; ratios are what carry over, not absolutes):

  | Patch | 0.5.1 (59a21d4) | checkpoint (9043d92) | parts-audit (4ede538) |
  |---|---|---|---|
  | INIT-like, one VCO | 11.9 | 13.4 | 19.6 |
  | both filters at high PEAK | 11.8 | 13.3 | 19.7 |
  | DFAM patch (ESP, mod VCA, 5 cables) | 15.2 | 16.2 | 20.8 |
  | 8 cables (ESP, S&H, MG, EGs into filters) | 15.2 | 16.0 | 21.0 |
  | ESP TRIG OUT into TRIG IN, mod VCA into FREQ | 14.4 | 15.2 | 23.1 |

  By the INIT ratio, 0.5.1 was already about 82 % on the device: tight before the audit.
- The load depends on circuit state, not on sound: VOLUME 0 costs the same as full volume, and INIT at rest (no key) costs
  ~12 % more than with a key held, because D11's diode is solved while KBD TRIG OUT is high. Load can be measured silently.

## Profile (INIT, host, inlining off: shares are indicative)

| Share | Where |
|---|---|
| ~31 % | the per-sample loop's own code: EGs, keyboard trigger, MG, the VCA's Newton step (a division), knob glides |
| ~17 % | the two KORG35 Newton solves, mostly `ms_exp2` inside them |
| ~10 % | `ms20_dout` / `ms_d1555`: D11 (KBD TRIG OUT) and D14 (MG rectangle) solved every sample, neither jack patched |
| ~5 % | `eg_diode` (EG1's delay node, C42) |
| ~5 % | the noise generator and its random numbers |
| ~6 % | VCO band-limiting and waveforms |

## Constraints

- **It must play like a real MS-20, crazy patches included.** The worst case is everything active at once: 8 cables, the
  ESP clipping, both filters singing, INITIAL GAIN through D22, every diode-solved output patched, EG1's DELAY and HOLD
  charging. That patch, not INIT, has to fit.
- **"Slow" circuits get audio-rate inputs on a real MS-20:** VCO outputs, the MG rectangle or ESP TRIG into TRIG IN
  (audio-rate EGs, EGs as oscillators), S&H clocked from a VCO, audio into the ESP by design, comparators switching at audio
  rate. These stay at the full rate (88.2 kHz). No blanket control-rate decimation.
- **Skipping idle circuits helps typical patches but not the worst case**: the budget cannot rely on skips.
- **No accuracy traded for speed silently.** Where a step trades some, the doc says so with numbers, and the owner decides.

## Steps

0. **Measure on the device.** Add `cpu_peak` (the render's peak time per 256 frames, of 5800 us) to the STATE SysEx so
   `tools/fm1_patch.py read` reports it. Define a set of **torture patches** (below) and record the peak for each, with no
   key and with a key held via MIDI at VOLUME 0, before and after every step. Nothing below is credible without this.
1. **No diode solves for unpatched jacks** (D11 KBD TRIG OUT, D14 MG rectangle, D1 ESP TRIG OUT): an open jack's voltage
   has a closed form; with the source at a rail, cache the result until the source moves. No behaviour change: tests
   bit-identical. Host estimate about -10 % on INIT.
2. **Fixed-cost diode switching.** When D11 / D14 / D1 switch, the patch nets are rebuilt. ESP TRIG OUT can switch at audio
   rate (a signal crossing the threshold every cycle), so several rebuilds can land in one block: a spike. Precompute each
   diode's two net states and swap between them. Also bound the one-off cost of a cable change mid-performance.
3. **Cheaper per-sample solves, at the full rate.** Closed-form exponential updates wherever a stage is linear at that
   moment (Q20 off, D25 off, ...), instead of Newton; reciprocals refreshed only when their inputs change; the VCA's
   per-sample division as a multiply by a cached reciprocal.
4. **KORG35 Newton.** One exponential and its reciprocal per sinh; a better first guess; see whether an iteration can go
   while the final step stays at full accuracy. Bar: output within a stated error of the current render, the
   self-oscillation threshold and level unchanged.
5. **A cheaper `ms_exp2` / `ms_log2` where full accuracy isn't needed** (inside Newton iterations: 4-5 terms instead of 8),
   the last step at full accuracy.
6. **Control rate only for what is physically slow whatever drives it:** the knob glides, perhaps the photocell's own
   3 ms / 40 ms response (its LED current still at audio rate).

## Torture patches (to define in step 0)

- INIT, no key / key held.
- 8 cables, everything active: e.g. white:espin, espbpf:extin, esptrig:trig, vco1:shclock, sh:total, eg2rev:lpcut,
  mvca:freq, wheel:gain (INITIAL GAIN through D22), both PEAKs at 10, ESP SIGNAL LEVEL clipping, DELAY and HOLD charging.
- Audio-rate triggers: vco2:trig with ATTACK / RELEASE at 0 (EGs as oscillators).
- ESP TRIG OUT at audio rate (a loud tone into the ESP, TRIG OUT patched): many D1 switchings per block.
- Repatching while playing (cable changes over MIDI while a key is held).

## Verification for every step

- Steps with no behaviour change (1, and the reciprocal caching in 3): `tests/run_tests.sh` bit-identical.
- Others: the suite passes unchanged (no loosened tolerances), plus the demo pieces (scratchpad demo/) rendered before and
  after, with the largest difference in dB and any timing shift reported.
- Device: the torture set's peaks, before and after.
- Work routine: one subagent per step, checked, then a commit on `parts-audit`; nothing pushed.

## Expectation

INIT perhaps down to 75-85 %. Whether the worst torture patch fits under 100 % at full accuracy is the open question; if
it doesn't, the remaining options (an iteration fewer, a shorter exponential, a lower rate somewhere) are trade-offs to
decide with numbers.
