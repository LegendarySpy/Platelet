#!/bin/sh
# Rebuilds app/icon/Platelet.icns from tools/icon.py. Needs rsvg-convert.
set -eu
cd "$(dirname "$0")/.."
set_dir=$(mktemp -d)/Platelet.iconset
mkdir "$set_dir"
python3 tools/icon.py > "$set_dir/../icon.svg"
for s in 16 32 128 256 512; do
    rsvg-convert -w $s "$set_dir/../icon.svg" -o "$set_dir/icon_${s}x$s.png"
    rsvg-convert -w $((s * 2)) "$set_dir/../icon.svg" -o "$set_dir/icon_${s}x$s@2x.png"
done
iconutil -c icns "$set_dir" -o app/icon/Platelet.icns
