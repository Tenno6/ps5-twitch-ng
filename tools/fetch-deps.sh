#!/bin/sh
# Fetch and build the third-party pieces that are not committed.
# Needs ps5-payload-sdk (default ~/ps5-payload-sdk), meson, ninja and git.
# --host also builds faac for the PC, needed only by tools/host_*.c tests
# (set HOST_CC to pick the compiler; default cc).
set -e
cd "$(dirname "$0")/../third_party"
SDK=${PS5_PAYLOAD_SDK:-$HOME/ps5-payload-sdk}

fetch() { # dir url commit
  [ -d "$1" ] || git clone "$2" "$1"
  git -C "$1" checkout -q "$3"
}
# faac 3.0.1 (LGPL-2.1): the AAC encoder
fetch faac           https://github.com/FreewareAdvancedAudio/faac.git abe837f95ef10b4c51eb5b4c7723ab5530d3c4e0
fetch ps5-discord-ng https://github.com/geodox/ps5-discord-ng.git     39c15c6c6a63158e13da82fd6709105e205bff16  # reference only

# Only the encoder library, AAC-LC, stereo.
opts="--buildtype=release --default-library=static -Ddecoder=false -Dfrontend=false \
  -Dmuxer=false -Dresampler=false -Dencoder-sbr=false -Dencoder-drc=false -Dmax-channels=2"

build() { # builddir prefix [meson args...]
  dir=$1 prefix=$2; shift 2
  [ -f "$dir/build.ninja" ] || meson setup "$dir" faac $opts "$@"
  ninja -C "$dir" libfaac/libfaac.a
  mkdir -p "$prefix/include" "$prefix/lib"
  cp faac/include/faac.h "$prefix/include/"
  cp "$dir/libfaac/libfaac.a" "$prefix/lib/"
}

# PS5 build -> third_party/prefix (used by the payload Makefiles)
build build-faac "$PWD/prefix" --cross-file "$SDK/toolchain/prospero.ini"

# PC build -> third_party/prefix-host (used by tools/host_*.c tests)
[ "$1" = "--host" ] || exit 0
CC="${HOST_CC:-cc}" build build-faac-host "$PWD/prefix-host"
