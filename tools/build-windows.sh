#!/bin/sh
# Builds build/Platelet.exe on a Mac. Needs the Blood toolchain in workspace.blood on PATH, Rust (for
# its lld-link), and the Windows files tools/winenv.sh looks for.
set -eu
cd "$(dirname "$0")/.."
. tools/winenv.sh
mkdir -p build
blood build plat.app.main --target windows-x64 -o build/Platelet.exe
ls -lh build/Platelet.exe | awk '{ print $5, $9 }'
