#!/bin/sh
# Rebuilds app/icon/Platelet.icns and Platelet.ico from tools/icon.py. Needs rsvg-convert.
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

# Windows icons have no margin around them.
sed 's/viewBox="[^"]*"/viewBox="100 100 824 824"/' "$set_dir/../icon.svg" > "$set_dir/../edge.svg"
cd "$set_dir/.."
for s in 16 24 32 48 64 128 256; do rsvg-convert -w $s -h $s edge.svg -o $s.png; done
python3 "$OLDPWD/tools/ico.py" "$OLDPWD/app/icon/Platelet.ico" 16.png 24.png 32.png 48.png 64.png 128.png 256.png
