/* SPDX-License-Identifier: GPL-3.0-only */
/* tools/blockcount: the firmware as the host builds it (tests/host.c, DINGHY_HOST), unchanged, with a door for the
 * driver (driver.c). This file is the one compiled to assembly and instrumented (instrument.py); the driver is not.
 *
 * What the driver gets, all of it the firmware's own code and data:
 *   bc_audio      app_audio itself (through a pointer: the call the platform's audio interrupt makes)
 *   bc_syn, bc_ctl, bc_patch   the engine's state, the controls (ms20_ctl_t), the main loop's working patch
 *   bc_commit()   patch_commit(): the working patch published to audio_patch[] as the main loop does it
 *   bc_midi()     a MIDI message from USB, handed to the firmware's own midi_in() (notes: play / stop; CCs: knobs, the
 *                 wheel, the button; NRPN: sixteenths), as the main loop would on its next pass
 * host.c's main() is renamed out of the way (the driver has its own) and app_main() is never run. */
#define main bc_host_main
#include "flat20.c"
#undef main

void (*const bc_audio)(int32_t *, uint32_t) = app_audio;
ms20_t *const bc_syn = &syn;
ms20_ctl_t *const bc_ctl = &ctl;
ms20_patch_t *const bc_patch = &patch;

void bc_commit(void) { patch_commit(); }

void bc_midi(uint8_t st, uint8_t d1, uint8_t d2)
{
    mq[mq_w % 64u][0] = st;
    mq[mq_w % 64u][1] = d1;
    mq[mq_w % 64u][2] = d2;
    mq[mq_w % 64u][3] = 1;                      /* (USB) */
    mq_w++;
    midi_in();
}
