#!/usr/bin/env bash
# Plain placeholder LiveArea art for the VPK: generated text on a gradient, no game
# artwork or logos. The Vita wants 8-bit indexed PNGs.
# usage: tools/make_livearea.sh   (writes engine/host/vita/sce_sys/)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
out=$here/engine/host/vita/sce_sys
mkdir -p "$out/livearea/contents"
font=DejaVu-Sans-Bold
art() { # width height pointsize text file
    magick -size "$1x$2" gradient:'#1b2a3a-#0b0f14' -font "$font" -fill '#e8eef4' -pointsize "$3" \
        -gravity center -annotate +0+0 "$4" -colors 64 "PNG8:$5"
}
art 128 128 30 'GT4Vita' "$out/icon0.png"
art 840 500 72 'GT4Vita' "$out/livearea/contents/bg.png"
art 280 158 34 'GT4Vita' "$out/livearea/contents/startup.png"
cat > "$out/livearea/contents/template.xml" <<'EOF'
<?xml version="1.0" encoding="utf-8"?>
<livearea style="a1" format-ver="01.00" content-rev="1">
  <livearea-background>
    <image>bg.png</image>
  </livearea-background>
  <gate>
    <startup-image>startup.png</startup-image>
  </gate>
</livearea>
EOF
file "$out/icon0.png" "$out/livearea/contents/bg.png" "$out/livearea/contents/startup.png"
