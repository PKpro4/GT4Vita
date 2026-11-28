#!/usr/bin/env bash
# Personal-use bubble art from the owner's OWN Vita screenshot (gitignored: engine/games/ is not tracked; never ship it).
# usage: tools/make_livearea_personal.sh <screenshot.png>   (a 960x544 Vita screenshot of the game; game area x117..843)
set -euo pipefail
shot=${1:?screenshot path}
out=$(cd "$(dirname "$0")/.." && pwd)/engine/games/gt4/livearea
mkdir -p "$out/old"; for f in icon0 bg startup; do [ -f "$out/$f.png" ] && cp -n "$out/$f.png" "$out/old/$f.png"; done
# below the fps overlay (y >= 100), inside the game area
magick "$shot" -crop 726x432+117+100 +repage -resize 840x500! -colors 255 "PNG8:$out/bg.png"
magick "$shot" -crop 726x410+117+110 +repage -resize 280x158! -colors 255 "PNG8:$out/startup.png"
magick "$shot" -crop 400x400+327+130 +repage -resize 128x128! -colors 255 "PNG8:$out/icon0.png"
identify "$out"/*.png
