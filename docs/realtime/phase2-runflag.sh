#!/bin/bash
# runflag.sh NAME "-DP2_X=1 ..."  -> results/NAME/{summary.txt,hashdiff.txt}
S=/private/tmp/claude-501/s/766480459834/scratchpad
cd $S/exp
R=$S/results/$1; mkdir -p $R
BC_CFLAGS="${OPT:--Os} -ffp-contract=off -fno-builtin -fno-stack-protector $2" python3 tools/blockcount/run.py --rebuild > $R/run.txt 2>&1
cp build/blockcount/summary.txt $R/
cd build/blockcount/out
: > $R/hashdiff.txt
for f in *.counts; do a=$(tail -1 $f); b=$(tail -1 $S/base/$f); [ "$a" = "$b" ] || echo "$f" >> $R/hashdiff.txt; done
mkdir -p $R/out; cp *.counts $R/out/
echo "$1: $(wc -l < $R/hashdiff.txt) scenarios differ; $(grep 'highest block' $R/summary.txt); $(grep 'lowest block' $R/summary.txt)"
