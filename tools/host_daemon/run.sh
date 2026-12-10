#!/bin/sh
# Build and run twitch-ng on a PC with simulated PS5 parts (tools/host_daemon/stubs.c),
# serving the real control page on http://127.0.0.1:8098. Data goes to $1 (default ./host-data).
# Needs gcc and python3. Nothing is streamed.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root="$here/../.."
data=${1:-$PWD/host-data}
out=${OUT:-$PWD/host-daemon}
mkdir -p "$data" "$out"
python3 "$root/tools/embed_html.py" "$root/twitch-ng/web/index.html" "$out/web_index.h"
gcc -O1 -g -msse2 -DDIR="\"$data\"" -I"$root/common" -I"$root/third_party/cjson" -I"$out" -w \
  "$root/twitch-ng/main.c" "$root/twitch-ng/scenes.c" "$root/common/scene_enc.c" "$root/common/http_server.c" \
  "$root/common/net_resolve.c" "$root/third_party/cjson/cJSON.c" "$here/stubs.c" -lpthread -lm -o "$out/twitch-ng-host"
exec "$out/twitch-ng-host"
