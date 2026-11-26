#!/bin/bash
# usage: ghid.sh hexaddr...   -> decompiled C for each (headless Ghidra, ~25 s)
cd /tmp/claude-1000/-home-paul/a3579e3b-bc54-4cef-9391-b61602d1136a/scratchpad/ghid
JAVA_HOME=$HOME/tools/jdk-25.0.5.1+2 $HOME/tools/ghidra_12.2_PUBLIC/support/analyzeHeadless $HOME/tools/ghidra_projects GT4 -process core.elf -noanalysis -scriptPath $HOME/tools/ghidra_scripts -postScript DecompileAt.java "$@" 2>&1 | awk '/DecompileAt.java>|GhidraScript/{p=1} p' | grep -v "^INFO\|^ (GhidraScript)\|^$"
