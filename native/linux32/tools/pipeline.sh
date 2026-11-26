#!/bin/bash
# usage: pipeline.sh N   -> rebuild objects, resolve, link, run into runN
S=/tmp/claude-1000/-home-paul/a3579e3b-bc54-4cef-9391-b61602d1136a/scratchpad/agent_linux32
N=$1; cd $S; export PORT_ROOT=$S/work; rm -f finished$N
(cd work && python3 ../tools/build_objects.py --jobs 4 --timeout 120 > ../bo$N.log 2>&1)
python3 tools/ctorlabels.py > ctor$N.log 2>&1
(cd work && python3 ../tools/localweak.py > ../weak$N.log 2>&1)
python3 tools/collide.py > collide$N.log 2>&1
python3 tools/resolve.py > resolve$N.log 2>&1
python3 tools/vtmap.py >> resolve$N.log 2>&1
python3 tools/genvt.py >> resolve$N.log 2>&1
rm -f work/build/port/obj/zz_runtime__sdk_host.o; python3 tools/build_runtime.py > rt$N.log 2>&1
python3 tools/link.py > link$N.log 2>&1
mkdir -p run$N; cd run$N; GT4_ELF=$HOME/GT4Vita/engine/games/gt4/core.elf timeout 120 ../work/build/port/gt4 > out.txt 2>&1
echo finished > ../finished$N
