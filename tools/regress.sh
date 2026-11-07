#!/usr/bin/env bash
# Phase 2 regression check: boot from a blank card and drive the Phase 1 race input
# schedule headless (single thread), then hash the run. Two builds that agree here took
# identical paths through boot, name entry, card format, movie, menus and the start of
# a race.
#
# usage: tools/regress.sh <ps2run> <out.txt> [frames] [every]
#   GS=none (default): no drawing, about 15x faster; hashes EE/IOP/SPU2 RAM and GS
#            memory every <every> frames (needs PS2_HASH_EVERY, engine/ builds only)
#   GS=cpu:  software rasterizer; also hashes the displayed frame every <every> frames
#            (works with the unchanged upstream build too)
#   GT4_WORK: directory with core.elf and disc.iso (game data, gitignored)
#   PS2_RTC:  the clock the game reads (fixed, so runs repeat)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
run=$(realpath "$1") out=$(realpath -m "$2") frames=${3:-7200} every=${4:-100}
gs=${GS:-none}
work=${GT4_WORK:-$here/engine/games/gt4}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
press=()
for p in 300:start 600:cross 720:left 760:cross 800:right 840:cross 960:cross 1150:cross \
         1350:cross 1450:right 1500:cross; do press+=(--press "$p"); done
for f in 1750 2000 2250 2500 2700 2900 3100 3300 3820 3940 4060 4180 4300 4420 4540 4660 \
         5000 5120 5240 5360 5480 5600 5720 5840 5960 6080 6300 6500 6700 6900 7100; do
    press+=(--press "${f}:cross")
done
dump=()
[ "$gs" != cpu ] || { mkdir "$tmp/frames"; dump=(--frames-dir "$tmp/frames" --frame-every "$every"); }
cd "$work"
start=$(date +%s.%N)
PS2_GS=$gs PS2_HASH_EVERY=$every PS2_RTC=${PS2_RTC:-1762500000} PS2_DUMP="$tmp/ram.bin" \
    "$run" core.elf --disc disc.iso --memcard "$tmp/card.ps2" --run "$frames" \
    "${dump[@]}" "${press[@]}" > "$tmp/log.txt" 2>&1 || true
end=$(date +%s.%N)
{
    grep -E '^\[hash\]' "$tmp/log.txt" || true
    [ "$gs" != cpu ] || (cd "$tmp/frames" && md5sum frame_*.ppm)
    echo "$(md5sum < "$tmp/ram.bin" | cut -d' ' -f1)  ram.bin"
    echo "$(md5sum < "$tmp/card.ps2" | cut -d' ' -f1)  card.ps2"
    grep -E '^\[ee\] stopped' "$tmp/log.txt" || echo "no stop line"
} > "$out"
printf 'regress (GS=%s): %s frames in %.0f s -> %s\n' "$gs" "$frames" "$(awk "BEGIN {print $end - $start}")" "$out"
