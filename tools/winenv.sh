# Sourced by the scripts that build for Windows on a Mac. ~/.cache/winsdk holds include/ and lib/
# copied from Visual Studio's C++ tools and the Windows SDK.
sdk=${WINSDK:-$HOME/.cache/winsdk}
lld=$(ls "$(rustc --print sysroot)"/lib/rustlib/*/bin/gcc-ld/lld-link)
PATH="$(dirname "$lld"):$PATH"
export INCLUDE="$sdk/include/msvc;$sdk/include/ucrt;$sdk/include/um;$sdk/include/shared"
export LIB="$sdk/lib/msvc;$sdk/lib/ucrt;$sdk/lib/um"
