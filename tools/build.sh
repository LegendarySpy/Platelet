#!/bin/sh
# Builds build/Plat.app. Needs the Blood toolchain in workspace.blood on PATH.
set -eu
cd "$(dirname "$0")/.."
app=build/Plat.app
blood build plat.app.main -o build/plat
strip -x build/plat
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
mv build/plat "$app/Contents/MacOS/Plat"
minos=$(vtool -show-build "$app/Contents/MacOS/Plat" | awk '$1 == "minos" { print $2 }')
sed "s/MINOS/$minos/" tools/Info.plist > "$app/Contents/Info.plist"
cp app/icon/Plat.icns "$app/Contents/Resources/"
cp LICENSE NOTICE "$app/Contents/Resources/"
codesign --force --sign - "$app"
codesign --verify --strict "$app"
du -sh "$app"
