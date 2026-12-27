#!/bin/bash
# CoreAudio plug-in, Mac only: tools/build-audio.sh. Result: work/DragonAudio.driver, prints its CDHash.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); WORK=${WORK:-$ROOT/work}; B=$WORK/DragonAudio.driver
rm -rf "$B"; mkdir -p "$B/Contents/MacOS"; cp "$ROOT/audio/Info.plist" "$B/Contents/"
xcrun clang -target arm64e-apple-macos27.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -I "$ROOT/device/package" -O2 -Wall -Wextra -Werror -bundle -fvisibility=hidden \
  -framework CoreFoundation -framework IOKit "$ROOT/audio/DragonAudioPlugIn.c" -o "$B/Contents/MacOS/DragonAudio"
codesign --force --sign - --pagesize 16384 --identifier dev.q8b.audio "$B" 2>/dev/null
codesign -dvvv "$B" 2>&1 | sed -n 's/^CDHash=//p'
