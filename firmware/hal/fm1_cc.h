/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (C) 2026 Leo Kuroshita (@kurogedelic), Hügelton Instruments */
/* FM1_INLINE: register helpers that must inline into their caller, so the
 * SFR access sequence (and its timing, in ISRs and IRQ-off sections) is the
 * one written at the call site; -Os would otherwise out-line a helper with
 * several callers. RAM-resident code (.ram_text) may only use these, never
 * a called helper (build.py checks .ram_text for calls). */
#pragma once

#define FM1_INLINE static inline __attribute__((always_inline))

/* Target board: 0 = M-Vave FM-1 (default), 1 = M-Vave SMK-37 Pro (same AC791N, SPL and
 * update loader; different panel wiring). build.py sets it from BOARD=smk37. */
#ifndef BOARD_SMK37
#define BOARD_SMK37 0
#endif
/* SMK_MODEL: the model name the SMK build reports (its identity, its update loader's): the SMK-37 Pro,
 * SMK-37 Elite and MKE-P37 are the same keyboard under three names, and M-Vave's updater only takes a
 * unit's own factory package. build.py sets it from MODEL=elite / mke. */
#if BOARD_SMK37 && !defined(SMK_MODEL)
#define SMK_MODEL "SMK-37 Pro"
#endif

/* FM1_HOT: the audio interrupt's code (fm1_alnk0_irq, app_audio, ms20_render and what they call), run from main RAM:
 * app.ld's .ram_code, linked in RAM, loaded behind .text in XIP and copied by fm1_cstart with .data. FM1_HOTDATA: the
 * constant tables it reads each sample (app.ld's .ram_rodata, inside .data's copy). build.py sets FM1_RAMCODE and
 * FM1_RAMDATA (FLAT20_RAMCODE, FLAT20_RAMDATA); with either 0 its part stays in XIP as before. RAM code is out of
 * a direct call's reach from XIP and back (fm1_flash.h): it calls only RAM code, and XIP enters it only through a
 * pointer (hal/fm1_isr.S's isr_alnk0); build.py checks both. Unlike .ram_text it may call (its callees are RAM too),
 * but it is not for code that runs with the flash off: it may read XIP constants. */
#ifndef FM1_RAMCODE
#define FM1_RAMCODE 0
#endif
#ifndef FM1_RAMDATA
#define FM1_RAMDATA 0
#endif
#if FM1_RAMCODE
#define FM1_HOT __attribute__((section(".ram_code")))
#else
#define FM1_HOT
#endif
#if FM1_RAMDATA
#define FM1_HOTDATA __attribute__((section(".ram_rodata")))
#else
#define FM1_HOTDATA
#endif
