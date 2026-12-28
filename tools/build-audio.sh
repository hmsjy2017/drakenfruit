#!/bin/bash
# CoreAudio plug-in and the daemon for headset buttons, Mac only: tools/build-audio.sh. Result: work/DragonAudio.driver and work/keys, prints their CDHashes.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); WORK=${WORK:-$ROOT/work}; B=$WORK/DragonAudio.driver; K=$WORK/keys
rm -rf "$B"; mkdir -p "$B/Contents/MacOS"; cp "$ROOT/audio/Info.plist" "$B/Contents/"
xcrun clang -target arm64e-apple-macos27.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -I "$ROOT/device/package" -O2 -Wall -Wextra -Werror -bundle -fvisibility=hidden \
  -framework CoreFoundation -framework IOKit "$ROOT/audio/DragonAudioPlugIn.c" -o "$B/Contents/MacOS/DragonAudio"
codesign --force --sign - --pagesize 16384 --identifier dev.q8b.audio "$B" 2>/dev/null
codesign -dvvv "$B" 2>&1 | sed -n 's/^CDHash=//p'
rm -rf "$K"; mkdir -p "$K"/{bin,daemon}; cp "$ROOT/audio/dev.q8b.keys.plist" "$K/daemon/"
xcrun clang -target arm64e-apple-macos27.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -I "$ROOT/device/package" -O2 -Wall -Wextra -Werror \
  -framework CoreFoundation -framework IOKit "$ROOT/audio/dragonkeys.c" -o "$K/bin/dragonkeys"
# Without the entitlement macOS makes no virtual HID device.
codesign --force --sign - --pagesize 16384 --identifier dev.q8b.keys --entitlements "$ROOT/audio/dragonkeys.entitlements" "$K/bin/dragonkeys" 2>/dev/null
codesign -dvvv "$K/bin/dragonkeys" 2>&1 | sed -n 's/^CDHash=//p'
