/* SPDX-License-Identifier: GPL-3.0-only */
/* tools/blockcount: the firmware as the host builds it (tests/host.c, DINGHY_HOST), unchanged, with a door for the
 * driver (driver.c). This file is the one compiled to assembly and instrumented (instrument.py); the driver is not.
 *
 * What the driver gets, all of it the firmware's own code and data:
 *   bc_audio      app_audio itself (through a pointer: the call the platform's audio interrupt makes; its first call of
 *                 a half reads the events, ev_block)
 *   bc_syn        the engine's state
 *   bc_anchor()   the half's clock (platform.c audio_anchor), set before the half's first call
 *   bc_midi()     a MIDI message from USB into the MIDI in ring, stamped t (as usb.c puts it there)
 *   bc_knob(), bc_cable(), bc_load()   the main loop's events (flat20.c ev_send: an encoder, a cable end, a preset
 *                 through the mailbox), stamped t
 *   bc_drain()    what the audio side forwarded to the main loop, taken (the main loop would)
 * host.c's main() is renamed out of the way (the driver has its own) and app_main() is never run. */
#define main bc_host_main
#include "flat20.c"
#undef main

void (*const bc_audio)(int32_t *, uint32_t) = app_audio;
ms20_t *const bc_syn = &syn;
const uint32_t bc_frame_ticks = FRAME_TICKS, bc_half = HALF_FRAMES, bc_latency = EV_L;

void bc_anchor(uint32_t t) { audio_anchor = t; }
void bc_midi(uint8_t st, uint8_t d1, uint8_t d2, uint32_t t) { host_t = t; host_midi(st, d1, d2, 1); }
int bc_knob(uint32_t i, uint32_t v, uint32_t t) { return ev_send(EVM_KNOB, i, v, t); }
int bc_cable(uint32_t c, uint32_t end, uint32_t jack, uint32_t t) { return ev_send(EVM_CABLE, c * 2u + end, jack, t); }
int bc_load(const ms20_patch_t *p, uint32_t t) { memcpy(&patch, p, sizeof patch); return load_send(t); }
void bc_drain(void) { fq_r = fq_w; }
