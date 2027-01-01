#!/bin/bash
# VideoToolbox plug-in of the hardware video decoder, Mac only: tools/build-video.sh. Result: work/video/DragonVideo.bundle, prints its CDHash.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); WORK=${WORK:-$ROOT/work}; B=$WORK/video/DragonVideo.bundle
rm -rf "$B"; mkdir -p "$B/Contents/MacOS"; cp "$ROOT/video/Info.plist" "$B/Contents/"
xcrun clang -target arm64e-apple-macos27.0 -isysroot "$(xcrun --sdk macosx --show-sdk-path)" -I "$ROOT/device/package" -O2 -Wall -Wextra -Werror -bundle -fvisibility=hidden \
  -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOKit -framework IOSurface -framework VideoToolbox "$ROOT/video/DragonVideo.c" -o "$B/Contents/MacOS/DragonVideo"
codesign --force --sign - --pagesize 16384 --identifier dev.q8b.video "$B" 2>/dev/null
codesign -dvvv "$B" 2>&1 | sed -n 's/^CDHash=//p'
