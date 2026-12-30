#!/bin/bash
# Bluetooth programs, Mac only: tools/build-bluetooth.sh. Result: work/bluetooth, prints their CDHashes.
# Apple's bluetoothd is not touched here: the payload step of tools/build.sh patches and signs it on the target.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); WORK=${WORK:-$ROOT/work}; O=$WORK/bluetooth; S=$O/src
{ [ -d "$WORK/QcaBluetooth" ] || { git clone https://github.com/UniXNU/QcaBluetooth "$WORK/QcaBluetooth"; git -C "$WORK/QcaBluetooth" checkout -q 2e10ce0; }
  rm -rf "$O"; mkdir -p "$O"/{build,own,sbin,lib,daemon}; git clone -q "$WORK/QcaBluetooth" "$S"   # without the patches of tools/build.sh
  python3 "$S/tools/build-bluetool.py" --output "$O/build" --os macos27 --pagesize 16384
  # QcaBTType0 fits one build of bluetoothd, so there is one for each version of macOS; they differ in the name.
  for patch in none "$ROOT"/patches/*/QcaBluetooth.patch; do
    [ "$patch" = none ] || git -C "$S" apply "$patch"
    python3 "$S/tools/build-type0.py" --output "$O/build" --os macos27 --pagesize 16384
    library=$(python3 -c "import sys; sys.path.insert(0, '$S/tools'); import native_macos27 as n; print(n.NATIVE_DYLIB.decode())")
    install -m 755 "$O/build/QcaBTType0.dylib" "$O/lib/${library##*/}"
    git -C "$S" checkout -q .
  done
  install -m 755 "$O/build/BlueTool" "$O/sbin/"
  xcrun clang -target arm64e-apple-macos27.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -O2 -Wall -Wextra -Werror \
    -framework CoreFoundation -framework IOKit "$ROOT/bluetooth/dragonbt.c" -o "$O/own/dragonbt"
  codesign --force --sign - --pagesize 16384 --identifier dev.q8b.bluetooth "$O/own/dragonbt"
  cp "$ROOT/bluetooth/dev.q8b.bluetooth.plist" "$O/daemon/"; } >&2
for f in "$O"/own/dragonbt "$O"/sbin/BlueTool "$O"/lib/*.dylib; do codesign -dvvv "$f" 2>&1 | sed -n 's/^CDHash=//p'; done
