# tools/blockcount: the engine's cost per 256-frame block, in instructions

How many instructions the firmware's `app_audio` retires for each 256-frame block, on this Mac (arm64, Apple clang),
scenario by scenario: patches, keys, knobs, cables, the wheel, the button, the scope, a NaN. The engine is the
firmware's own (`firmware/src/flat20.c` as `tests/host.c` builds it), unchanged; it is called as the FM-1's audio
interrupt calls it (`platform.c`, `fm1_alnk0_irq`: the half buffer zeroed, then 8 calls of 32 frames). The count is
exact and repeatable to the instruction: the same scenario gives the same numbers every run.

It is a yardstick, not the chip: the FM-1 is a pi32v2 core with its own compiler. Instructions on arm64 are not cycles
on the FM-1. What carries over is where the cost moves and by how much: which blocks cost more than others, and which
lines of `ms20.h` make the difference.

```sh
python3 tools/blockcount/run.py                        # every scenario (~7 s); the table, and the worst block against the best
python3 tools/blockcount/run.py --scenario held/       # those whose name has this in it
python3 tools/blockcount/run.py --list                 # the scenarios, expanded
python3 tools/blockcount/run.py --breakdown held/DFAM_KICK          # its costliest block against its cheapest
python3 tools/blockcount/run.py --compare idle/INIT:100 held/INIT:100   # any two blocks (numbered from the warm-up's end)
python3 tools/blockcount/run.py --selftest             # the counter checked
python3 tools/blockcount/run.py --limit 1250000        # fail if any scenario's costliest block takes more (tests/run_tests.sh)
```

Needs: macOS on arm64 (Apple Silicon), Xcode's command-line tools (`cc`, `otool`), python3 (standard library only).
Builds into `build/blockcount/` (gitignored); rebuilds by itself when a source changes. Nothing in `firmware/` is touched.

## The output

`build/blockcount/summary.txt` (and on the screen): for each scenario, after its warm-up, the lowest and highest block,
the spread (highest less lowest, and as a percentage of the highest), the mean; then the lowest and highest block of
all, which scenario and block each was; then the breakdown of the difference between those two blocks (below).
`plain` says whether the counted build's sound was the plain build's, bit for bit (`same`): see "Checks".

`est%` is the FM-1's load **estimated** from the count: 21.3 % + 81.1 % per million instructions a block, a straight
line through 32 pairs (the costliest block of `tools/fm1_cpu.py` on the FM-1 against the costliest block here, for
WORST, DFAM KICK, CRAZY and CRAZY 2, plain and modulated, with no key, a key held, repatching and retriggering; the
engine of 2026-12-15). The pairs lie within -11 .. +7 points of the line: 100 % of the budget is 0.97 M by the line,
0.88 M by its worst residual. It is not a measurement: the FM-1 is another instruction set, its float operations,
loads and calls cost it differently (a call that saves a dozen registers costs it far more than it costs this Mac),
and interrupts come into its blocks. The device decides; calibrate again with `tools/fm1_cpu.py` after a change.

Per scenario, in `build/blockcount/out/`: `NAME.counts` (a line per block: its number and its instructions; the warm-up
numbered -N .. -1 and marked `w`; the last line the sound's hash), `NAME.events` (what the driver was told),
`NAME.dump` (the per-basic-block counts of the lowest and highest block, and of any asked for).

### Breakdowns

`--breakdown NAME` and `--compare A:B C:D` show where two blocks' counts differ, four ways:

- **by C function**: every instruction goes to the source line it was compiled from (`.loc`), and the line to the C
  function it is written in. Inlined helpers (`ms_exp2`, `ms20_k35`, `eg1_delay` ...) count as themselves, wherever
  they were inlined.
- **by compiled function**: as the compiler left them (`_ms20_render` holds nearly everything).
- **by source line**: the lines that differ most.
- **by call site**: every instruction goes to the line of the compiled function it runs for (the outermost line of
  clang's inlining chain): an `ms_exp2` inlined into the FM's exponential counts at `ms20.h:2161`, the same `ms_exp2`
  in the VCA's base current at `ms20.h:2267`. This is the view that says which piece of the render pays.

Instructions the compiler gave line 0 (spills, moves no line owns) go to the last line before them in the function.
A few instructions keep the inlined helper's own line with no chain (code the compiler merged between copies): they
show at the helper's line in the call-site view too.

## Scenarios

`tools/blockcount/scenarios/*.ini`, one file read at a time (its `[DEFAULT]` its own). A section is a scenario, run for
each patch it names, plain and (`modulated = both`) modulated; its name is `SECTION/PATCH` or `SECTION/PATCH+mod`.

| key | |
| --- | --- |
| `patches` | `all`: `tools/fm1_cpu.py`'s `BUILTIN` list (imported: a torture patch added there is here too), then `tools/torture/*.json` (as `fm1_patch.py read -o` writes them). Or names, comma-separated: a `BUILTIN` name, a JSON's `name`, a `[patch NAME]` section of any scenario file, a `.json` path from the repo root |
| `modulated` | `no`, `yes`, `both`. The modulated form (`run.py`'s `MODULATED`): FM MG/T.EXT and EG1/EXT, HP and LP MG/T.EXT and EG2/EXT at 5, MG FREQUENCY 10, WAVE FORM 5, the EGs' times short (attack 0.5, decay / release 1, SUSTAIN 5, no DELAY or HOLD): the engine's "work out again only when the input moves" caches then work all the time |
| `set` | knobs over the patch's: `NAME = VALUE, ...` in `fm1_patch.py`'s names and values (`fm1_patch.py names`) |
| `cables+` | cables added: `FROM > TO; ...`, each only if its jacks are free and a slot is (a full patch keeps its own) |
| `cables` | the patch's cables replaced |
| `volume` | VOLUME (default: the patch's own; `fm1_cpu.py` measures the FM-1 at 0: the count does not depend on it, `silence held/INIT` shows) |
| `scope` | the screen's scope, as a page sets it: `off` (default), `vco1`, `vco2`, `mix`, `hp`, `lp`, `esp`, then the divider (`lp 1`: every sample; default 4; `flat20.c` sets it from the pitch) |
| `seconds`, `warm` | measured, and the warm-up before it (default 3 and 0.5 s): the patch loaded and nothing played; the warm-up's blocks are counted but not in the statistics |
| `do` | the actions, one a line, times in ms from the end of the warm-up |

A `[patch NAME]` section defines a patch: `knobs = NAME = VALUE, ...`, `cables = FROM > TO; ...` (knobs not named are
`fm1_cpu.py`'s `INIT`).

Actions (`do`):

| action | |
| --- | --- |
| `hold N` | note N on at 0, never off |
| `notes N N ... every MS [len MS]` | the notes in turn, one every MS, each held len (default half) |
| `retrig N every MS [len MS]` | the same key again and again |
| `legato N N ... every MS overlap MS` | each key down before the last is up (the MS-20's single trigger: no retrigger) |
| `sweep KNOB, KNOB, ... period MS [step MS]` | the knobs up and down over MIDI CC 16+ (a whole step each), every step ms (default 10), each knob at its own phase |
| `wheel period MS [step MS]` | the pitch bender (the whole wheel) up and down |
| `button every MS` | CC 64 (the momentary switch) on, off, on ... |
| `repatch every MS` | `fm1_cpu.py --repatch`'s cycle: the patch's cables, each one out in turn, a spare one in |
| `nan every MS [start MS] [field F]` | a state variable made NaN before a call: `out_lp` (the one the NaN reset tests: the default), `lp` / `hp` (a filter's first state) |
| `knob NAME = VALUE at MS` | one knob set (to the sixteenth, as an encoder would), committed |

Notes, CCs and the bender go through the firmware's own `midi_in` (as from USB: `play` / `stop` / `notes_update` set
`ctl.note` and `ctl.gate`, CCs set the patch and `patch_commit` it, the wheel and the button go to `ctl`). Cables and
`knob` set the working patch and `patch_commit` it, as the link's CABLES SysEx and an encoder do. **Every event takes
effect at a 32-frame call boundary**: before the first call that starts at or after its time, where the firmware's
main loop can act between two calls of the audio interrupt.

`perform.ini`: how a player plays (no key, a key held, notes, retriggers every 100 ms, legato, knob sweeps, the wheel,
the button, repatching every 50 ms, a NaN reset every 500 ms), on every torture patch and its modulated form.
`special.ini`: the circuits where they cost most and least: audio-rate triggers (VCOs into TRIG IN, EG1 TRIG IN and the
S&H's clock), the ESP clipping with TRIG OUT switching every cycle (`ESP CLIP`: checked by patching TRIG OUT into
LINE OUT and counting its sign changes: 65 a second on a 32.7 Hz tone; `fm1_cpu.py`'s `ESP TRIG` switches once in 3 s
on the host), both filters singing (PEAK 10), silence (VOLUME 0; everything quiet), the scope, NaN in a filter, the
pitch (low to high notes), the four-way switches turned.
`worst.ini`: the costliest blocks there are. WORST (`tools/torture/worst.json`): every circuit the engine can skip
made busy at once (the ESP in and out, the modulation VCA, INITIAL GAIN, the three diode outputs patched, the S&H
moving, SIGNAL OUT in a set, VCO 1 PULSE and VCO 2 RING), held, retriggered, with the scope recording every sample; a
burst of keys (every 0.4 ms: more than `EV_SLOTS` a half), of knob CCs (nine knobs every 0.5 ms) and of cables (the
repatch cycle every 10 ms, the sets made again most calls). Every scenario of `perform.ini` also plays CRAZY and
CRAZY 2 (`tools/torture/crazy.json`, `crazy2.json`): the costliest patches a random search found (some 3,000 patches
of eight cables, any jack to any jack, the costly knobs at random, then a hill climb on the costliest block here):
outputs driving the diode outputs, the VCA's and the S&H's outputs fed back, INITIAL GAIN, the trigger inputs and the
FM all moving every sample. They are over the FM-1's budget (README.md: the CPU)

## How it works

1. `engine.c` is `flat20.c` with `DINGHY_HOST` (as `tests/run_host.sh` builds it), `host.c`'s `main` renamed out of the
   way, and a door for the driver: `bc_audio` (a pointer to `app_audio`), `bc_syn`, `bc_ctl`, `bc_patch`,
   `bc_commit()` (`patch_commit`), `bc_midi()` (a message into `host.c`'s MIDI queue, then `midi_in()`).
2. It is compiled to assembly: `cc -Os -ffp-contract=off -fno-builtin -fno-stack-protector -g -S` (the FM-1's build
   has `-Os -fno-builtin -ffp-contract=off`; no stack protector; `-g` for the source lines only: `--selftest` checks
   that it changes no instruction). `BC_CFLAGS` overrides the flags. (The previous agents' calibration used
   `-Os -ffp-contract=off`, which counts some 3,000 to 3,500 fewer a block than these flags: 0.3 to 0.7 %.)
3. `instrument.py` finds the functions `app_audio` reaches (calls, tail calls, addresses taken: `_app_audio`,
   `_ms20_render` and the helpers the compiler kept out of line), and their basic blocks: a block starts at a
   function's entry, at every label a branch goes to (and every `LBB` label), and after every branch (conditional or
   not: `b.cc`, `cbz`, `cbnz`, `tbz`, `tbnz`, `b`, `br`, `ret`). A call (`bl`) does not end a block: it returns. At the
   head of each block it puts:

   ```
   stp  x16, x17, [sp, #-144]!       ; sp down 144 first, then save
   adrp x16, ___bc_cnt@PAGE
   add  x16, x16, ___bc_cnt@PAGEOFF
   ldr  x17, [x16]                   ; ___bc_cnt[0] += the block's instructions (the original program's only)
   add  x17, x17, #N
   str  x17, [x16]
   ldr  x17, [x16, #8k]              ; ___bc_cnt[k] += 1: how often block k ran
   add  x17, x17, #1
   str  x17, [x16, #8k]
   ldp  x16, x17, [sp], #144
   ```

   Why it is safe: **the flags**: `add` (not `adds`), `adrp`, loads and stores never write NZCV, so a compare before a
   block head and its `b.cc` after it still agree (the self-test has one); nothing needs saving. **x16 / x17**: the
   compiler may keep values in them inside a function (they are scratch only across calls), so they are saved and put
   back. **The stack**: on Darwin arm64 a leaf function may use the 128 bytes below sp (the red zone) without moving sp,
   so storing just below sp could overwrite its data. The sequence moves sp down by 144 (16-aligned, past the red zone)
   *in the same instruction* as the store (`stp ... !` writes at the new sp), so it writes only at old sp - 144 ..
   old sp - 129, below anything the function may hold there, and a signal arriving meanwhile sees sp below the red zone
   as it should. **Branch range**: counters make functions longer; `tbz` / `tbnz` reach only +-32 KB, so in counted
   functions each is rewritten as the opposite test around a `b` (same behaviour; the extra `b` is not counted: it is
   not the compiler's). `.loh` linker hints are dropped (they name instructions by label, and a counter can come
   between). Compact jump tables (`.byte` offsets) would not survive the longer code: the instrumenter warns if it meets
   one (there is none today).
4. The counted assembly and the plain one (`--mode none`: the same file, with an empty `___bc_cnt`) are assembled and
   each linked with `driver.c` (not counted). The driver reads the scenario's events, renders block by block, applies
   each event before its 32-frame call, takes `___bc_cnt[0]` before and after each block, and checks that nothing the
   main loop does between calls (`midi_in`, `patch_commit` ...) is counted (it would stop with an error).
5. Only the code `app_audio` reaches is counted; calls from it to code that is not counted are listed when building
   (none with these flags; without `-fno-builtin`, `ms20_init` calls `bzero` and `memset_pattern16`, on the first call
   only, and the stack protector adds `__stack_chk_fail`, never called).

## Checks (`--selftest`, and every run)

- A function written by hand (`selftest.s`): its count is known (5 + 10 n + floor(n / 2) for n = 1..200), and its answer
  is wrong if a counter disturbs the flags (a `subs` three block heads before its `b.ne`), x16 / x17 (live across block
  heads) or a leaf's red zone (stored below sp in one block, read in the next).
- Compiled C (`selftest_c.c`), counted and plain: the same answers bit for bit (integer hashing, floats with compares
  and a call); a loop with no data-dependent branch counts exactly a + b n for n = 1..1000 (8 + 5 n today, which is what
  `otool -tv` of the plain object gives by hand: 7 instructions around the loop, 5 in it, the `ret`).
- The engine: the blocks' lengths add up, function by function, to the instructions `otool` finds in the plain object
  (every instruction is in exactly one block); and engine.c compiled without `-g` is the same code, instruction for
  instruction.
- Every scenario (unless `--no-check`) also runs on the plain build, and the hash of every sample `app_audio` wrote must
  be the same (`plain: same` in the table; a difference stops `run.py` with an error).

What is not checked: that a hardware counter agrees (macOS gives none without root; lldb single-stepping was not
usable here), and the count of the code outside `app_audio`'s reach (it is not counted at all).
