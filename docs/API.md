# The platform's API

Everything [platform.c](../firmware/src/platform.c) gives the app (it comes from [Dinghy](https://github.com/zvenson/dinghy)).
One compilation unit: `flat20.c` includes
`platform.c` first, so all of this is just there. Nothing here is a library you link against; read the source
when in doubt, it is short.

- [The contract](#the-contract)
- [Time](#time)
- [Keys, buttons, encoders](#keys-buttons-encoders)
- [LEDs](#leds)
- [Screen](#screen)
- [Sound](#sound)
- [MIDI](#midi)
- [Storage: settings, blobs, slots](#storage-settings-blobs-slots)
- [Memory and flash](#memory-and-flash)
- [Build options](#build-options)

## The contract

Your app supplies two functions:

```c
static void app_audio(int32_t *out, uint32_t n);   /* the audio interrupt: fill n stereo frames */
static void app_main(void);                        /* your main loop; never returns */
```

`app_main` must call **`platform_poll()`** often: every few milliseconds, and never less than once every
couple of seconds. It feeds the watchdog (8 s, then the FM-1 resets), runs USB (MIDI, the updater, a computer
asking for the update mode) and reads the MASTER knob. A long job (drawing a lot, saving) is fine; a loop that
waits for something must poll.

```c
static void app_main(void)
{
    /* set up */
    for (;;) {
        platform_poll();
        /* read the panel, MIDI; draw what changed */
    }
}
```

Names the platform defines that the app or the build can change: `APP_NAME` (the rescue and crash screens;
`flat20.c` sets `"FLAT-20"`), `APP_VER` (set by `./build.sh --release`), `FELUCCA_ID` (the package identity, set by
tools/build.py).

## Time

| | |
| --- | --- |
| `fm1_ms` | milliseconds since power-on (`volatile uint32_t`, counted by the 10 kHz timer) |
| `fm1_ticks()` | a free-running 24 MHz counter: `FM1_TICKS_PER_US` (24) per microsecond; wraps in ~179 s, so subtract: `fm1_ticks() - t0` |
| `fm1_micros()` | microseconds, from the same counter |
| `fm1_delay_ms(ms)`, `fm1_delay_us(us)` | busy waits; keep them short (they do not poll) |

To time your audio code: `t0 = fm1_ticks()` before, `(fm1_ticks() - t0) / FM1_TICKS_PER_US` after.

## Keys, buttons, encoders

The panel is scanned at 10 kHz in the background and debounced.

| | |
| --- | --- |
| `fm1_in.notes` | the 27 keys held now: bit 0 = F3 ... bit 26 = G5 |
| `fm1_in.buttons` | the 14 buttons held now: bit = `BTN_...` |
| `fm1_input_edges(&released)` | buttons **pressed** since the last call (bits), and those released into `released` |
| `fm1_input_note_edges()` | keys pressed since the last call (bits): a press shorter than a loop pass still counts |
| `fm1_enc_take(ENC_...)` | detents turned since the last call, + = clockwise |
| `fm1_adc_read(FM1_ADC_MASTER)` | the MASTER knob, 0..1023 (-1 = not ready). platform.c already makes it the volume |
| `fm1_adc_read(FM1_ADC_BATT)` | the battery voltage, raw |

Buttons (ids 0..13):

| id | | id | | id | |
| --- | --- | --- | --- | --- | --- |
| 0 | `BTN_OCT_DOWN` | 5 | `BTN_LFO` | 10 | `BTN_ARP` |
| 1 | `BTN_OCT_UP` | 6 | `BTN_EDIT` | 11 | `BTN_SEQ` |
| 2 | `BTN_FX` | 7 | `BTN_GLO` | 12 | `BTN_PLAY` |
| 3 | `BTN_SEL` | 8 | `BTN_HOME` | 13 | `BTN_REC` |
| 4 | `BTN_ENV` | 9 | `BTN_SAVE` | | |

`BTN_OCT_DOWN` held at power-on is the USB rescue; your app sees it like any button otherwise.

Encoders: `ENC_SELECT` (0), `ENC_ALGORITHM` (1), `ENC_KNOB1` .. `ENC_KNOB4` (2..5), `ENC_PRESETS` (6).

A key down and up, the usual way:

```c
uint32_t keys = fm1_in.notes, down = keys & ~prev, up = prev & ~keys;
prev = keys;
```

## LEDs

| | |
| --- | --- |
| `fm1_led_key(id, on)` | a button (`BTN_...`) or a key (`KEY_LED(k)`, k = 0..26) lit or not |
| `fm1_led_key_glow(id, on)` | the same LED dimly (~1/24): "there is something here" (landmarks, a step that is set) |
| `fm1_led[col]`, `fm1_led_dim[col]` | the raw layers, for many LEDs at once (see `hal/fm1_input.h`) |

## Screen

240 x 240 pixels, 16-bit colour (`RGB(r, g, b)` with 0..255 each; `C_BLACK`, `C_WHITE`). The screen keeps
what you draw: draw only what changed.

Straight to the screen:

| | |
| --- | --- |
| `lcd_fill(x, y, w, h, colour)` | a rectangle |
| `draw_text_box(x, y, w, font, "text", colour, align)` | text in a box of width `w`, cleared to black first; align 0 left, 1 centre, 2 right |

Fonts: `FONT_S` (16 px, ASCII 32..126) and `FONT_L` (32 px, ASCII 32..95: capitals, digits, signs; small
letters show as `?`).

For anything more, a canvas: draw into a buffer, then send it in one go (no flicker):

```c
cv_begin(240, 56, C_BLACK);                 /* w x h, cleared; w * h <= CV_MAX (240 x 64) */
cv_rect(x, y, w, h, colour);
cv_line(x0, y0, x1, y1, colour);
cv_pset(x, y, colour);
cv_text(x, y, &FONT_S, "text", colour);     /* returns x after the text; text_w(&FONT_S, "text") measures */
cv_blit(0, 140);                            /* to the screen at (0, 140) */
```

A bigger canvas: `#define CV_MAX (240u * 120u)` before `#include "platform.c"` (2 bytes a pixel, in the pool:
240 x 240 is 113 KB of 336).

**Nothing waits for a redraw.** A canvas goes out by DMA, a strip of 240 x 64 in some 3 ms. Define `LCD_IDLE` before
`#include "platform.c"` and lcd.c calls it again and again while it waits for the DMA, so your app reads MIDI (or the
keys) meanwhile; without it, a chord or a fast CC stream lands only after the drawing. Dinghy's own app does it (FLAT-20: `app_idle`):

```c
static void app_idle(void);
#define LCD_IDLE app_idle
#include "platform.c"
...
static void app_idle(void) { if (idle_ok) fwd_in(); }   /* idle_ok: set only around your own drawing */
```

Guard it with a flag of your own: the platform draws too (the update and crash screens), and the function must not
run inside itself.

## Sound

```c
static void app_audio(int32_t *out, uint32_t n)
```

- Runs in the audio interrupt, every 5.8 ms, a half buffer (`HALF_FRAMES`, 256) at **44.1 kHz** (`FS`), asked for
  32 frames at a time (`n` = 32: each piece goes to the USB audio as soon as it is there). The half's first call can
  tell which it is (count the frames); `audio_anchor` is when the DMA freed that half, in TIMER4's ticks, and
  `FRAME_TICKS` (544) a frame: so an event stamped with `fm1_ticks()` can be placed at its frame (below, MIDI).
- `out` is `L R L R ...`, **already zero**: add your sound to it. Full scale is **±32767** (Q15); more is clipped.
  With `#define APP_MONO 1` before `#include "platform.c"` (FLAT-20 does), `out` is one channel, `n` values: the
  platform works MASTER and the clip on that once for the DAC's two channels, and gives the USB audio's two channels the
  same samples (the 48 kHz resampler once, not twice).
- After you: the MASTER knob, the clip, the DAC. With `APP_MONO` the USB audio stream is taken before MASTER (clipped at
  full scale), so the knob sets the speaker's level and not the recording's; without it, after MASTER.
  The DAC gets it 6 dB under its full scale, so the FM-1's output stage does not distort.
- Keep it fast and simple: no flash, no screen, no waiting. Talk to the main loop through `volatile` variables
  (one writer each). If a render runs late the sound breaks up; see [RULES.md](RULES.md).

Pitch: a 32-bit phase that wraps is an oscillator with no division at run time: `inc = f * 2^32 / 44100`,
`ph += inc` each frame. Dinghy's own app kept a table for one octave and shifts it for the others.

## MIDI

USB-MIDI (class compliant) and, on the FM-1, the **TRS MIDI IN** jack (31250 baud, polled at 2 kHz: sloopDX's parser,
with Felucca Salt's fix for the ring). Both land in one queue, in the timer interrupt at 2 kHz (nested in the audio
interrupt too: a message is in the queue within half a millisecond of arriving, whatever the render is doing), each
with its arrival in `fm1_ticks()` (`midi_in_t[]`, next to `midi_in_q[]`: a USB-MIDI packet, cable 0 USB, 1 the TRS
jack). `APP_TICK()`, if the app defines it, runs in the timer interrupt after each step of the key scan: the app's own
events go into the same queue there (`midi_in_put`, stamped the same; FLAT-20: the keys, PLAY and REC as cable 2).
FLAT-20 reads the queue in the audio interrupt and plays every event a constant time after its stamp (RULES.md,
"Events"); an app may instead read it from the main loop:

| | |
| --- | --- |
| `midi_get(&status, &d1, &d2)` | the next message: **1** from USB, **2** from the TRS jack, 0 = none. Call it from the main loop until 0 |
| `midi_send(status, d1, d2)` | send one message over USB (from the main loop only) |

`status` includes the channel: `0x90` note on channel 1, `0x93` channel 4; a note on with velocity 0 is a note off.
Channel messages come through, and of the system messages the clock and transport ones: `0xF8` clock (24 a quarter
note), `0xFA` start, `0xFB` continue, `0xFC` stop (`d1`, `d2` are 0). SysEx is the platform's (the updater) and does
not reach the app; other system messages are dropped.

A channel of your own, for both ways (Dinghy's own app: PRESETS turned it, OMNI or 1..16, kept in flash):

```c
if (ch && (st & 15u) != ch - 1u) continue;          /* in: not ours */
midi_send(0x90u | (ch ? ch - 1u : 0u), note, vel);  /* out */
```

The tempo of an incoming clock: the time between every 24th `0xF8`, `60000 / ms` BPM (Dinghy's own app showed it and blinked
PLAY on the beat). `midi_send(0xF8, 0, 0)` sends a clock, if your firmware is the master.

## Storage: settings, blobs, slots

```c
static int settings_load(void *p, uint32_t n);         /* 0 = loaded; else *p is left alone */
static int settings_save(const void *p, uint32_t n);   /* 0 = saved */
static int blob_load(uint32_t i, void *p, uint32_t n);         /* blob i of NBLOB (8): one sector each */
static int blob_save(uint32_t i, const void *p, uint32_t n);
static int slot_load(uint32_t i, void *p, uint32_t n);         /* slot i of NSLOT (8): SLOT_SECT (4) sectors each */
static int slot_save(uint32_t i, const void *p, uint32_t n);
```

| | how much | where |
| --- | --- | --- |
| settings | up to `SECTOR_MAX` (4084 B) | 0xFC000 |
| blobs 0..7 (FLAT-20: the preset bank) | up to 4084 B each | 0xF4000.. |
| slots 0..7 | up to `SLOT_MAX` (16372 B) each | 0x97000.. |

Each is kept with a magic, its length and a CRC32 ([store.h](../firmware/src/store.h)). A change of size, another
firmware's data or a broken save reads as "nothing saved": start from your defaults then. `settings_load` and
`blob_load` leave `p` alone when they fail; `slot_load` reads straight into `p` (no buffer that big), so on -1 it holds
rubbish. FLAT-20 has its own `STORE_MAGIC` (store.h, `"FT21"`), so it never takes another firmware's data for its own.

**Save when nothing sounds.** Erasing holds the interrupts off for some 50 ms a sector (a slot: four): the sound
drops out. `flat20.c` saves 2 s after the last change, once the sound is silent. Flash wears out after about
100,000 erases of a sector: never save in a loop.

## Memory and flash

| | | |
| --- | --- | --- |
| Code + constants | 568 KB | runs straight from flash (`const` tables cost no RAM) |
| RAM `.ram_code` + `.data` + `.bss` | 96 KB | the audio interrupt's code (`FM1_HOT`, below), your globals and statics |
| Pool | 336 KB | big buffers, zeroed at boot: `static int16_t delay[65536] __attribute__((section(".pool")));` |
| Stack | 24 KB | keep big arrays off it: `static` |

The build prints what you use and fails above the limits.

Flash (1 MiB) as the platform uses it: the app, the update staging area (0xE0000) and
the store above. On the FM-1 the other firmwares of the family keep their data in 0x97000..0xFBFFF too; a new firmware
simply finds its own magic missing and starts fresh. To store elsewhere, change the places in store.h and its
`FL_RANGE_OK`: the guard that keeps a bug from erasing anything else.

## Build options

`./build.sh` takes `--release X.Y`. `FLAT20_DEFS="-DFELUCCA_UAC=0" ./build.sh` adds defines for a test build, and
`FLAT20_CPU` replaces the CPU flags (`-mcpu=r3 -mfprev1 -ffp-contract=off`).
`FLAT20_RAMCODE=0` keeps the audio interrupt's code in flash (default 1: `FM1_HOT`, hal/fm1_cc.h, puts `fm1_alnk0_irq`,
`app_audio`, `ms20_run` and their helpers in RAM, `.ram_code`, copied there at boot); the tables they read (`FM1_HOTDATA`) go in RAM too unless `FLAT20_RAMDATA=0`
(measured on the FM-1: the worst torture patch 98.2 % from flash, 94.9 % code in RAM, 93.3 % with the tables). Code in `.ram_code` calls only `.ram_code` and is entered from flash only
through a pointer (a direct call does not reach that far): the build checks both.
`-DHALF_FRAMES=128` halves the half buffer (2.9 ms; the events' latency `EV_L` with it: 258 frames, 5.85 ms; the
USB audio ring keeps its band). An evaluation, not the default (README, "Timing").
Two switches for measuring (FLAT20_DEFS; neither for a release):
`-DFLAT20_DUMMY_ENGINE=N` renders, in place of `ms20_run`, N rotations of a quadrature oscillator a frame (a fixed
chain of float work, a quiet 440 Hz tone; the engine stays in the image, where it was): a block of constant work, so what
its time still varies by is the hardware's (the timer's interrupts, the caches, the USB). `-DFLAT20_DIAG` counts, for
every event, the frames from its arrival (its stamp) to the frame it was played at (`EV_L`, unless it was late), for
the keys, MIDI and the main loop's own, and the audio interrupt's clock (its late entries, the halves missed, its
period measured); the figures go out in a DIAG SysEx every second ([ms20_link.h](../firmware/src/ms20_link.h);
`tools/fm1_patch.py diag` prints them). It also
takes CC 3 (the page to show) and CC 9 (save the settings, unchanged, once quiet: a flash erase to measure against), and
puts a frame count on the USB audio's right channel (frame % 1024 - 512, in place of the sound) so a recording knows
each sample's frame (tools/fm1_latency.py).

The audio interrupt times itself: `alnk_us_max` / `alnk_us_min` (platform.c) are its longest and shortest pass over a
half buffer, in us, from its entry to its ack (app_audio's 8 calls and the platform's work around them); the app reads
them and starts them over (FLAT-20: STATE's CPU report, over the link).

In platform.c (or before `#include "platform.c"` where it says `#ifndef`):

| | | |
| --- | --- | --- |
| `FELUCCA_UAC` | 1 | USB audio input (the output to the computer); 0 = MIDI only |
| `FELUCCA_UART` | 1 | the TRS MIDI IN |
| `FELUCCA_CDC` | 0 | a USB serial console for debugging (some hosts then hide the audio; see usb.c) |
| `FELUCCA_OTA` | 1 | the updater. **Leave it on**: without it nothing can install over your firmware but the rescue |
| `CV_MAX` | 240 x 64 | the biggest canvas, in pixels |

The app is built with `-Os`. Leave it so: with `-O2` (the unity build puts usb.c in it) the FM-1's USB-MIDI IN babbled
on the device and the hub dropped the port (OberVave, 2026-10-13; which line -O2 breaks is not known).

In tools/build.py: `PRODUCT` (the identity, `FM-1_1978`: the MS-20's year), `SCREEN_NAME` and `SCREEN_COLOUR`
(the update loader's screen: "FLAT-20" in its orange, while an install runs or after one was cut off).
