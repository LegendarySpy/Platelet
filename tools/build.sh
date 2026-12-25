#!/bin/sh
# Builds build/Platelet.app. Needs the Blood toolchain in workspace.blood on PATH.
# SIGN_IDENTITY signs it for other Macs, and VERSION is 1.0 unless given.
set -eu
cd "$(dirname "$0")/.."
app=build/Platelet.app
blood build plat.app.main -o build/plat
strip -x build/plat
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
mv build/plat "$app/Contents/MacOS/Platelet"
minos=$(vtool -show-build "$app/Contents/MacOS/Platelet" | awk '$1 == "minos" { print $2 }')
sed -e "s/MINOS/$minos/" -e "s/VERSION/${VERSION:-1.0}/" tools/Info.plist > "$app/Contents/Info.plist"
cp app/icon/Platelet.icns "$app/Contents/Resources/"
cp LICENSE NOTICE "$app/Contents/Resources/"
if [ -n "${SIGN_IDENTITY:-}" ]; then
    codesign --force --options runtime --timestamp --sign "$SIGN_IDENTITY" "$app"
else
    codesign --force --sign - "$app"
fi
codesign --verify --strict "$app"
du -sh "$app"
