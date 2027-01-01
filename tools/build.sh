#!/bin/bash
# Kernel, boot loader and EFI system partition on Linux: tools/build.sh [toolchain] [sources] [kernel] [efi] [payload]
# No arguments: everything. The result is $WORK/esp (WORK is ./work by default).
# Commands run in docker, or in the root file system ROOTFS when it is set (the installer does that; root is needed then).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); export WORK=${WORK:-$ROOT/work} JOBS=${JOBS:-$(nproc)}
. "$ROOT/tools/common.sh"
[ $# -gt 0 ] || set -- toolchain sources kernel efi payload
OUT=/work/UniXNU/out/dragon-q8b/$PROFILE/dragon_q8b_macos
mkdir -p "$WORK"
run() {
  local command='git config --global --replace-all safe.directory "*"; '"$1"
  if [ -n "${ROOTFS:-}" ]; then
    unshare --mount --fork bash -euc 'R=$1; mount --make-rprivate /
      mkdir -p "$R/work"; mount --bind "$2" "$R/work"; mount -t proc proc "$R/proc"; mount --rbind /dev "$R/dev"; mount -t tmpfs tmpfs "$R/tmp"
      cat /etc/resolv.conf > "$R/etc/resolv.conf"
      exec chroot "$R" /usr/bin/env -i PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin HOME=/root LC_ALL=C.UTF-8 JOBS="$3" \
        UNIXNU_UNIQUE_CHIP_ID="${UNIXNU_UNIQUE_CHIP_ID:-}" sh -c "cd /work/UniXNU 2>/dev/null || cd /work; exec bash -euc \"\$0\"" "$4"' _ "$ROOTFS" "$WORK" "$JOBS" "$command"
  else
    docker run --rm --cpus "$JOBS" -v "$WORK:/work" -w /work/UniXNU -e JOBS="$JOBS" ${UNIXNU_UNIQUE_CHIP_ID:+-e UNIXNU_UNIQUE_CHIP_ID} \
      drakenfruit-toolchain bash -euc "$command"
  fi
}
# UniXNU writes next to the board description, so it gets a copy.
rm -rf "$WORK/device"; cp -a "$ROOT/device" "$WORK/device"; cp "$ROOT/tools/logo.py" "$ROOT/tools/make-plugin-trust.py" "$ROOT/installer/resign.py" "$WORK/"
sed -i "s/^os_profile = .*/os_profile = \"$PROFILE\"/" "$WORK/device/board.toml"
if [ -n "${MEMORY_SIZE:-}" ]; then   # less than 16 GB: the kernel window and the memory node end earlier
  sed -i "s/^owned_memory_size = .*/owned_memory_size = \"$MEMORY_SIZE\"/" "$WORK/device/board.toml"
  sed -i "s/reg = <0x0 0x80000000 0x3 0x80000000>;/$(printf 'reg = <0x0 0x80000000 0x%x 0x%x>;' $(((MEMORY_SIZE + 0x90000000) >> 32)) $(((MEMORY_SIZE + 0x90000000) & 0xffffffff)))/" "$WORK"/device/dts/*.dts
fi

for step; do echo "== $step"; case $step in
toolchain)
  [ -z "${ROOTFS:-}" ] || continue
  if [ -z "${TOOLCHAIN_FROM_SOURCE:-}" ] && docker image inspect drakenfruit-toolchain >/dev/null 2>&1; then continue; fi
  if [ -z "${TOOLCHAIN_FROM_SOURCE:-}" ] && asset "toolchain-$(uname -m).tar.zst" "$WORK/toolchain.tar.zst"; then
    zstd -dc "$WORK/toolchain.tar.zst" | docker import - drakenfruit-toolchain; rm "$WORK/toolchain.tar.zst"
  else docker build --build-arg JOBS="$JOBS" ${REGISTRY:+--build-arg REGISTRY="$REGISTRY"} -t drakenfruit-toolchain "$ROOT/docker"; fi ;;
sources)
  # One archive with every pinned source. Without it (or with UPSTREAM=1) they are cloned from their own sites.
  if [ ! -d "$WORK/UniXNU" ] && [ -z "${UPSTREAM:-}" ] && asset sources.tar.zst "$WORK/sources.tar.zst"; then
    zstd -dc "$WORK/sources.tar.zst" | tar x --no-same-owner -C "$WORK"; rm "$WORK/sources.tar.zst"
  fi
  checkout UniXNU "$UNIXNU_COMMIT"; checkout Ath12kWifi "$ATH12K_COMMIT"; checkout QcaBluetooth "$QCABT_COMMIT"
  mark=$WORK/UniXNU/.drakenfruit   # the build of macOS these sources are patched for
  [ -f "$mark" ] || { git -C "$WORK/UniXNU" apply "$ROOT"/patches/*.patch; : > "$mark"; }
  before=$(cat "$mark")
  if [ "$before" != "$BUILD" ]; then
    for name in UniXNU QcaBluetooth; do
      if [ -f "$ROOT/patches/${before:-none}/$name.patch" ]; then git -C "$WORK/$name" apply -R "$ROOT/patches/$before/$name.patch"; fi
      if [ -f "$ROOT/patches/$BUILD/$name.patch" ]; then git -C "$WORK/$name" apply "$ROOT/patches/$BUILD/$name.patch"; fi
    done
    echo "$BUILD" > "$mark"
  fi
  mkdir -p "$WORK/fw/q8b11" "$WORK/fw-gpu"; while read -r sum name url; do download "$sum" "$WORK/fw/$name" "$url"; done < "$ROOT/tools/firmware.txt"
  run './unixnu defconfig --device /work/device dragon_q8b_macos_defconfig; ./unixnu fetch
    cd /work/Ath12kWifi; [ -d deps/linux/drivers/net/wireless/mediatek/mt76 ] || { bash tools/fetch-sources.sh; git -C deps/linux sparse-checkout add drivers/net/wireless/mediatek/mt76; }' ;;
kernel)
  run 'cp /work/device/vendor/fileset-*-symbols.json kits/XnuPrelink/fixtures/
    git -C drivers/AppleKeyStoreState checkout -q .; git -C drivers/AppleKeyStoreState apply /work/device/patches/keystore/*.patch
    ./unixnu defconfig --device /work/device dragon_q8b_macos_defconfig; ./unixnu tree; ./unixnu build kernel' ;;
efi)
  run 'git -C drivers/DarwinBoot checkout -q .; git -C drivers/DarwinBoot apply /work/device/patches/efi/*.patch
    ./unixnu build package --target RELEASE
    cd '$OUT'/tree; TARGET=DEBUG CONF_PATH='$OUT'/package/Build/Conf CLANG_BIN='$OUT'/toolchain/ \
    UNIXNU_EDK2=$(echo /work/UniXNU/out/feeds/mu_basecore-*) bash scripts/build-darwinboot.sh' ;;
payload)
  # The machine identifier is random, one per installation: Ethernet addresses come from it. Keep the file between builds.
  [ -s "$WORK/chip-id" ] || od -An -N8 -tx8 /dev/urandom | tr -d ' ' > "$WORK/chip-id"
  export UNIXNU_UNIQUE_CHIP_ID; UNIXNU_UNIQUE_CHIP_ID=$(cat "$WORK/chip-id")
  # Programs for macOS that only a Mac can build: from work/userland (tools/build-userland.sh) or from the release.
  # GPU=vulkan: Metal that goes through Vulkan instead of the native driver.
  ADDON=native; [ "${GPU:-}" != vulkan ] || ADDON=userland
  if [ ! -f "$WORK/userland/$ADDON.addon" ]; then
    asset userland.tar.zst "$WORK/userland.tar.zst"; mkdir -p "$WORK/userland"; zstd -dc "$WORK/userland.tar.zst" | tar x -C "$WORK/userland"
  fi
  # Two Apple files are patched on the target: bluetoothd (docs/hardware.md, Bluetooth) and the password module (Passwords).
  if [ -n "${SYSTEM:-}" ]; then
    cp "$SYSTEM/usr/sbin/bluetoothd" "$WORK/bluetoothd.orig"
    cp "$SYSTEM/System/Library/OpenDirectory/Modules/PlistFile.bundle/Contents/MacOS/PlistFile" "$WORK/PlistFile.orig"
  fi
  [ -f "$WORK/PlistFile.orig" ] ||
    echo "No system volume (SYSTEM=/path/to/the/root of this macOS build): no Bluetooth, and no user can be created" >&2
  mkdir -p "$WORK/bin"; cp "$ROOT/tools/install-command-line-tools" "$WORK/bin/"
  # Trust caches of the three macOS volumes: without them AMFI does not let system programs run.
  run './unixnu ipsw fetch StaticTrustCache Cryptex1,SystemTrustCache Cryptex1,AppTrustCache AppleLogo
    cp /work/userland/'$ADDON'.addon /work/full.addon; set -- /work/userland/userland.trust
    python3 scripts/addon-add-dir.py /work/full.addon /work/full.addon fw /work/fw usr/local/bin /work/bin
    if [ -f /work/PlistFile.orig ]; then
      rm -rf /work/bt; mkdir -p /work/bt/sbin /work/bt/od; python3 /work/resign.py --thin /work/bluetoothd.orig /work/bt/thin
      python3 /work/QcaBluetooth/tools/native_macos27.py /work/bt/thin --output /work/bt/patched
      install -m 755 /work/bt/patched /work/bt/sbin/bluetoothd
      python3 /work/resign.py --thin /work/PlistFile.orig /work/bt/od/PlistFile; chmod 755 /work/bt/od/PlistFile
      python3 /work/resign.py --return-zero /work/bt/od/PlistFile __plistfile_attrs_is_eligible_for_sepCredential
      python3 /work/make-plugin-trust.py - /work/bt/trust $(python3 /work/resign.py /work/bt/sbin/bluetoothd /work/bt/od/PlistFile)
      set -- "$@" /work/bt/trust
      python3 scripts/addon-add-dir.py /work/full.addon /work/full.addon sbin /work/bt/sbin
      python3 scripts/addon-add-dir.py /work/full.addon /work/full.addon od /work/bt/od
    fi
    # The static cache of the system goes first; it is also the largest.
    python3 scripts/bundle-ipsw-trust.py /work/trust.bin $(ls -S out/ipsw/'$BUILD'/*.trustcache) "$@"
    ./unixnu build payload --gpu-addon /work/full.addon --owner-trust-cache /work/trust.bin
    rm -rf /work/esp; mkdir /work/esp; mcopy -s -i '$OUT'/payload/payload.img ::/EFI /work/esp/
    cp '$OUT'/package/Build/Out/AARCH64-RELEASE/UniXNU.efi /work/esp/EFI/UniXNU/
    cp '$OUT'/tree/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi /work/esp/EFI/UniXNU/Payloads/
    mkdir -p /work/esp/EFI/BOOT; cp /work/esp/EFI/UniXNU/UniXNU.efi /work/esp/EFI/BOOT/BOOTAA64.EFI
    python3 /work/logo.py out/ipsw/'$BUILD'/applelogo*.im4p /work/esp/EFI/UniXNU/Payloads/logo.bin' ;;
*) echo "unknown step: $step" >&2; exit 2 ;;
esac; done
