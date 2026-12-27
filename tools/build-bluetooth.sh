#!/bin/bash
# Bluetooth programs, Mac only: tools/build-bluetooth.sh. Result: work/bluetooth, prints their CDHashes.
# Apple's bluetoothd is not touched here: the payload step of tools/build.sh patches and signs it on the target.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); WORK=${WORK:-$ROOT/work}; S=$WORK/QcaBluetooth; O=$WORK/bluetooth
{ [ -d "$S" ] || { git clone https://github.com/UniXNU/QcaBluetooth "$S"; git -C "$S" checkout -q 2e10ce0; }
  rm -rf "$O"; mkdir -p "$O"/{build,own,sbin,lib,daemon}
  python3 "$S/tools/build-bluetool.py" --output "$O/build" --os macos27 --pagesize 16384
  python3 "$S/tools/build-type0.py" --output "$O/build" --os macos27 --pagesize 16384
  install -m 755 "$O/build/BlueTool" "$O/sbin/"; install -m 755 "$O/build/QcaBTType0.dylib" "$O/lib/"
  xcrun clang -target arm64e-apple-macos27.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -O2 -Wall -Wextra -Werror \
    -framework CoreFoundation -framework IOKit "$ROOT/bluetooth/dragonbt.c" -o "$O/own/dragonbt"
  codesign --force --sign - --pagesize 16384 --identifier dev.q8b.bluetooth "$O/own/dragonbt"
  cp "$ROOT/bluetooth/dev.q8b.bluetooth.plist" "$O/daemon/"; } >&2
for f in own/dragonbt sbin/BlueTool lib/QcaBTType0.dylib; do codesign -dvvv "$O/$f" 2>&1 | sed -n 's/^CDHash=//p'; done
