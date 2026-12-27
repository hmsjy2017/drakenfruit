#!/bin/bash
# wpa_supplicant for Wi-Fi, Mac only: tools/build-wifi.sh. Result: work/wifi, prints its CDHash.
# The en0 name in the parameters is nominal: the program talks to the driver through a control socket.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); WORK=${WORK:-$ROOT/work}; S=$WORK/Ath12kWifi; O=$WORK/wifi
{ [ -d "$S" ] || { git clone https://github.com/UniXNU/Ath12kWifi "$S"; git -C "$S" checkout -q aa9a1b0; }
  [ -d "$S/deps/linux" ] || python3 "$S/tools/fetch-sources.py"
  mkdir -p "$S/out"; python3 "$S/tools/build-supplicant.py" --target macos
  rm -rf "$O"; mkdir -p "$O"/{bin,daemon}; cp "$S/out/wpa-macos/bin/wpa_supplicant" "$ROOT/wifi/wpa_supplicant.conf" "$O/bin/"; cp "$ROOT/wifi/dev.q8b.wifi.plist" "$O/daemon/"
  codesign --force --sign - --pagesize 16384 --identifier dev.q8b.wifi "$O/bin/wpa_supplicant"; } >&2
codesign -dvvv "$O/bin/wpa_supplicant" 2>&1 | sed -n 's/^CDHash=//p'
