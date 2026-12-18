#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# same_sound.sh REV: is the engine's sound the same as at commit REV, byte for byte? Renders a knob sweep (sweep.c,
# through ms20_render) and ten tests/render.c patches (the torture patches, events, taps on the diode outputs, the
# filters singing) with ms20.h and render.c as they are at REV and as they are now, and compares the files.
# The block counter's sound hashes (tools/blockcount, 217 scenarios) are the other half: run.py at REV in a worktree
# and here, then compare the last line of every build/blockcount/out/*.counts.
set -e
REV=${1:?usage: same_sound.sh REV}
cd "$(dirname "$0")/../../.."
T=$(mktemp -d)
mkdir -p "$T/old"
git show "$REV:firmware/src/ms20.h" > "$T/old/ms20.h"
git show "$REV:tests/render.c" > "$T/old/render.c"
C=docs/realtime/checks
cc -O2 -ffp-contract=off -I"$T/old" -o "$T/sw_old" $C/sweep.c
cc -O2 -ffp-contract=off -Ifirmware/src -o "$T/sw_new" $C/sweep.c
"$T/sw_old" > "$T/a.raw"; "$T/sw_new" > "$T/b.raw"
cmp -s "$T/a.raw" "$T/b.raw" && echo "knob sweep: the same" || { echo "knob sweep: DIFFERS"; fail=1; }
cc -O2 -I"$T/old" -o "$T/r_old" "$T/old/render.c"
cc -O2 -Ifirmware/src -o "$T/r_new" tests/render.c
n=0; d=0
while IFS= read -r args; do
    n=$((n + 1))
    "$T/r_old" "$T/o.wav" 3 $args >/dev/null 2>&1; "$T/r_new" "$T/n.wav" 3 $args >/dev/null 2>&1
    cmp -s "$T/o.wav" "$T/n.wav" || { d=$((d + 1)); echo "DIFFERS: $args"; }
done <<'P'
on=48
v1wave=pulse v2wave=ring mix2=10 hppeak=10 lppeak=10 on=60 @500 off @900 on=72
white:espin esplevel=9 espbpf:extin esptrig:trig vco1:shclock sh:total eg2rev:lpcut mvca:freq wheel:gain hppeak=10 lppeak=10 e1delay=5 e2hold=5 on=48 @300 wheel=3 @800 button=1 @1200 off @1500 on=55
vco1:espin esplevel=4 espthr=5.5 v1wave=pulse v1scale=32 esptrig:shclock white:shin sh:lpcut lpeg=6 lpcut=5 on=48 @1000 off @1100 on=36
eg1rev:total kbdcv:mvcactl white:espin espbpf:mvcain mvca:extin esplevel=5 e1rel=3 on=48 @200 off @400 on=50 @600 off
kbdtrig:lineout on=48 @100 off @300 on=60 @310 off
mgrect:shclock pink:shin sh:freq fmmg=5 mgrate=10 hpmg=5 lpmg=5 lpeg=5 on=48 @700 off
vco2:trig e1atk=0 e1rel=0 e2atk=0 e2dec=0 e2rel=0 e2sus=5 mix2=10 on=48
lpcut=0 lppeak=10 on=48
lpcut=5 lppeak=9 hppeak=9 tap=esptrig vco1:espin esptrig:lpcut on=40
P
echo "render.c: $n renders, $d differ"
rm -rf "$T"
[ "$d" = 0 ] && [ -z "$fail" ]
