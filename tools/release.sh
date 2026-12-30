#!/bin/bash
# Files of a release, on Linux with docker: tools/release.sh DIRECTORY [toolchain] [sources] [userland]
#   toolchain-<machine>.tar.zst  root file system with clang, ld64 and the installer's tools (run once on x86_64 and once on aarch64)
#   sources.tar.zst              every pinned source and firmware file we may redistribute, fresh from its own site
#   linux-apfs-rw.tar.gz         APFS module for the installer
#   userland.tar.zst             programs for macOS from work/userland (tools/build-userland.sh on a Mac)
# release.sha256 in the repository is updated. To move to new versions change the pins (docker/Dockerfile, tools/common.sh,
# tools/firmware.txt, device/feeds.toml), run this again, commit, tag the commit with the name in RELEASE and upload the directory.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); mkdir -p "$1"; DIR=$(cd "$1" && pwd); shift; . "$ROOT/tools/common.sh"
APFS_RW=v0.3.22
[ $# -gt 0 ] || set -- toolchain sources userland
add() {
  local sum; sum=$(sha256sum "$DIR/$1" | cut -d' ' -f1); touch "$ROOT/release.sha256"
  { grep -v " $1\$" "$ROOT/release.sha256" || true; echo "$sum  $1"; } | sort -k2 > "$ROOT/release.new"; mv "$ROOT/release.new" "$ROOT/release.sha256"
  ls -lh "$DIR/$1"
}
for step; do case $step in
toolchain)
  TOOLCHAIN_FROM_SOURCE=1 "$ROOT/tools/build.sh" toolchain
  id=$(docker create drakenfruit-toolchain true); name=toolchain-$(uname -m).tar.zst
  docker export "$id" | zstd -T0 -15 -q -f -o "$DIR/$name"; docker rm "$id" > /dev/null; add "$name" ;;
sources)
  export WORK; WORK=$(mktemp -d "$DIR/sources.XXXX")
  UPSTREAM=1 "$ROOT/tools/build.sh" sources
  # Left out: Apple's corecrypto forbids redistribution in any form, and the license of the ADSP firmware is not clear.
  # tools/build.sh gets both from their own sites. The clones carry no copy of them in their history.
  rm -rf "$WORK"/UniXNU/out/feeds/corecrypto-* "$WORK/fw/adsp.mbn" "$WORK/device"
  tar c --owner=0 --group=0 -C "$WORK" UniXNU Ath12kWifi QcaBluetooth fw fw-gpu | zstd -T0 -15 --long=27 -q -f -o "$DIR/sources.tar.zst"
  rm -rf "$WORK"; add sources.tar.zst
  fetch "https://github.com/linux-apfs/linux-apfs-rw/archive/refs/tags/$APFS_RW.tar.gz" "$DIR/linux-apfs-rw.tar.gz"; add linux-apfs-rw.tar.gz ;;
userland)
  tar c --owner=0 --group=0 -C "${WORK:-$ROOT/work}/userland" userland.addon native.addon userland.trust | zstd -19 -q -f -o "$DIR/userland.tar.zst"; add userland.tar.zst ;;
*) echo "unknown step: $step" >&2; exit 2 ;;
esac; done
