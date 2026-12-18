# Real-time work: how it is measured (checkpoint, not a release)

Branch `realtime`. What was done, in order: phase 0 (measuring tools), phase 1 (every event at its frame, 514 frames
after it arrives), the owner's decision after phase 2 (no dropouts first; constant per-block cost dropped: it measured
~144 % of the budget), W1-W4 (the worst block down with exact changes; the worst case found; a limit test), and mono to
the last store (the USB's 48 kHz resampler once, not twice). The plan, the phase 2 inventory and the decision:
[docs/REALTIME-PLAN.md](../REALTIME-PLAN.md). Every change so far leaves the sound bit-identical.

Everything below runs from the repo root with the venv: `export PATH="$PWD/.venv/bin:$PATH"`.

## 1. Build and the host tests

```sh
./build.sh                 # needs Docker: here, Colima (`colima start`; if it says "already running" but
                           # `docker info` fails: `colima stop && colima start`)
bash tests/run_tests.sh    # ~10 minutes; ALL TESTS PASSED
```

Don't run two `run_tests.sh` at once: they share `build/host/` and fail each other. A failed `./build.sh` leaves the old
`build/flat20.fwsc` in place and the tests then test the old firmware: check the build's last line.

Real-time tests in it:
- `tests/event_test.py`: events through the firmware on the host, every one played EV_L = 514 frames after arrival.
- `tests/ms20_test.c` (`test_events`): a gate / wheel / knob at frame f lands at f whatever the call split.
- `tests/uac_mono_test.sh`: the mono USB path's stream frame for frame the same as the stereo path's (48 kHz too).
- `tools/blockcount/run.py --limit 1250000`: no scenario's costliest block over 1.25 M host instructions.

## 2. The host instruction counter (tools/blockcount)

Every basic block of app_audio and what it calls, counted per 256-frame block on this Mac; ~220 scenarios (the torture
patches plain and modulated × idle / held / notes / retrigger / legato / knobs / wheel / button / repatch / NaN, and
tools/blockcount/scenarios/*.ini). Its README says how it works.

```sh
python3 tools/blockcount/run.py --jobs 8                   # all scenarios: min / max / spread, est. device %
python3 tools/blockcount/run.py --scenario held/           # some
python3 tools/blockcount/run.py --breakdown retrig/CRAZY   # what the costliest block spends that the cheapest doesn't
python3 tools/blockcount/run.py --compare A:BLOCK B:BLOCK
python3 tools/blockcount/run.py --selftest
```

The estimate (`est%`): costliest block on the FM-1 ≈ 21.3 % + 81.1 % per million host instructions, residuals -11..+7
points: a guide, the device decides.

## 3. Is the sound the same? (exactness)

```sh
sh docs/realtime/checks/same_sound.sh REV    # a knob sweep and ten render.c patches, REV against now, byte for byte
```
And the counter's hashes: run `run.py` in a worktree at REV and here, compare the last line ("hash ...") of every
`build/blockcount/out/*.counts`:
```sh
git worktree add /tmp/wt REV && (cd /tmp/wt && python3 tools/blockcount/run.py --jobs 8)
python3 tools/blockcount/run.py --jobs 8
for f in /tmp/wt/build/blockcount/out/*.counts; do b=build/blockcount/out/$(basename $f);
  [ "$(tail -1 $f)" = "$(tail -1 $b)" ] || echo "differs: $f"; done
git worktree remove --force /tmp/wt
```

## 4. On the FM-1

**Before anything:** keep the sound it has. `tools/fm1_install.py --keep-sound` and `fm1_cpu.py` put it back by
themselves; by hand: `python tools/fm1_patch.py read -o mine.json`, later `fm1_patch.py write mine.json` (or
`fm1_patch.py preset N` if it was a saved preset, unedited). **Installing a build with other sources wipes the saved
preset bank** (until 1.0): read the presets out first (`fm1_patch.py preset N` then `read -o bank-N.json`, N = 1..27).
The owner's bank and sound of 2026-12-14 are in `~/.flat20-backup/`. None of the measurements needs the speaker: they
run with MASTER at 0 (VOLUME 0 too; the load doesn't depend on either). Use `timeout` on device commands; don't pipe
`fm1_patch.py` into `head` (it can hang: write to a file); a MIDI message in the first ~0.5 s after the port opens
can be lost.

Install: `python -u tools/fm1_install.py build/flat20.fwsc --yes --keep-sound > install.log 2>&1` (~2 minutes; run it
again if it is cut off: it resumes).

### CPU (STATE's report: the longest / shortest block, the whole audio interrupt, a histogram)

```sh
python tools/fm1_patch.py read --cpu-reset        # the next second's figures
python tools/fm1_cpu.py --builtin --patch tools/torture/*.json --modulated --repatch --retrigger --seconds 4
python tools/fm1_cpu.py --long 16 --usb-audio     # every torture patch, all columns, 16 minutes: the run's maxima
python tools/fm1_cpu.py --patch tools/torture/worst.json --usb-audio 48000 --note 60
```
- The columns: no key, key held, repatch (cables out and in every 50 ms), retrigger (60 ms on / 40 off).
- `irq` is the whole audio interrupt: the real deadline (5800 us = 100 %). `--usb-audio [RATE]` keeps the FM-1's USB
  audio streaming meanwhile, opening **only** the input named "Felucca" (the FM-1), never the computer's microphone;
  what it receives is thrown away.
- **The rate the FM-1 streams at is the Mac's setting for the device, not what the tool asks**: CoreAudio converts on
  the Mac's side otherwise. Set it in Audio MIDI Setup, or `python3 docs/realtime/checks/carate.py Felucca 44100`
  (and back: `... Felucca 48000`; with no rate it reads it; it can read back the old value for a moment).
- 4-second runs miss the rare worst moments the `--long` runs find (a few points).

### Builds for measuring (never to keep installed)

```sh
FLAT20_DEFS=-DFLAT20_DIAG ./build.sh               # event latency figures (DIAG SysEx); the USB audio before MASTER
FLAT20_DEFS="-DFLAT20_DIAG -DFLAT20_DUMMY_ENGINE=128" ./build.sh   # a fixed-length stand-in for the engine
FLAT20_DEFS=-DHALF_FRAMES=128 ./build.sh           # half buffers of 128: EV_L 258 frames (5.85 ms); an evaluation
```
Install the normal build again afterwards.

### Event latency end to end (DIAG build)

```sh
python -u tools/fm1_latency.py --notes 400 --page 7 --device Felucca          # screen idle
python -u tools/fm1_latency.py --notes 400 --page 4 --busy --device Felucca   # scope page, knob CCs flying
python -u tools/fm1_latency.py --notes 400 --page 7 --save --device Felucca   # a flash save every 2.5 s
python tools/fm1_patch.py diag --reset --seconds 60   # the firmware's own figures meanwhile (e.g. while keys are played)
```
Expect "arrival to the frame played ... 514 frames (every one the same)"; the end-to-end std (~0.16-0.19 ms) is the
Mac's USB. Not yet done: the FM-1's own keys (a person plays for a minute during `diag --reset --seconds 60`: every line
514..514) and the TRS jack (needs a MIDI interface).

## 5. The torture patches

- Built in (`tools/fm1_cpu.py` BUILTIN; `fm1_cpu.py --list` prints them): INIT, EVERYTHING (8 cables, every circuit
  busy), AUDIO TRIG (VCO 2 into TRIG IN), ESP TRIG (a 32' pulse into the ESP, TRIG OUT clocking the S&H every cycle),
  DFAM. `--modulated` adds each with the MG and EGs on every modulation input ("NAME ~").
- Files, `tools/torture/`: `dfam_kick.json` (the owner's DFAM KICK), `worst.json` (every circuit the engine can skip
  busy at once), `crazy.json`, `crazy2.json` (the costliest patches a random search found).
- The host's scenarios: `tools/blockcount/scenarios/*.ini` (`worst.ini`: the Phase 2 patch, bursts of keys, CCs, cables).

## 6. Where it stands (device; % of 5800 us)

Whole audio interrupt's longest pass, 4 s runs, every column, the Mac recording the FM-1's USB audio:

| Patch | 48 kHz | 44.1 kHz |
|---|---|---|
| INIT | 74.2 | 72.8 |
| EVERYTHING | 89.8 | 88.5 |
| ESP TRIG | 92.9 | 91.4 |
| DFAM | 91.1 | 89.6 |
| DFAM KICK | 100.0 | 98.5 |
| WORST | 104.0 | 102.4 |
| CRAZY / CRAZY 2 | ~122 / ~118 (25-minute run before the mono change) | |

Open: DFAM KICK's costliest moments (exact engine savings next); WORST and CRAZY need ~5-25 % more than exact changes
have found (the owner's decision: accept, or allow non-bit-exact changes below a stated difference). Phase 2's
prototype of "compute everything always" (now only a reference): `phase2-prototype-ms20.diff`, `phase2-runflag.sh`,
`phase2-results.txt` (against 02946df).
