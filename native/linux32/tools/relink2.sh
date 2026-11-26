#!/bin/bash
# usage: relink2.sh N -> localweak, then relink.sh N
S=/tmp/claude-1000/-home-paul/a3579e3b-bc54-4cef-9391-b61602d1136a/scratchpad/agent_linux32
cd $S/work; PORT_ROOT=$S/work python3 ../tools/localweak.py > $S/weak$1.log 2>&1
$S/relink.sh $1
