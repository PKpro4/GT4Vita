#!/usr/bin/env bash
# Phase 1 baseline measurement, the method of ps2-web-recomp's scripts/bench.sh
# (PS2_TIME wall time per frame, then the PS2_PROFILE sampler), plus held input
# so a race is actually driven. Headless runs are single-threaded and unthrottled:
# the time is the whole per-frame cost (EE + VU1 + GS submission + IOP).
#
# usage: tools/measure_linux.sh <state> <card> [frames] [hold-button]
#   state/card: paths relative to upstream/ps2-web-recomp/games/gt4 (gitignored)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
up=$here/upstream/ps2-web-recomp
game=$up/games/gt4
run=$up/build/native-gt4/ps2run
state=$1 card=$2 frames=${3:-600} hold=${4:-}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cd "$game"
start=$("$run" core.elf --disc disc.iso --load-state "$state" --run 1 2>&1 | sed -n 's/^\[state\] loaded frame //p')
press=()
[ -z "$hold" ] || press=(--press "$start:$hold:$((frames + 61))")
cp "$card" "$out/card.ps2"
PS2_TIME="+60,$frames" nice "$run" core.elf --disc disc.iso --memcard "$out/card.ps2" --load-state "$state" --run $((frames + 61)) "${press[@]}" 2>&1 | grep -E '^\[time\]'
cp "$card" "$out/card.ps2"
PS2_PROFILE="$out/cpu.prof" PS2_PROFILE_FROM=$((start + 60)) nice "$run" core.elf --disc disc.iso --memcard "$out/card.ps2" --load-state "$state" --run $((frames + 61)) "${press[@]}" > /dev/null 2>&1 || true
python3 -I "$up/scripts/profile_report.py" "$run" "$out/cpu.prof" 100000 > "$out/report.txt"
sed -n '1,/^$/p' "$out/report.txt"
# upstream groups VU1 AOT code (gen::vu1_*) with game code; split it out
awk '$2 ~ /^gen::vu1_/ {v += $1} $2 ~ /^gen::(m_.*_)?unit_/ {e += $1}
     END {printf "  split: EE translated code %.1f%%, VU1 AOT code %.1f%%\n\n", e, v}' "$out/report.txt"
sed -n '/^$/,$p' "$out/report.txt" | sed -n 2,13p
