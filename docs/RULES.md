# The chip's rules

The FM-1 runs a JieLi AC791N with JieLi's own clang (pi32v2). It is fast enough for a lot of synth, but it
has habits. These are the ones that cost the SLOOP / sloopDX / zp12 people time; the build catches most of them.

## Float in the audio interrupt only

- **`float` only inside `app_audio()` and what it calls.** The chip has a single-precision FPU, and
  `flat20.c` is built with `-mcpu=r3 -mfprev1` to use it (that is how `ms20.h` runs). But the interrupt
  entry (`hal/fm1_isr.S`) saves only `psr`, `rets`, `reti` and `r0`–`r3`, never the FPU's state: if the main
  loop or another interrupt used float, the audio interrupt would clobber it mid-calculation. The main loop,
  the UI and the other interrupts stay integer-only, in fixed point: Q15 (a value times 32768) for levels,
  Q12 for gains, a 32-bit phase for oscillators.
- **No `double`, and no `libm`.** The FPU is single precision, and there is no libgcc to emulate double: the
  link fails. Write constants as `1.0f`, not `1.0`, and call no `sinf`/`expf`/`powf` (write your own, as
  `ms20.h` does).
- **No 64-bit division.** `int64_t` multiplication is fine; `a / b` or `a % b` on 64-bit values needs
  `__udivdi3`, which is not there: the link fails. Shift instead, or divide 32-bit values.
- **A division by zero does not crash.** It gives a wrong value (the trap is off, as SLOOP has it, because the
  compiler may compute a division ahead of the test that guards it). Test your divisors.
- Compute constants on your computer and write them into the source as numbers (as `INC_C9` in Dinghy's own app).

## The build checks

`./build.sh` fails, with the reason, when:

- the image, the RAM or the pool is too big;
- code calls or loads an address in the chip ROM (0xFFC00000..0xFFCFFFFF). A constant that happens to look
  like one counts too: `-32767 << 7` is 0xFFC00080, whatever you meant by it. Change the arithmetic so that value
  never appears as a constant (clamp to another range, or shift after the clamp instead of before);
- code outside `hal/` touches a hardware register (a raw address, a `volatile` pointer cast, inline asm): put
  a helper in `hal/` and call it;
- code that runs while the flash is busy (`.ram_text`, the flash driver) calls anything;
- the audio interrupt's code in RAM (`.ram_code`, `FM1_HOT`) calls code in flash, or code in flash calls it directly
  (a direct call does not reach between them: call RAM code from flash through a pointer, as `hal/fm1_isr.S` does).

## The audio interrupt

`app_audio()` has 5.8 ms for 256 frames (asked for 32 at a time), and less in practice: the USB and the key scan interrupt it. When it
runs late the sound crackles; when it never ends the watchdog resets the FM-1.

- Do the work per frame that has to be per frame. Envelopes, filters' coefficients, LFOs: once per block of
  16 or 32 frames is plenty.
- Measure: `fm1_ticks()` before and after, divided by `FM1_TICKS_PER_US`. Under half the budget (2.9 ms) leaves
  room.
- FLAT-20's engine is judged by its costliest block, not its average: on the FM-1 (`tools/fm1_cpu.py`, `--long`, the
  whole interrupt's `irq` with the USB audio streaming the real deadline) and on the computer (`tools/blockcount`;
  `tests/run_tests.sh` fails if a scenario's costliest block passes its limit).
- No call in the per-sample loop of the render: a call costs the FM-1 a dozen registers saved and restored, and the
  compiler's scheduling across it (the 1S1555's table inline instead of a call took some ten points off the worst
  block). A helper on that path is `static inline` with `always_inline`, its rare branch (`ms_d1555n`) out of line.
- No flash, no screen, no `platform_poll()`, no waiting in it.
- Share with the main loop through `volatile` variables, one writer each. A 32-bit store is atomic; a struct
  is not: write the parts in an order that is safe to see half-done (Dinghy's own app set the pitch before the gate).

## Events (FLAT-20): only through the rings, stamped, played at a constant latency

Every key, MIDI message, knob, cable and preset change reaches the sound through a ring, stamped where it arrived, and
is played `EV_L` frames after the frame it arrived at (flat20.c, its "events" comment; 514 frames, 11.65 ms, with
256-frame halves), whatever the main loop is doing. The rules that keep it so:

- **Nothing writes the patch the render plays (`ap`) or the player (`ev`) but the audio interrupt.** The main loop's
  `patch` is a view: what the audio side published (`apub`, after every half), with the main loop's own edits on it
  until they are in. A change from the main loop is an event (`ev_send`: `EVM_KNOB`, `EVM_WHEEL`, `EVM_CABLE`,
  `EVM_LOAD` through the mailbox), never a write to what plays; SAVE stores the view only when it is what plays.
- **Stamp at arrival, in the interrupt that sees it.** The key scan's changes: APP_TICK in the timer (`midi_in_put`);
  USB MIDI: usb.c as EP1 hands it over (polled in the timer at 2 kHz, nested in the render too); the TRS jack:
  midi_uart.c, the same. The main loop's own events are stamped when the encoder's detent was scanned (`enc_take`) or
  the program change arrived; handed over later than `EV_L` allows, they are played at the first frame they can be
  (late: DIAG counts them).
- **One writer a ring.** The MIDI in ring: the timer interrupt (USB, TRS, APP_TICK: all three in that one interrupt);
  the main loop's ring: the main loop; the forward ring (what was played, for the screen, the LEDs, MIDI out): the
  audio interrupt. Write the slot, `RING_PUBLISH()`, then the index.
- **Bounded cost.** The measure is the costliest block (no block over the budget), not the average. The event path in
  the audio interrupt (`ev_block`, `ev_call`, `ev_publish`) works a slot for each event there is, `EV_SLOTS` (10) a
  half at the most, each slot the same arithmetic whatever the event (everything worked out and selected: `EV_SEL`; no
  `&&`, `?:` or `if` around a slot's work, which the compiler makes a branch); with no event it costs a few hundred
  instructions a half. More events than that in a half wait in their ring for the next (played late, counted). A
  burst's cost is `tools/blockcount`'s `worst burst` scenario.
- **The render takes the player a frame at a time** (`ms20_run`: a word a frame, ms20_frame), so a key, the gate,
  the switch and the wheel's voltage move at their sample whatever the call; a knob's glide starts at its frame
  (`ms20_knob_at`). A cable, a switch's position, a preset (and the wheel's resistance, the six knobs that set a
  jack's) take effect at the start of the 32-frame call their frame is in: the render works the sets and the block's
  constants out once a call.

## The main loop

- Call `platform_poll()` at least every few ms (USB) and never less than every 8 s (watchdog).
- Draw only what changed: a full screen is 115 KB over SPI.
- A flash erase stops everything for tens of milliseconds, the sound too. Save when silent.

## When it crashes

A fault shows a red screen with three numbers: the vector, the **PC** (where it happened) and the return
address. Look the PC up in `build/flat20.dis` (the disassembly the build writes). Then it restarts.

If it crashes during boot, twice, the FM-1 starts in the USB rescue by itself, where the updater still works:
install a fixed build. You can always force the rescue: hold **OCT-** while switching on.

If even that is gone (the app is broken before it gets to its boot guard), the FM-1's own boot ROM still
updates over USB: [FM-1-transporter](https://github.com/kurogedelic/FM-1-transporter) gets it back.
