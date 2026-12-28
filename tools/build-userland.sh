#!/bin/bash
# The programs that run inside macOS: Metal plug-in for Adreno 690, CoreAudio plug-in, Wi-Fi and Bluetooth daemons, stand-in for
# daemons that must not run. Only on an Apple silicon Mac with Xcode or its command line tools; everybody else takes the result
# from the releases (tools/build.sh does it by itself).
# Needs ninja, bison 3.7+, flex, glslang, cmake, pkg-config, python3 (brew or conda-forge)
# and rustup with a toolchain: rustup toolchain install 1.98.0 --profile minimal -c rust-src
# Result: work/userland/userland.addon and userland.trust. They contain no Apple files.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); export WORK=${WORK:-$ROOT/work}
COMMIT=$(sed -n 's/^ARG UNIXNU_COMMIT=//p' "$ROOT/docker/Dockerfile")
mkdir -p "$WORK/userland"; cd "$WORK"; OUT=$WORK/userland
[ -d UniXNU ] || { git clone https://github.com/UniXNU/UniXNU; git -C UniXNU checkout -q "$COMMIT"; git -C UniXNU apply "$ROOT"/patches/*.patch; }
cd UniXNU; git submodule update --init drivers/{AdrenoMetal,Adreno740,GopFramebuffer,DarwinBoot} kits/{AdrenoPM4,AdrenoFirmware}
git -C drivers/AdrenoMetal checkout -q .; git -C drivers/AdrenoMetal clean -fdq bridge/patches; git -C drivers/AdrenoMetal apply "$ROOT"/patches/AdrenoMetal/*.patch
# UniXNU downloads and builds Mesa and metal2vulkan by itself.
python3 -c "import runpy; runpy.run_path('scripts/build-boot-runtime.py')['build_plugin']('macos27', 16384)"
PLUGIN=$PWD/build/adreno-metal-plugin-macos27
python3 scripts/absent-service/build.py "$WORK/absent" macos27 --pagesize 16384
python3 "$ROOT/tools/make-plugin-trust.py" "$PLUGIN" "$OUT/userland.trust" $("$ROOT/tools/build-audio.sh") $("$ROOT/tools/build-wifi.sh") $("$ROOT/tools/build-bluetooth.sh") \
  $(codesign -dvvv "$WORK/absent/bin/unixnu-absentd" 2>&1 | sed -n 's/^CDHash=//p')
rm -f "$OUT/userland.addon"
ADRENO_PLUGIN_DIR=$PLUGIN python3 scripts/make-gpu-addon.py --publish --no-daemon --allow-no-shader-cache --prefix GPUBundles "$OUT/userland.addon"
python3 scripts/addon-add-dir.py "$OUT/userland.addon" "$OUT/userland.addon" Library/Audio/Plug-Ins/HAL/DragonAudio.driver "$WORK/DragonAudio.driver" \
  bin "$WORK/keys/bin" Library/LaunchDaemons "$WORK/keys/daemon" bin "$WORK/absent/bin" bin "$WORK/wifi/bin" Library/LaunchDaemons "$WORK/wifi/daemon" \
  bin "$WORK/bluetooth/own" sbin "$WORK/bluetooth/sbin" lib "$WORK/bluetooth/lib" Library/LaunchDaemons "$WORK/bluetooth/daemon"
