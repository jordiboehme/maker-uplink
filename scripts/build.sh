#!/bin/sh
# Builds the firmware of one board.
# usage: scripts/build.sh <board> <version> <output folder>
# Writes maker-uplink-<board>-factory.bin (first install) and
# maker-uplink-<board>-ota.bin (update).
set -eu
board=${1:?board} version=${2:?version} out=${3:?output folder}
root=$(cd "$(dirname "$0")/.." && pwd)
config="$root/boards/$board.yaml"
[ -f "$config" ] || { echo "unknown board: $board" >&2; exit 1; }
mkdir -p "$out"
esphome -s version "$version" compile "$config"
build="$root/boards/.esphome/build/$board/build"
cp "$build/firmware.factory.bin" "$out/maker-uplink-$board-factory.bin"
cp "$build/firmware.ota.bin" "$out/maker-uplink-$board-ota.bin"
