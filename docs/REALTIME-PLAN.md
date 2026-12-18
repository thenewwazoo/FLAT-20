# FLAT-20 as a real-time instrument: deterministic timing (plan for an agent starting from scratch)

## Goal, in the owner's words and ours

The owner: "an instrument that really should have completely deterministic behavior. Variation in timing, even tiny
variation, is going to be audible when playing live and trying to hit rhythm. One common approach to writing real-time
firmware is to make the computation chain branch-free, and this firmware seems like a pretty good candidate for that. I
don't care much about headroom - so long as it hits the time budget, it doesn't particularly matter if there's only 1 %
overhead, *especially* if the computation is deterministic."

Two separate things make an instrument's timing non-deterministic; this plan fixes both:

1. **When an event is heard.** A key press or a MIDI note must start sounding a *constant* time after it happened, to
   the sample. Today it doesn't (see "What is non-deterministic now", first item): this is the one players hear.
2. **How long a block takes to compute.** Each 256-frame block's compute time must not depend on the patch, the keys, the
   knobs or the signals. Variable compute time does not by itself move the sound in time (the output is buffered and
   rendered sample by sample), but it makes the worst case rare, hard to find and hard to test, and a rare overrun is an
   audible dropout. If every block costs the same, the one measurement *is* the worst case, and "fits the budget" is a
   fact, not a hope.

Done means: (a) every note / gate / CV event from the keys or MIDI takes effect at a fixed latency, to the sample, with
zero jitter, measured end to end; (b) the engine's per-block instruction count is the same for every patch, state and
input (the strong form; at worst, the same for every state of a given patch, and the patch-dependent part bounded and
fixed when the patch is loaded); (c) the device's measured block time has a spread that is only the hardware's (cache,
interrupts), reported as min / max over long runs; (d) the constant cost fits the 5800 us budget for 256 frames. Headroom
is not a goal: 1 % over the line is fine if it never moves.

The owner's other rules still hold (they are not negotiable): FLAT-20 is a **component-level model of the Korg MS-20**
built from the service-manual schematic and part data sheets. Never change the circuit model to save time, never fit to
recordings, no shortcuts (no fixed stand-ins, no omitted loads); never trade accuracy for speed without asking the owner
first, with numbers (error in dB, pitch in cents, timing in samples). It must play like a real MS-20, including crazy
patches: any jack can be patched to any jack, "slow" circuits get audio-rate inputs (VCOs into TRIG IN, S&H clocked by a
VCO, audio into the ESP), so nothing may be decimated to a control rate unless it is physically slow whatever drives it.

## The project, for a newcomer

- **Repo:** /Users/bmatt/Development/ms20-fm1. Work on branch `parts-audit` (or a branch from it). Commit each finished
  step there with a message whose last line is `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`. Never push.
  Untracked files that are the owner's and must be left alone: `.claude/`, `tests/record_test.py`, `tools/fm1_record.py`,
  `docs/OPTIMIZATION-PLAN.md`, this file. Commit only the files you changed, by name.
- **Read first:** README.md, docs/RULES.md (firmware rules: the audio interrupt's budget, what it may not do),
  docs/BUILDING.md, docs/API.md (platform, memory map, build switches), docs/MS20-CIRCUIT.md (every circuit block and
  its source; keep it true), docs/OPTIMIZATION-PLAN.md (the previous plan; its steps 0-8 are done).
- **Engine:** firmware/src/ms20.h, one header, single-precision float, no libm. `ms20_render(s, patch, ctl, out, n)`
  renders n frames at 44.1 kHz, running the circuits at 88.2 kHz (MS_FS, 2x oversampled) and decimating. The same file
  runs in the host tests (tests/ms20_test.c, tests/render.c) and the Mac app.
- **Firmware glue:** firmware/src/flat20.c (UI, keys, MIDI, presets, `app_audio`, the CPU meter), firmware/src/platform.c
  (the audio interrupt `fm1_alnk0_irq` asks `app_audio` for 32 frames at a time, 8 calls per 256-frame half buffer),
  firmware/src/usb.c (USB audio and MIDI), firmware/hal/ (hardware; only hal/ touches registers).
- **Memory / speed layout:** the audio interrupt, the engine and its tables run from RAM (`FM1_HOT` / `FM1_HOTDATA`,
  hal/fm1_cc.h; `.ram_code`, `.ram_rodata`; build switches FLAT20_RAMCODE / FLAT20_RAMDATA, both on by default). Any new
  function the render calls must be `FM1_HOT` or forced inline: the build fails on a direct call between RAM code and
  flash. No memcpy in RAM code (struct copies compile to it: write them field by field).
- **Build and test (both must pass after every step):**
  `cd /Users/bmatt/Development/ms20-fm1 && PATH="$PWD/.venv/bin:$PATH" ./build.sh && PATH="$PWD/.venv/bin:$PATH" bash tests/run_tests.sh`
  The build checks image size, RAM, register access, and the RAM-code calls. Test tolerances are never loosened; a moved
  expectation is explained from the circuit.
- **The device:** an M-VAVE FM-1 on USB. Install: `.venv/bin/python -u tools/fm1_install.py build/flat20.fwsc --yes`
  (~2 minutes; run it with its output to a log and watch it; it keeps working if interrupted mid-transfer only via its
  resume). Read the sound: `tools/fm1_patch.py read`; write one: `tools/fm1_patch.py write FILE.json`. Save the owner's
  current sound before experiments and put it back after (`fm1_cpu.py` does this itself).
- **CPU measurement on the device:** STATE carries the render's longest 256-frame block since the host's last CPU reset
  (us of 5800). `PATH="$PWD/.venv/bin:$PATH" python tools/fm1_cpu.py --builtin --seconds 3 --repatch` measures the
  torture patches (its BUILTIN list) with no key, a key held, and while repatching, at VOLUME 0 (load doesn't depend on
  sound), and restores the sound.
- **Where it stands** (device, peak % of budget, no key / key held / repatching; commit e215b49): INIT 58.6 / 69.3 / 62.0;
  EVERYTHING 87.5 / 89.1 / 93.3; AUDIO TRIG 67.0 / 68.3 / 67.0; ESP TRIG 75.7 / 84.1 / 77.4; DFAM 78.4 / 86.1 / 79.6.
  Known gap: the ESP TRIG torture patch barely exercises the ESP (on the host its output equals INIT's): replace it.
- **Host per-block measurement:** the previous agents measured instructions retired on the Mac with a per-basic-block
  counter (compile at -Os -ffp-contract=off, insert a counter into each basic block of the assembly, run a driver that
  calls `app_audio` as platform.c does: 8 calls of 32 frames per block). Calibration: device % ~= 110.3 % per million
  host instructions per block (fit within +-2.7 % on no-key / key-held cases). Those tools lived in a scratch folder
  that may be gone; rebuilding them into the repo is Phase 0.

## What is non-deterministic now

1. **Event timing (the audible one).** Keys and MIDI are handled in the main loop (flat20.c `app_main`: the key scan
   result and USB MIDI are polled there, `play()` / `stop()` set `ctl.note` / `ctl.gate`), and the engine reads `ctl` at
   the start of each 32-frame call. So an event takes effect at the next 32-frame boundary (0 .. 0.73 ms of jitter) after
   the main loop gets round to it, and the main loop also draws the screen (up to 115 KB over SPI), saves to flash (tens
   of ms with interrupts off: docs/RULES.md), and polls USB. Jitter: from under a millisecond to tens of ms. Also: the
   wheel, the knobs (MIDI CC / encoder) and the button go the same way.
2. **Compute time.** The previous optimization deliberately made cost depend on state. Each of these makes a block's
   cost vary (search ms20.h for them; the commit messages e9d5bb4 .. b7d358e describe them):
   - settled skips: the keyboard trigger's fast path once IC13 has settled; EG stages skipped while a sample would
     leave them unchanged (eg1_delay, eg2_edge, eg1_step, eg2_step); S&H skipped at a fixed point; VCO 2's waveform not
     computed while unheard; empty diode outputs worked out only when observed (`ms20_dlazy`); the scope's diode outputs
     only when shown;
   - caches recomputed on change: the diode-output solves (`ms20_dout` / `ms20_dsolve`), D22, the VCA's base current,
     the cutoffs, the modulation VCA's gain, the MG's FET solve, the ESP filter constants, the block constants
     (`ms20_bk`, by knob group), the nets (`ms20_nets_mk` rebuilds on a patch change: cables, six knobs, the wheel or
     button in a set; up to 8 diode-state rows);
   - conditional solves: the EG diodes as conductances when they can't move the result (`eg_dlin`), D4 only while it
     conducts, the diode table's Newton fallback outside its range (`ms_d1555t`), the ESP / modulation VCA / D22 run only
     when patched, the KORG35's exponential recomputed fully at each block's first sample;
   - ordinary data-dependent branches: comparators, the MG's direction, clamps, diode on/off, `if` around per-jack work,
     the NaN reset;
   - per-block work that depends on what changed (knob glides only for moving knobs, net rebuilds).
3. **Things that vary that you cannot remove:** interrupts that preempt the audio interrupt (the 10 kHz timer: key scan,
   uac_service), instruction-cache and memory timing, USB activity. Measure them (Phase 0) so they are known, and keep
   the audio interrupt's own path constant.

## Principles for the work

- **Compute everything, every sample, always.** Every circuit runs at its full rate whether patched, heard or seen:
  unpatched circuits drive their normals or are simply computed and not read. No settled-state skips, no lazy outputs, no
  "only when patched".
- **Branch-free arithmetic.** Replace data-dependent branches with computing both sides and selecting
  (`r = a + m * (b - a)` with m in {0, 1}, or bit-mask selects on the float's bits). Beware: the unselected side must
  never produce NaN or Inf (it would poison the select): clamp its inputs. Check the compiler: on this target
  (`-mcpu=r3 -mfprev1`, clang pi32v2) a ternary may still compile to a branch; read the disassembly (build/flat20.dis)
  of the hot loop and count branches; aim for none inside the per-sample loop except the loop itself and fixed-count
  loops.
- **Fixed iteration counts.** Every Newton runs the same number of steps always; every table covers its whole input range
  by construction (clamp the input) with no fallback branch.
- **Fixed per-block work.** All knob glides, all coefficient updates, every block, whether a knob moved or not.
- **Patch changes at fixed cost.** The nets / sets structure changes when the patch changes. Either (a) make the solve
  generic enough that a patch change is just new coefficients, recomputed every block at a fixed cost, or (b) a
  time-sliced builder that does the same fixed amount of work every block, always (even when nothing changed), and swaps
  in the new structure when it completes. Option (b) delays a cable change by a fixed number of blocks: state how many
  and how long (a real cable takes longer to plug in than 10 ms). Diode states switch by selecting precomputed rows
  (already fixed-cost).
- **Events at the sample.** Timestamp every event where it arrives (key scan in the timer interrupt; MIDI where USB
  hands it over), queue it lock-free (single writer, single reader, docs/RULES.md's volatile rules) to the audio
  interrupt, and apply it at its exact frame inside the render, at a constant latency (the smallest that always works:
  derive it from the worst queueing path; one 256-frame half buffer is the natural bound).
- **Exactness.** Where a change is mathematically the same, the output must be bit-identical or differ only by rounding
  (report the largest difference in dB and as a max sample error). Keep comments in ms20.h's style (part designators, why).

## Phases (each ends with build + all tests green, device numbers, and a commit)

### Phase 0: measure determinism (no engine change)
- Put the per-block instruction counter into the repo as a tool (e.g. tools/blockcount/ with a README): the basic-block
  instrumentation, the app_audio driver, a scenario runner (patches from fm1_cpu.py's BUILTIN translated, plus: note-ons,
  retriggers every 100 ms, legato, knob sweeps by CC, wheel, button, repatching, audio-rate triggers, ESP clipping, both
  filters singing, silence, NaN-reset). Output: per-block counts, min / max / spread per scenario and across all.
- Device: extend the CPU report with the **minimum** block time as well as the maximum (and, if cheap, a coarse histogram
  of block times) in STATE; teach fm1_cpu.py to print min / max / spread, and a `--long` mode (minutes, all scenarios).
  Measure the interrupts' contribution: run with the engine replaced by a constant-cost dummy of known length (a build
  switch) and record the spread.
- Event timing end to end: build a measurement. E.g. send MIDI notes from the Mac at known times while recording the
  FM-1's USB audio input (tools/fm1_record.py is the owner's untracked recording tool: read it, don't modify it; write
  your own if needed), and measure note-onset times against send times: report latency mean and jitter (std, min, max)
  over hundreds of notes, with the screen busy and idle. Also the hardware keys, if they can be driven (if not, measure
  scan-to-ctl in firmware with fm1_ticks and report it over the link).
- Fix the weak ESP TRIG torture patch (a loud audio tone into the ESP so TRIG OUT switches every cycle, its S&H moving).
- Add the owner's DFAM KICK patch to the torture set: tools/torture/dfam_kick.json (untracked; commit it in Phase 0;
  load it with `fm1_cpu.py --patch`). Measured on e215b49: 79.7 / **95.5** / 83.7 % (no key /
  key held / repatching), worse than every built-in patch, because it modulates: TOTAL at FM MG/T.EXT 8.6 from EG1 REV
  OUT, the LP cutoff from a fast MG (4.6) and EG2, both PEAKs near self-oscillation. The built-ins hold their knobs
  still, so the "recompute only when the input changes" caches (FM exponential, cutoffs and their tangents, the VCA's
  base current) never fire in them. Every torture patch should also exist in a modulated form (MG and EGs on every
  modulation input, fast).
- Deliverable: a baseline table (host per-block spread per scenario, device min / max, event latency and jitter).

### Phase 1: sample-accurate events
- Event queue from the sources to the audio interrupt with timestamps; the render applies each event at its frame
  (split the render at event frames, or pass an event list into ms20_render). Constant latency, zero jitter.
- MIDI CC / encoder / wheel values become timestamped events too (their glides then start at the right sample).
- Test on the host (events at chosen frames land at exactly those frames, latency constant) and on the device (Phase 0's
  end-to-end measurement: jitter at the measurement's resolution, i.e. zero samples).

### Phase 2: inventory and plan for compute-time constancy
- List every variable-cost construct in the render path (start from "What is non-deterministic now"; find the rest by
  reading the code and the disassembly: every branch in the per-sample loop), with its cost when taken / not taken
  (Phase 0 tool). Write the list into this file's appendix with the chosen fix for each. Show it to the owner before
  Phase 3 if any fix needs an accuracy trade.

### Phase 3: remove the skips and caches (compute everything, always)
- Expect the cost to rise toward (and the constant cost to become) the current worst case. Measure. If the constant cost
  exceeds the budget, stop and report to the owner with numbers before going further (the known options that trade
  accuracy are listed below; there may be others: none is to be taken without the owner's decision).

### Phase 4: branch-free solvers
- Selects instead of branches in the per-sample path: comparators, diode on/off, the MG's direction, clamps, the
  table's range (clamp instead of fallback), fixed Newton counts everywhere. Verify in the disassembly; verify
  bit-identity or rounding-level differences.

### Phase 5: fixed-cost patch changes
- Nets / sets: generic fixed-cost solve or the time-sliced builder (see Principles). Repatching must not change the
  block cost. State the cable-change delay if any.

### Phase 6: verify
- Host: per-block instruction count identical (or within a stated, explained few instructions) across every scenario and
  patch; a test in tests/run_tests.sh that fails if the per-block count varies.
- Device: min / max over a long run of all scenarios; the spread equals the dummy-engine spread (interrupts and cache
  only); the max under 100 % of the budget.
- Events: zero jitter end to end; latency constant and stated.
- Sound: renders of the torture patches and the demo pieces (render.c) before / after: rounding-level differences only
  (except event timing, which now lands at the right sample: report the shifts). Filter figures unchanged:
  self-oscillation threshold PEAK 8.873 at CUTOFF 5, CUTOFF 0 still singing (tests check these).
- Update docs: README (latency and determinism, the new CPU report), docs/API.md, docs/RULES.md (the new rules for code
  on the render path: branch-free, fixed cost, events through the queue), docs/MS20-CIRCUIT.md where it describes skips.

## If the constant cost doesn't fit

Report to the owner with numbers; don't choose. Known options from the previous work (device points of budget, error):
one KORG35 Newton step instead of two (-7 points; self-oscillation pitch at CUTOFF 10 drops by more than 5 semitones,
errors to -15.6 dB: likely unacceptable); the VCA's base current every 4th sample (-2 points, -43 dB); D22 every other
sample (-3 points, one case); the scope captured at half rate (-1 point, no audio change); the screen's scope off on the
patch page (-2..-4 points, no audio change). Not yet measured: what 2x oversampling buys and costs, per block (VCOs,
filters, VCA, decimator).

## Working method the owner expects

One sub-agent per phase (or per large step), given this file and the specifics; check its work yourself (read the
diff, re-derive key numbers, re-run the build and tests, spot-check renders byte for byte, measure on the device);
send it back until you agree; then commit. Report to the owner after each phase: what changed, device numbers, anything
needing their decision. Keep the owner's sound safe on the FM-1 (read it before, restore after).

## Appendix: inventory (Phase 2 fills this in)

Phase 2, on 02946df (host instructions per 256-frame block, tools/blockcount; "Δ" = forced always minus as-is on
idle/INIT; every fix prototyped as a compile switch and checked: the sound hash of all 151 scenarios unchanged, i.e.
every fix below is exact. Prototype: docs/realtime/phase2-prototype-ms20.diff, results docs/realtime/phase2-results.txt,
the WORST scenario docs/realtime/worst.ini.)

| # | Construct (ms20.h) | Depends on | Δ forced always | Fix |
|---|---|---|---|---|
| 1 | knob glide skip (1783-1795) | knobs moving | +2.6k | all 38 every call |
| 2 | ms20_bk only on change; MG FET Newton, ESP filter constants (1616-1748) | knobs, sets | +18.8k | every call |
| 3 | nets rebuild ms20_nets_mk (cables, 6 knobs, wheel / button in a set) | patch | 2.7k..14.5k a rebuild | fixed-count builder once a block (~15k), swap one block ahead (Phase 1's latency) |
| 4 | EG trials and settled skips (1831-1850 ...) | EG at rest / sustain | +27.5k | compute always |
| 5 | EG branches (eg1_delay, eg_diode, eg2_edge, eg2_step, C42) | gates, volts | +43.9k | both sides, select |
| 6 | ms_d1555t range: low return, high Newton fallback | diode volts | +0..1.5k | select; extend MS20_LW to t = 704, clamp |
| 7 | keyboard trigger kt_still / IC13 fast path; D11 nets_sel | keys | +33.9k | full path; row index |
| 8 | S&H standing still, clock | patch, state | +7.0k | always, select |
| 9 | ESP only when patched; its inner clips / D4 / TRIG / F-V crossing | patch, signal | +111.6k | always; selects; guarded denominators |
| 10 | VCO 2 unheard (v2q) | patch | +23.3k | always |
| 11 | diode outputs D11 / D14 / D1 (dout cache, dsolve, dlazy) | patch, diodes | +100k (inline) | solve all three every sample |
| 12 | D22 INITIAL GAIN (plug, caches) | patch, volts | +44.6k | always, dummy set |
| 13 | modulation VCA (plug, gain cache) | patch, CONTROL | +36.1k | always |
| 14 | FM exponential cache | modulation | +11.8k | always |
| 15 | cutoff caches | modulation | +35.8k | always |
| 16-17 | VCA base-current cache; transistor solve skipped under 1 fA; sn < 1e12 form | EG2, D22 | +62.5k | always, both forms, select |
| 18 | KORG35 exponential: exp2 or series by step size | transients | +63.6k | both, select (exp2 always: -37k but not exact, A1) |
| 19 | polyBLEP only near a step | pitch | +6.4k..26.6k | both corrections, select |
| 20 | VCO wave form switches | patch | +59.9k | all waves, select |
| 21 | scope trigger / capture | page, divider | +40.7k | capture every sample, advance by select |
| 22 | MG direction, D14 nets_sel | state | +18.1k | select, row index |
| 23 | net sums with patch-dependent counts; wiper, LINE OUT | patch | +183k | generic sum: 18 terms into 17 sets + a dummy |
| 24 | nets_sel row copies on diode flips | diodes | 100-300 a flip | tables per state, indexed |
| 25-26 | MS_IN / MS_TRIG / MS_JV and logic as branches | patch, state | small | safe index, select |
| 27-29 | NaN reset; call end; wheel / button rebuilds | rare / patch / controls | small | masks; 16 rows with the button |

Result: compute-everything-always (all the above, exact) measured 1.46-1.69 M a block; with the lean exact forms
1.41-1.49 M; estimated ~1.40 M fully optimised. Calibration fit on Phase 0's device numbers: device % = 11.95 + 94.32 x
M (residuals within 2.1 %): ~144 % of the budget (139-152 %). 100 % is ~0.93 M. Known accuracy trades (A1 KORG35 exp2
always -3.5 points: -48 dB at CUTOFF 10 self-oscillating; the plan's list ~18 points) do not close the ~44-point gap.
Also found: the current engine already overruns on the WORST scenario (1.009 M, ~107 % estimated; to check on the device).
Branch census (clang -S, pi32v2): ms20_render's per-sample loop has 195 conditional branches, ~181 of them from this
list; a ternary becomes a select (predicated) when both arms are in registers, a branch when an arm loads through an
index, divides, or picks a constant by a uint8 flag.
STOPPED HERE (plan: "if the constant cost exceeds the budget, stop and report to the owner"): decision needed.

## Owner's decision after Phase 2 (2026-12-14)

"I care a lot more about avoiding dropouts than I do about consuming CPU for no reason." Constant per-block cost is
dropped (it doesn't fit: ~144 %). The goal from here: no block ever over budget. Keep the engine's exact skips; judge
every change by the worst block; lower the worst case with exact (bit-identical) changes only; make the worst case
measured (host counter over every scenario, a long device run) and enforced by a test. Phase 1 (events at a constant
514 frames) stands. Phases 3-5 are replaced by: (W1) win back the event path's ~3.6 points; (W2) find the true worst
case on the device (the WORST scenario: ~107 % estimated on the host); (W3) exact savings aimed at the worst blocks,
cable changes at a small fixed cost; (W4) a test that fails if any scenario's worst block passes a set limit, and a long
device run of every scenario.

## Checkpoint (2026-12-18)

How every measurement above is run, the torture patches, and where it stands: [docs/realtime/TESTING.md](realtime/TESTING.md).
Since the decision: W1-W4 (ddab5a5), mono to the last store (86bb837). Not released.
