#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# FLAT-20's host tests (no hardware). Run from the repo root after building:
#   sh build.sh
#   sh tests/run_tests.sh
# The engine, the panel link and the Mac panel app; the FM-1 app on the host (tests/run_host.sh), MIDI (tests/scripts);
# from the platform (Dinghy, after the fm1-to-smk37 kit's reference layer, genkigenki/sloop-fm1): the update path
# (ota.c, the loader, tools/fm1_install.py) and the packages.
set -e
export AC79_SDK="${AC79_SDK:-$HOME/fw-AC79_AIoT_SDK}"   # (fm1pkg_make.py: the SDK files of a package)
cd "$(dirname "$0")/.."
OUT=build/host
mkdir -p "$OUT"
CC="${CC:-cc} -O1 -Wall -Wno-unused-function"
fail=0
run() { echo "== $1"; shift; "$@" || fail=1; }

[ -f build/flat20.fwsc ] || { echo "run ./build.sh first"; exit 1; }

${CC:-cc} -O2 -Wall -Ifirmware/src -o "$OUT/ms20_test" tests/ms20_test.c -lm
run "the engine against the MS-20's circuit (pitch in Hz / V, triggers, filters, envelopes, the patch panel)" "$OUT/ms20_test"
run "the panel link: what the FM-1 tells a computer (STATE, LIVE, VIEW, CPU, rates, echo safety)" ${PYTHON:-python3} tests/link_test.py
run "tools/fm1_record.py: a session replayed from the link alone shows the screen it showed" ${PYTHON:-python3} tests/record_test.py
run "tools/fm1_patch.py: what it writes, through the firmware, comes back as asked" ${PYTHON:-python3} tests/patch_tool_test.py
run "tools/fm1_cpu.py: its torture patches, through the firmware, are what they say; the sound before goes back" ${PYTHON:-python3} tests/cpu_tool_test.py
run "tools/fm1_latency.py: the trigger's step where the engine puts it, the frame code through the ring's slips, a latency made up found" ${PYTHON:-python3} tests/latency_tool_test.py
run "events through the firmware (USB, TRS, the keys, the main loop's): each played EV_L frames after it arrived, the sound to the sample" ${PYTHON:-python3} tests/event_test.py
run "SYNC OUT through the firmware: ON, the left channel pulses 2 PPQN from MIDI clock (its normal), a cable overrides it, OFF nothing" ${PYTHON:-python3} tests/sync_test.py
run "USB audio, mono (APP_MONO): the stream the same, frame for frame, as the stereo path's (the 48 kHz resampler too)" sh tests/uac_mono_test.sh
run "the panel app's lists of knobs and jacks match ms20.h (mac/Sources/FlatLink/Generated.swift)" ${PYTHON:-python3} tools/gen_link_swift.py --check
run "ms20.h's diode table (MS20_LW) is tools/gen_d1555.py's, and within its bound" ${PYTHON:-python3} tools/gen_d1555.py --check
run "ms20.h's LUTs (MS20_CUT, MS20_MVCA) and derived constants match tools/gen_luts.py" ${PYTHON:-python3} tools/gen_luts.py --check
if [ "$(uname -s)" = Darwin ] && command -v swift >/dev/null 2>&1; then   # (SwiftUI, AppKit, CoreMIDI: macOS only)
    run "the panel app (mac/): decoding the firmware's messages, the model, every jack on the panel" sh -c "cd mac && swift test -q"
fi
if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ]; then   # (the counter instruments arm64 assembly)
    run "tools/blockcount: the per-block instruction counter (known counts; counted and plain sound the same)" \
        sh -c "${PYTHON:-python3} tools/blockcount/run.py --selftest && ${PYTHON:-python3} tools/blockcount/run.py --scenario idle/INIT --scenario held/DFAM_KICK --scenario 'esp clip/ESP_CLIP' >/dev/null"
    # (the limit: the FM-1's costliest block is 21.3 + 81.1 % of the budget a million instructions here, within -11 .. +7
    # points: tools/blockcount/README.md. 1.25 M is 123 % (130 % at the worst residual): the costliest block now, CRAZY
    # retriggered (1.22 M; 122.1 % on the FM-1), kept from growing. 100 % would be 0.97 M; WORST and CRAZY are over it)
    run "tools/blockcount: every scenario's costliest block under 1.25 M instructions (the FM-1 at 123 % of its budget)" \
        sh -c "${PYTHON:-python3} tools/blockcount/run.py --limit 1250000 >/dev/null"
fi
${CC:-cc} -O2 -Wall -Ifirmware/src -o "$OUT/render" tests/render.c
run "FM-1 app on the host: the default script plays, screens and sound" sh tests/run_host.sh
run "FM-1 MIDI: USB, the TRS jack, a clock, the channel" sh tests/run_host.sh tests/scripts/midi.txt

$CC -o "$OUT/ota_test" tests/ota_test.c
run "M-UPGRADE entry (FM-1)" "$OUT/ota_test" build/flat20.fwsc
head -c 60000 build/flat20.bin > "$OUT/old_app.bin"
python3 tools/fm1pkg_make.py "$OUT/old_app.bin" build/loader/ota.bin "$OUT/old.fwsc" >/dev/null
LDR_NAME=$(sed -n 's/^SCREEN_NAME = "\(.*\)".*/\1/p' tools/build.py)   # (the name the build gives it: every letter in the font)
$CC -DLDR_NAME="\"$LDR_NAME\"" -o "$OUT/ldr_screen_test" tests/ldr_screen_test.c
run "update loader's screen (from Skiff): UPDATE MODE, WRITING and its bar, UPDATE FAILED" "$OUT/ldr_screen_test" "$OUT"
$CC -o "$OUT/ldr_test" tests/ldr_test.c
run "update loader (FM-1): other app -> this build" "$OUT/ldr_test" "$OUT/old.fwsc" build/flat20.fwsc

run "installer (tools/fm1_install.py): install, and the update-mode resume checks the model" python3 tests/install_test.py

[ "$fail" = 0 ] && echo "ALL TESTS PASSED" || echo "SOME TESTS FAILED"
exit "$fail"
