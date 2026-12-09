#!/bin/sh
# Fetch and build the third-party pieces that are not committed.
# Needs ps5-payload-sdk (default ~/ps5-payload-sdk), cmake and git.
# --host also builds fdk-aac for the PC, needed only by tools/host_*.c tests
# (set HOST_CC / HOST_CXX to pick the compiler; default cc / c++).
set -e
cd "$(dirname "$0")/../third_party"
SDK=${PS5_PAYLOAD_SDK:-$HOME/ps5-payload-sdk}

fetch() { # dir url commit
  [ -d "$1" ] || git clone "$2" "$1"
  git -C "$1" checkout -q "$3"
}
fetch fdk-aac        https://github.com/mstorsjo/fdk-aac.git      ec82feb39662ac77e24ee9b324d5962e91bc79c5
fetch ps5-discord-ng https://github.com/geodox/ps5-discord-ng.git 39c15c6c6a63158e13da82fd6709105e205bff16  # reference only

common="-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DBUILD_PROGRAMS=OFF \
  -DFDK_AAC_INSTALL_CMAKE_CONFIG_MODULE=OFF -DFDK_AAC_INSTALL_PKGCONFIG_MODULE=OFF"

# PS5 build -> third_party/prefix (used by the payload Makefiles)
cmake -S fdk-aac -B build-fdk $common -DCMAKE_TOOLCHAIN_FILE="$SDK/toolchain/prospero.cmake" \
  -DCMAKE_INSTALL_PREFIX="$PWD/prefix"
cmake --build build-fdk -j && cmake --install build-fdk

# PC build -> third_party/prefix-host (used by tools/host_*.c tests)
[ "$1" = "--host" ] || exit 0
cmake -S fdk-aac -B build-fdk-host $common -DCMAKE_C_COMPILER="${HOST_CC:-cc}" \
  -DCMAKE_CXX_COMPILER="${HOST_CXX:-c++}" -DCMAKE_INSTALL_PREFIX="$PWD/prefix-host"
cmake --build build-fdk-host -j && cmake --install build-fdk-host
