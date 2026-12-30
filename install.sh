#!/bin/bash
# Drakenfruit installer: macOS on the Radxa Dragon Q8B. Run as root in any Linux on the board (USB stick or microSD):
#   sudo bash -c "$(wget -qO- https://raw.githubusercontent.com/wf1nder/drakenfruit/main/install.sh)"
# Not through a pipe: sudo-rs of Ubuntu 26.04 then stops the process that waits for an answer.
# It downloads macOS from Apple, builds the kernel on the board and writes everything to the NVMe drive you choose.
#
# Unattended: VERSION=1 DISK=/dev/nvme0n1 MODE=clean|update GPU=native|vulkan YES=1. Other settings: ASSETS=dir (release files from a directory),
# UPSTREAM=1 (sources from their own sites), KEEP=1 (keep build results of the previous run).
set -euo pipefail

DATA_UUID=0D5A6B1E-8B28-4C1A-9E1D-5C8280A690B1   # CONFIG_XNU_OWNER_DATA_VOLUME_UUID of the kernel
APFS=7C3457EF-0000-11AA-AA11-00306543ECAC ISC=69646961-6700-11AA-AA11-00306543ECAC ESP=C12A7328-F81F-11D2-BA4B-00C04FC93EC9
LINUX=0FC63DAF-8483-4772-8E79-3D69D8477DE4
MNT=/run/drakenfruit
WORK_GIB=40                                      # the build partition; it stays on the disk for updates
MIN_GIB=100
UNFINISHED= GPU_BEFORE=

bold() { printf '\n\033[1m%s\033[0m\n' "$*"; }
die() { printf '\033[31mError:\033[0m %s\n' "$*" >&2; exit 1; }
# The script itself may come from a pipe, so questions go to the terminal.
ask() { local reply; if [ -n "${YES:-}" ]; then echo "$2"; return; fi; read -r -p "$1 " reply < /dev/tty; echo "${reply:-$2}"; }
confirm() { case $(ask "$1 [y/N]" "${YES:+y}") in y|Y|yes) ;; *) return 1 ;; esac; }
part() { case $DISK in *[0-9]) echo "${DISK}p$1" ;; *) echo "$DISK$1" ;; esac; }

packages() {   # packages NAME...: install with whatever this Linux has
  if command -v apt-get >/dev/null; then apt-get update -qq || true; DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends "$@"
  elif command -v dnf >/dev/null; then dnf install -y -q "$@"
  elif command -v pacman >/dev/null; then pacman -Sy --noconfirm --needed "$@"
  elif command -v zypper >/dev/null; then zypper -n install "$@"
  else return 1; fi >&2
}

check_board() {
  bold "Checking the board"
  [ "$(uname -m)" = aarch64 ] || die "run this on the Dragon Q8B itself, not on another computer"
  [[ $(cat /proc/device-tree/compatible /sys/class/dmi/id/product_name 2>/dev/null | tr '\0' ' ') =~ [Dd]ragon[-\ ][Qq]8[Bb] ]] ||
    die "this is not a Radxa Dragon Q8B; the kernel fits only this board"
  [ -d /sys/firmware/efi ] || die "Linux was not started through UEFI"
  curl -fsSI --connect-timeout 20 https://updates.cdn-apple.com/ >/dev/null 2>&1 || curl -sI --connect-timeout 20 https://github.com >/dev/null || die "no Internet connection"

  local tool missing=()
  for tool in curl tar zstd sfdisk mkfs.ext4 blkdiscard unshare; do command -v $tool >/dev/null || missing+=("$tool"); done
  if [ ${#missing[@]} -gt 0 ]; then
    echo "Installing: ${missing[*]}"
    packages curl tar zstd e2fsprogs util-linux || true
    command -v sfdisk >/dev/null || packages fdisk || true
    for tool in "${missing[@]}"; do command -v "$tool" >/dev/null || die "$tool is missing, install it"; done
  fi

  # RAM: the kernel's window starts at 4 GiB. Its size in board.toml is for 16 GB.
  local end; end=$(sed -n 's/^\([0-9a-f]*\)-\([0-9a-f]*\) : System RAM/\1 \2/p' /proc/iomem | while read -r a b; do
    if [ $((0x$a)) -le $((0x100000000)) ] && [ $((0x$b)) -gt $((0x100000000)) ]; then echo $((0x$b + 1)); fi; done | tail -1)
  local window=$(( (${end:-0} - 0x110000000) / 0x200000 * 0x200000 )) full=$((0x2f0000000))
  [ "$window" -ge $((0x80000000)) ] || die "less than 8 GB of RAM"
  if [ "$window" -lt "$full" ]; then
    export MEMORY_SIZE; MEMORY_SIZE=$(printf '0x%x' "$window")
  fi
  echo "Board, memory, network: OK"
}

efivar() { od -An -tu1 -j4 -N1 "/sys/firmware/efi/efivars/$1-$2" 2>/dev/null | tr -d ' '; }

check_firmware() {
  bold "Checking the firmware settings"
  mountpoint -q /sys/firmware/efi/efivars || mount -t efivarfs efivarfs /sys/firmware/efi/efivars 2>/dev/null || true
  [ "$(efivar SecureBoot 8be4df61-93ca-11d2-aa0d-00e098032b8c)" != 1 ] ||
    die "Secure Boot is on. Turn it off in the setup (F2 at start) and run the installer again."
  local radxa=882f8c2b-9646-435f-8de5-f208ff80c1bd file
  file=/sys/firmware/efi/efivars/DisableBootOrder-$radxa
  case $(efivar DisableBootOrder $radxa) in
  0) echo "Boot order: OK" ;;
  '') echo "Cannot read the boot order setting. If the board does not start macOS by itself, press F2 at start:"
      echo "Radxa Platform Configuration > Boot Device Order > Prioritize UEFI Boot Order = Enabled" ;;
  *)  echo "The firmware ignores the UEFI boot order now, so another system could start instead of macOS."
      if confirm "Enable \"Prioritize UEFI Boot Order\"?"; then
        chattr -i "$file" 2>/dev/null || true
        printf '\007\000\000\000\000\000\000\000' > "$file" || echo "Could not change it. Set it by hand: F2 > Radxa Platform Configuration > Boot Device Order"
      fi ;;
  esac
}

check_apfs() {
  bold "Checking APFS support"
  if ! grep -qw apfs /proc/filesystems && ! modprobe apfs 2>/dev/null; then
    echo "Building the APFS module (linux-apfs-rw) for kernel $(uname -r)"
    local headers=/lib/modules/$(uname -r)/build src; src=$(mktemp -d -p /var/tmp)   # /run is noexec in Armbian
    command -v make >/dev/null && command -v gcc >/dev/null || packages gcc make || true
    if [ ! -e "$headers/Makefile" ]; then
      packages "linux-headers-$(uname -r)" || packages "kernel-devel-$(uname -r)" || packages linux-aarch64-headers || true
    fi
    [ -e "$headers/Makefile" ] || die "no headers for the running kernel in $headers. Install them, or start another Linux (Armbian and Radxa OS work)."
    asset linux-apfs-rw.tar.gz "$src.tar.gz"
    tar xzf "$src.tar.gz" --strip-components=1 -C "$src"
    make -j"$(nproc)" -C "$src" > "$src.log" 2>&1 || { tail -20 "$src.log"; die "the APFS module does not build for this kernel; start another Linux"; }
    modprobe libcrc32c 2>/dev/null || true
    insmod "$src/apfs.ko" || die "the APFS module does not load (see dmesg)"
  fi
  echo "APFS: OK"
}

choose_gpu() {   # an update offers the driver that is installed first
  [ -n "${GPU:-}" ] || { bold "Graphics driver"
    echo "  1) Native Metal: faster and more complete"
    echo "  2) Metal through Vulkan: the driver of releases before v0.2.0, if something draws wrong with the native one"
    local default=1; [ "$MODE" != update ] || [ "$GPU_BEFORE" = native ] || default=2   # releases before v0.2.0 left no record
    case $(ask "Number [$default]:" $default) in 1) GPU=native ;; 2) GPU=vulkan ;; *) die "no such choice" ;; esac; }
  case $GPU in native|vulkan) export GPU ;; *) die "GPU is native or vulkan" ;; esac
}

choose() {
  bold "macOS version"
  mapfile -t versions < <(grep -v '^#' "$ROOT/versions.txt")
  local i; for i in "${!versions[@]}"; do echo "  $((i + 1))) $(cut -d' ' -f2- <<< "${versions[$i]}" | sed 's/^ *//')"; done
  VERSION=${VERSION:-$(ask "Number [1]:" 1)}
  [[ $VERSION =~ ^[0-9]+$ ]] && [ "$VERSION" -ge 1 ] && [ "$VERSION" -le ${#versions[@]} ] || die "no such version"
  export PROFILE=${versions[$((VERSION - 1))]%% *}

  bold "Target drive"
  local disks=() name size model
  while read -r name size model; do
    if [ -n "$(lsblk -nro MOUNTPOINT "$name" | tr -d '\n')" ]; then echo "  -) $name $model: in use by this Linux, skipped"
    elif [ "$size" -lt $((MIN_GIB << 30)) ]; then echo "  -) $name $model: smaller than $MIN_GIB GiB, skipped"
    else disks+=("$name"); echo "  ${#disks[@]}) $name $model, $((size / 1000000000)) GB"; fi
  done < <(lsblk -bdnpo NAME,SIZE,MODEL | grep '^/dev/nvme')
  [ ${#disks[@]} -gt 0 ] || die "no suitable NVMe drive"
  if [ -n "${DISK:-}" ]; then [[ " ${disks[*]} " == *" $DISK "* ]] || die "$DISK is not in the list"
  elif [ ${#disks[@]} = 1 ]; then DISK=${disks[0]}; else
    local n; n=$(ask "Number:" ""); [[ $n =~ ^[0-9]+$ ]] && [ "$n" -ge 1 ] && [ "$n" -le ${#disks[@]} ] || die "no such drive"; DISK=${disks[$((n - 1))]}
  fi
  lsblk -o NAME,SIZE,PARTLABEL "$DISK"

  local labels; labels=$(lsblk -nro PARTLABEL "$DISK" | sed 's/\\x20/ /g' | paste -sd,)
  if [[ $labels == *"EFI,iSC,Macintosh HD,SystemOS,App,Data,Drakenfruit" ]]; then
    mkdir -p "$MNT/disk"; mount "$(part 7)" "$MNT/disk" 2>/dev/null && { [ -f "$MNT/disk/release" ] || UNFINISHED=1; GPU_BEFORE=$(cat "$MNT/disk/gpu" 2>/dev/null || true) BEFORE=$(cut -d' ' -f2 "$MNT/disk/release" 2>/dev/null || true); umount "$MNT/disk"; } || UNFINISHED=1
    if [ -n "$UNFINISHED" ] && [ "${MODE:-}" != clean ]; then
      bold "The previous installation on this drive was not finished"; confirm "Continue it?" || die "MODE=clean starts from the beginning"
      MODE=clean; choose_gpu; return
    fi
    UNFINISHED=
    if [ -z "${MODE:-}" ]; then
      bold "Drakenfruit is already on this drive"
      echo "  1) Update: new system and kernel; users, their files, programs and settings stay"
      echo "  2) Clean installation: erase everything"
      case $(ask "Number [1]:" 1) in 1) MODE=update ;; 2) MODE=clean ;; *) die "no such choice" ;; esac
    fi
    if [ "$MODE" = update ] && printf '%s\n' "${versions[@]:0:$((VERSION - 1))}" | grep -q "^$BEFORE "; then
      bold "This drive has a newer macOS"; confirm "Apple does not support going back with the same users and settings. Continue?" || die "choose a clean installation"
    fi
  else [ "${MODE:-clean}" = clean ] || die "there is nothing to update on $DISK"; MODE=clean; fi
  choose_gpu

  if [ "$MODE" = clean ] && [ -z "${YES:-}" ]; then
    printf '\n\033[31mEverything on %s will be erased.\033[0m\n' "$DISK"
    [ "$(ask "Type ERASE to continue:" "")" = ERASE ] || die "cancelled, nothing was changed"
  fi
}

partition() {
  bold "Partitioning $DISK"
  local total data; total=$(($(blockdev --getsize64 "$DISK") >> 30))
  data=$((total - 1 - 2 - 20 - 5 - 1 - WORK_GIB - 1)); [ $data -le 1024 ] || data=1024   # the kernel takes Data up to 1 TiB
  wipefs -qa "$DISK" 2> /dev/null
  sfdisk -q --wipe always --wipe-partitions always "$DISK" > /dev/null <<EOF
label: gpt
size=1GiB, type=$ESP, name="EFI"
size=2GiB, type=$ISC, name="iSC"
size=20GiB, type=$APFS, name="Macintosh HD"
size=5GiB, type=$APFS, name="SystemOS"
size=1GiB, type=$APFS, name="App"
size=${data}GiB, type=$APFS, name="Data"
size=${WORK_GIB}GiB, type=$LINUX, name="Drakenfruit"
EOF
  udevadm settle 2>/dev/null || sleep 2
  mkfs.ext4 -qF -L drakenfruit "$(part 7)"
}

prepare() {
  mkdir -p "$MNT/disk"; mount "$(part 7)" "$MNT/disk"
  export WORK=$MNT/disk/work ROOTFS=$MNT/disk/rootfs
  if [ "$MODE" = update ] && [ -z "${KEEP:-}" ]; then   # build from scratch, but the board keeps its identity
    rm -rf "$ROOTFS" "$WORK/UniXNU" "$WORK/Ath12kWifi" "$WORK/QcaBluetooth" "$WORK/userland" "$WORK/esp"
  fi
  mkdir -p "$WORK"
  if [ ! -x "$ROOTFS/usr/bin/python3" ]; then
    bold "Unpacking the toolchain"
    asset toolchain-aarch64.tar.zst "$MNT/disk/toolchain.tar.zst"
    mkdir -p "$ROOTFS"; zstd -dc "$MNT/disk/toolchain.tar.zst" | tar x -C "$ROOTFS"; rm "$MNT/disk/toolchain.tar.zst"
  fi
  [ -s "$WORK/chip-id" ] || [ ! -s "$MNT/disk/chip-id" ] || cp "$MNT/disk/chip-id" "$WORK/chip-id"
  if [ ! -s "$WORK/chip-id" ]; then   # from the number of the processor: for Apple the board stays one device after a clean installation
    local serial; serial=$(cat /sys/devices/soc0/serial_number 2>/dev/null || true)
    if [[ $serial =~ ^[1-9][0-9]*$ ]]; then printf 'Dragon Q8B chip-id %s' "$serial" | sha256sum | cut -c1-16 > "$WORK/chip-id"
    else echo "This Linux does not show the number of the processor: for Apple this will be a new device."; fi
  fi
  "$ROOT/tools/build.sh" sources
}

in_rootfs() {   # a command of the toolchain root file system, with this Linux's devices
  unshare --mount bash -euc 'R=$1 W=$2; shift 2; mount --make-rprivate /; mkdir -p "$R/work"; mount --bind "$W" "$R/work"
    mount -t proc proc "$R/proc"; mount --rbind /sys "$R/sys"; mount --rbind /dev "$R/dev"; cat /etc/resolv.conf > "$R/etc/resolv.conf"
    exec chroot "$R" /usr/bin/env PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin HOME=/root LC_ALL=C.UTF-8 "$@"' _ "$ROOTFS" "$WORK" "$@"
}

build() {
  bold "Downloading macOS and building the kernel (both at once)"
  local log=$MNT/disk/build.log system status=0 kernel
  cp "$ROOT"/installer/*.py "$WORK/"
  in_rootfs python3 /work/system.py "/work/UniXNU/profiles/os/$PROFILE/profile.toml" /work/ipsw \
    "OS=$(part 3)" "SystemOS=$(part 4)" "App=$(part 5)" & system=$!
  "$ROOT/tools/build.sh" kernel efi > "$log" 2>&1 & kernel=$!
  trap 'kill $system $kernel 2>/dev/null; true' INT TERM
  wait $kernel || status=$?
  [ $status = 0 ] && echo "Kernel and boot loader: built" || { kill $system 2>/dev/null || true; tail -30 "$log"; die "the build failed, see $log"; }
  wait $system || die "macOS was not downloaded; run the installer again, it continues"
  trap - INT TERM

  bold "Assembling the boot files"
  mkdir -p "$MNT/system"; mount -t apfs -o ro "$(part 3)" "$MNT/system"
  SYSTEM=$MNT/system "$ROOT/tools/build.sh" payload >> "$log" 2>&1 || { tail -30 "$log"; die "see $log"; }
  cp "$WORK/chip-id" "$MNT/disk/chip-id"; echo "$GPU" > "$MNT/disk/gpu"
}

write_boot() {
  bold "Writing the boot partition"
  if [ "$MODE" = clean ]; then
    in_rootfs mkfs.vfat -F 32 -n DRAKENFRUIT "$(part 1)" > /dev/null
    blkdiscard -fz "$(part 2)"   # zeroes; the image is almost nothing else
    zstd -dc --long=27 "$ROOT/installer/isc.img.zst" | dd of="$(part 2)" bs=1M iflag=fullblock conv=sparse,fsync status=none
  fi
  mkdir -p "$MNT/esp"; mount "$(part 1)" "$MNT/esp"
  # New files first, then the switch: an interrupted update must leave something that starts.
  rm -rf "$MNT/esp/EFI.new"; cp -r "$WORK/esp/EFI" "$MNT/esp/EFI.new"; sync
  rm -rf "$MNT/esp/EFI"; mv "$MNT/esp/EFI.new" "$MNT/esp/EFI"; sync; umount "$MNT/esp"
  local entry
  for entry in $(in_rootfs efibootmgr | sed -n 's/^Boot\([0-9A-F]\{4\}\)\*\{0,1\} macOS (Drakenfruit).*/\1/p'); do in_rootfs efibootmgr -q -b "$entry" -B; done
  in_rootfs efibootmgr -q -c -d "$DISK" -p 1 -L 'macOS (Drakenfruit)' -l '\EFI\BOOT\BOOTAA64.EFI' ||
    echo "Could not add a boot entry. Choose the NVMe drive in the boot menu (F12)."
}

write_data() {
  [ "$MODE" = clean ] || return 0
  bold "Creating the Data volume"
  blkdiscard -f "$(part 6)" 2>/dev/null || wipefs -qa "$(part 6)"
  in_rootfs mkapfs -L Data -u $DATA_UUID "$(part 6)"
  mkdir -p "$MNT/data"; mount -t apfs -o readwrite "$(part 6)" "$MNT/data"
  # The volumes are mounted outside, so the copy runs in a root file system that sees them.
  mkdir -p "$ROOTFS/mnt/system" "$ROOTFS/mnt/data"
  mount --bind "$MNT/system" "$ROOTFS/mnt/system"; mount --bind "$MNT/data" "$ROOTFS/mnt/data"
  in_rootfs python3 /work/mkdata.py /mnt/system /mnt/data /work/pairs
  umount "$ROOTFS/mnt/data" "$ROOTFS/mnt/system"; umount "$MNT/data"
  in_rootfs python3 /work/mkdata.py --flags "$(part 3)" "$(part 6)" /work/pairs
  in_rootfs apfsck "$(part 6)" || die "the new Data volume has errors"
}

cleanup() { set +e; sync; for m in "$ROOTFS/mnt/data" "$ROOTFS/mnt/system" "$MNT/data" "$MNT/system" "$MNT/esp" "$MNT/disk"; do mountpoint -q "$m" && umount "$m"; done; } 2>/dev/null

main() {
  echo "Drakenfruit: macOS on the Radxa Dragon Q8B"
  ROOT=$(cd "$(dirname "${BASH_SOURCE[0]:-/}")" 2>/dev/null && pwd || true)
  [ "$(id -u)" = 0 ] || die "run as root (sudo)"
  systemctl daemon-reload 2>/dev/null || true   # Armbian changes fstab on its first start, and every mount reminds of that
  command -v curl >/dev/null || packages curl || die "curl is missing, install it"
  if [ ! -f "$ROOT/tools/common.sh" ]; then   # started without a copy of the repository
    ROOT=$(mktemp -d -p /var/tmp); curl -fsSL "https://codeload.github.com/wf1nder/drakenfruit/tar.gz/${REF:-refs/heads/main}" | tar xz --strip-components=1 -C "$ROOT"
  fi
  . "$ROOT/tools/common.sh"; ROOTFS=
  cat <<'EOF'

Before you continue:
 - Apple's license allows macOS only on Apple computers. Whether you may run it here is your decision and responsibility.
 - macOS and Apple's corecrypto come from their own servers under Apple's terms; Drakenfruit does not contain or distribute them.
 - The project is experimental and comes without any warranty. Do not keep the only copy of anything on this drive.
EOF
  confirm "Continue?" || exit 1
  trap cleanup EXIT
  local start=$SECONDS
  check_board; check_firmware; check_apfs; choose
  start=$SECONDS
  [ "$MODE" = update ] || [ -n "$UNFINISHED" ] || partition
  prepare; build; write_boot; write_data
  echo "$RELEASE $PROFILE" > "$MNT/disk/release"; cleanup; trap - EXIT
  bold "Done in $(((SECONDS - start) / 60)) minutes."
  echo "Restart the board, and only then remove the USB stick or microSD card: this Linux still runs from it."
  echo "The first start of macOS takes a little longer."
  echo "System updates are blocked in macOS: update by running this installer again."
  if [ -z "${YES:-}" ] && confirm "Restart now?"; then systemctl reboot -i 2>/dev/null || reboot; fi
}
main "$@"
