# Building

The installer builds everything on the board, so you need this page only to change something.

## On Linux

Any Linux with docker, x86_64 or arm64, is enough. It takes about 20 GB of disk; compiling took 4 minutes on the board itself and 2.5 minutes with 12 threads of an x86_64 server. Building the toolchain
from source takes another 25 and 10 minutes.

    git clone https://github.com/wf1nder/drakenfruit && cd drakenfruit
    make

This builds for the first version in `versions.txt`; `PROFILE=macos-27.3-26C5035r make` takes another one.

The result is `work/esp`, the contents of the EFI partition. `tools/build.sh` has these steps, which you can also run one by one
(`make kernel`):

| Step | What it does |
|---|---|
| `toolchain` | Takes the finished toolchain (clang with XNU changes, ld64, mig) from the release. `TOOLCHAIN_FROM_SOURCE=1` builds it from `docker/Dockerfile` |
| `sources` | Takes one archive with all pinned sources from the release. `UPSTREAM=1` clones each from its own site |
| `kernel` | XNU with patches, IOKit families and the drivers, linked into one kernel cache. Apple's extensions come from the kernel cache of the IPSW |
| `efi` | UniXNU.efi and DarwinBoot.efi |
| `payload` | Trust caches, device tree, firmware, programs for macOS, boot logo. `GPU=vulkan` takes Metal through Vulkan instead of the native driver |

`payload` needs two things from elsewhere: `userland.tar.zst`, which comes from the release, and two files of the same macOS version that
are patched on the spot, `bluetoothd` and `PlistFile` ([why](hardware.md)). Give the root of a macOS system volume in `SYSTEM`; the installer
takes the volume it has just written. Without it there is no Bluetooth, and Setup Assistant cannot create a user.

`work/chip-id` holds the identifier of the machine: Hardware UUID, UDID and the Ethernet addresses come from it. The installer makes it from
the number of the processor, a build elsewhere makes a random one. Keep it between builds, or Apple sees another device.

To put a new kernel on a board that is running Linux:

    make deploy HOST=root@board DISK=/dev/nvme0n1

## On a Mac

Programs that run inside macOS (the two Metal plug-ins, the CoreAudio plug-in, Wi-Fi and Bluetooth daemons) need Apple's SDK. The release has
them. To change them run `make userland` on an Apple silicon Mac; the comment in `tools/build-userland.sh` lists what it needs, and the
GitHub workflow *userland* does the same on GitHub's machines. Copy the result to `work/userland`.

`tools/make-isc.py` made `installer/isc.img.zst`, a container with three empty volumes that `launchd` insists on.

## Where files come from

| What | From | Our copy |
|---|---|---|
| macOS volumes, kernel cache, trust caches, boot logo | Apple's update server | none, may not be redistributed |
| corecrypto | a public mirror of Apple's source | none, Apple's license forbids it |
| ADSP firmware (sound, USB-C) | Radxa's GitHub | none, its license is unclear |
| XNU, drivers, EDK II, Linux and other sources, linux-firmware | their repositories, by commit | `sources.tar.zst` in the release |
| Toolchain | built from source | `toolchain-*.tar.zst` in the release |
| APFS driver for Linux | github.com/linux-apfs | `linux-apfs-rw.tar.gz` in the release |

The release copy is tried first because it is one verified file instead of some thirty repositories; everything in it can also be taken
from its origin with `UPSTREAM=1`. `tools/release.sh DIRECTORY` makes fresh copies of all of it and records their SHA-256 in
`release.sha256`.

## Layout

| Path | Contents |
|---|---|
| `install.sh`, `installer/` | the installer and its helpers |
| `device/` | the UniXNU board description: `board.toml`, device tree, drivers (`package/`), patches, Wi-Fi |
| `device/vendor/sheng/` | files taken from the UniXNU port for another Qualcomm device |
| `patches/` | changes to UniXNU itself, metal2vulkan, Turnip, AdrenoMetal and NativeMetal; `patches/<build>/` only for that build of macOS |
| `audio/`, `bluetooth/`, `wifi/` | parts that run inside macOS |
| `docker/`, `tools/` | toolchain and scripts |

## Debugging

- The serial console is on the 40-pin header (UART `0x884000`, 115200 8N1). The kernel log and panics go there.
- Kernel arguments are in `device/board.toml`, or in `\EFI\UniXNU\unixnu.toml` on the EFI partition without rebuilding.
- A board that does not start any more: boot Linux from a stick, everything on the drive is reachable from there.
