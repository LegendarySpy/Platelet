#!/bin/sh
# Builds build/Platelet.dmg. Needs uv, and what tools/build.sh needs.
# With SIGN_IDENTITY, APPLE_ID, APPLE_PASSWORD and APPLE_TEAM_ID it is signed and notarized.
set -eu
cd "$(dirname "$0")/.."
dmg=build/Platelet.dmg
tools/build.sh
uvx dmgbuild@1.6.5 -s tools/dmg.py Platelet "$dmg"
[ -n "${SIGN_IDENTITY:-}" ] || exit 0
codesign --force --timestamp --sign "$SIGN_IDENTITY" "$dmg"
[ -n "${APPLE_PASSWORD:-}" ] || { echo "Signed, but not notarized: no APPLE_PASSWORD."; exit 0; }
xcrun notarytool submit "$dmg" --apple-id "$APPLE_ID" --password "$APPLE_PASSWORD" --team-id "$APPLE_TEAM_ID" --wait
xcrun stapler staple "$dmg"
spctl --assess --type open --context context:primary-signature --verbose "$dmg"
