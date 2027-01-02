# Installation in detail

## Requirements

- **Radxa Dragon Q8B with 8, 16 or 32 GB of memory**; of 8 GB macOS sees 7. 32 GB was tried on one board, upgraded from 8 GB: macOS
  sees 31 GiB, and a memory test of 24 GiB, sleep and Wi-Fi passed. Nobody has tried a board sold with 32 GB. v0.6.1 and older use only 11.75 GiB of it. The 4 GB
  version cannot work: the kernel lives in the memory above the address of 4 GiB, and that board has only 2 GiB there. The installer checks it.
- **NVMe drive, 128 GB or larger**, in either M.2 M-key slot. It is erased. About 70 GB go to the system volumes and to a build directory
  that updates need; macOS gets the rest, at most 1 TiB.
- **Linux on a USB stick or a microSD card.** Preferred: [Armbian](https://armbian.com/boards/radxa-dragon-q8b) for this board, tested with
  26.11. Radxa OS works too. The regular Ubuntu 26.04.1 Desktop arm64 also works, but needs [changes in the BIOS](#regular-ubuntu). Other
  arm64 distributions need either the `apfs` module or headers of the running kernel, so that the installer can build the module. 1 GB of
  free space is enough.
- **BIOS**: with Armbian and Radxa OS keep every workaround in Radxa Platform Configuration > Third-party OS Compatibility Settings disabled.
  With the ones that the regular Ubuntu needs, Armbian had no Ethernet.
- **Internet**: 14 GB from Apple and about 1 GB from GitHub. Use a cable: the 7.3.6 kernel of Armbian has no driver for the MT7922.
- **Power supply with a reserve.** Peaks reach 52 W; a 90 W one was used here.
- **Optional: MediaTek MT7922** (also sold as AMD RZ616) in the M.2 E-key slot, with antennas. The Qualcomm NFA765 has [experimental Wi-Fi](hardware.md#nfa765-experimental-station-support) only.

### Regular Ubuntu

- If it hangs at start, press F2 and open Radxa Platform Configuration > Third-party OS Compatibility Settings. It started here with the
  workarounds for *missing simple-bridge driver*, *missing pwrseq-pcie-m2 driver* and *broken PCIe port node parsing* enabled. Which of them
  matter was not checked one by one. macOS works with them too.
- With these workarounds Linux does not see the two Ethernet ports of the board. Use Wi-Fi or a USB network adapter; in macOS both ports work.
- Enable *Support efivars by patching compatible value* in the same menu, or the installer cannot add its boot entry. Without the entry press
  F12 and choose the NVMe drive.

## What the installer does

1. Checks the board, memory, network, Secure Boot, boot order and APFS support. Nothing is changed before you confirm.
2. Asks for the macOS version (27.3.1, or the beta of 27.3), the drive if there are several, whether to update or to install from scratch, and for the
   [graphics driver](hardware.md#metal): the native one or Metal through Vulkan.
3. Downloads the system volumes from Apple straight to their partitions and compiles the kernel at the same time.
4. Creates an empty Data volume and a boot entry. The first start opens Apple's setup assistant.

An interrupted installation continues when you run the installer again. For unattended use see the variables at the top of `install.sh`.

## Why it compiles on the board

It is a matter of licenses. A finished kernel contains Apple's kernel extensions and corecrypto, a disk image would contain macOS itself, and
neither may be redistributed. So every board compiles its own kernel and boot loader and assembles the system in place, without an
intermediate image. This takes longer than copying an image: about 4 minutes on all eight cores, in parallel with the download. A whole
installation took 6 minutes on a fast connection.

## Updates

Do not update from System Settings: that would replace the system volumes with ones this kernel does not match, and macOS would not start.
The kernel therefore refuses to run `softwareupdated`. Setup Assistant still asks about automatic updates; the answer changes nothing.

`xcode-select --install` needs the same daemon: its window closes right after the license. To install the Command Line Tools (`git`, `clang`,
`swiftc`, `python3`), run this in Terminal instead. It downloads the same packages from Apple:

```
sudo install-command-line-tools
```

To update, run the installer again and choose *Update*. Users, files, programs and settings stay, and so does the graphics driver: a system
from before v0.2.0 stays on Metal through Vulkan until you choose *Native Metal*. The same way leads back.

After an update to a newer macOS, Setup Assistant shows a few pages again. Going back to an older macOS needs a clean installation: Apple
does not support old systems with newer data.

## Apple Account

Signing in works both in the App Store and in System Settings, with a wireless module or without one. A new account got
`ICLOUD_UNSUPPORTED_DEVICE` until it was signed in on an iPhone and the old Macs (earlier installations) were removed from its device list.
Both were done at once, so which of them helped is not known.

The board stays the same device in the account when the wireless module is added. Its identifiers come from the number of the processor, and
every clean installation got the same ones. A system installed with v0.1.9 or earlier has a random identifier and keeps it: after a clean
installation the board appears in the account once more, and the old entry can be removed.

Erasing the drive without signing out first is fine: Setup Assistant did not ask for the previous account. That was without Find My. After the
update to 27.3.1 Setup Assistant offered to turn it on together with Activation Lock; what the lock does to this board was not tested, so
better leave Find My off.

iCloud Drive and Notes sync both ways. iCloud Keychain does not work. iMessage and FaceTime were not tested.

The system calls itself a Mac mini. Its serial number is derived from the number of the board's processor and does not belong to a real
Mac. The board cannot produce Secure Enclave signatures, and Apple can see that. Signing in may get the account blocked, so do not use your
main one. Creating a new account from the board was refused.

## If something goes wrong

- **Setup Assistant hangs on the Apple Account page**, with both buttons gray after a failed sign-in. Choose Restart in the Apple menu, then
  skip the sign-in.
- **Another system starts.** Press F12 and choose the NVMe drive, or F2 > Radxa Platform Configuration > Boot Device Order > Prioritize UEFI
  Boot Order = Enabled.
- **The clock shows Pacific time.** With Location Services on, macOS sets the time zone from the Wi-Fi networks around, so this needs the
  wireless module. Without it set the zone in System Settings > General > Date & Time or with
  `sudo systemsetup -settimezone Europe/Amsterdam`.
- **A keyboard, a mouse or another USB 2 device does not work in a USB-C port**, or works only sometimes. Use the USB-A ports. This is not
  macOS: an Apple keyboard fails with transfer errors in Armbian on both boards tried (8 and 16 GB) and even in the UEFI of the 16 GB one, while
  the same keyboard works in USB-A, and its cable in a Mac. USB 3 drives and monitors work in USB-C.
- **macOS does not start.** Start Linux from the stick and run the installer again; *Update* keeps your files.
- **The APFS module does not build.** The kernel of this Linux is too new or has no headers. Take another distribution.
- **Something else does not work**, in macOS or already in the installer. Update the BIOS as
  [Radxa describes](https://docs.radxa.com/en/dragon/q8b/low-level-dev/spi-fw), then check its settings again. The 16 GB board was tested with
  the BIOS of 15 October 2026 (6.0.261015); Linux shows yours with `cat /sys/class/dmi/id/bios_version`.
