<p align="center"><img src="docs/img/logo.svg" width="180" alt="Drakenfruit logo: a halved dragon fruit with a dragon's eye"></p>
<h1 align="center">Drakenfruit</h1>
<p align="center">macOS 27 on the <a href="https://radxa.com/products/dragon/q8b/">Radxa Dragon Q8B</a>. Native: no virtual machine, no hypervisor.</p>

## Install

Start Linux on the board from a USB stick or a microSD card (preferably [Armbian](https://armbian.com/boards/radxa-dragon-q8b)) and run:

    sudo bash -c "$(wget -qO- https://raw.githubusercontent.com/wf1nder/drakenfruit/main/install.sh)"

You need an NVMe drive of 128 GB or more (**it will be erased**) and Internet access. It takes 6 minutes plus the download of 15 GB: for
license reasons the kernel is compiled on your board. [Details and requirements](docs/install.md)

> [!WARNING]
> - Apple's license allows macOS only on Apple computers. Running it here is your own responsibility.
> - This is a beta of macOS 27.3 (26C5035r), not the final 27.3 (26C62): UniXNU supports only this build so far. Do not keep your only copy of anything on it.
> - Never update from System Settings. Updates are blocked; run the installer again instead.
> - Do not sign in with your main Apple Account, [it may get blocked](docs/install.md#apple-account).

## Status

| | Works | Does not work |
|---|---|---|
| **System** | macOS 27.3, SIP, shutdown, restart, starts in under a minute | sleep, updates in System Settings |
| **CPU, memory** | 8 cores, fast ones first; 15 of 16 GiB | |
| **GPU** | Metal, OpenGL 4.1, WebGL, 60 fps | drawing queued by the GPU itself, except triangles |
| **Displays** | native resolution (tried 1080p and 1440p on HDMI, 4K on USB-C), one USB-C monitor on either port, hot plug | changing the HDMI mode without a restart, two USB-C monitors |
| **Sound** | HDMI, USB-C monitors, 3.5 mm, Bluetooth | 3.5 mm microphone and jack detection |
| **Ports** | NVMe, USB, both Ethernet ports | |
| **Wireless**, with an MT7922 module | Wi-Fi, Bluetooth, AirDrop both ways | fast AirDrop (0.2 MB/s now) |
| **Security** | software key store instead of the Secure Enclave | FileVault, Apple Pay and everything that needs real hardware keys |

Not tested: FaceTime, iMessage, protected video, QuickTime recording, boards with 8 or 32 GB. What comes next: [roadmap](docs/roadmap.md).

## Performance

CPU and memory are on a par with Linux on the same board. Small disk blocks are much slower, and idle power is higher.

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/img/compute-dark.svg"><img src="docs/img/compute-light.svg" alt="CPU and memory tests: macOS and Linux are within 8 percent of each other"></picture>

Disk, power, graphics and methods: [benchmarks](docs/benchmarks.md).

## More

- [How the port works](docs/hardware.md)
- [Building it yourself](docs/building.md), on Linux only
- [AGENTS.md](AGENTS.md) for coding agents
- [Credits](docs/credits.md)

The whole project is pure vibe code: not one line was written by hand.

[BSD-2-Clause-Patent](LICENSE); files derived from Linux are [GPL-2.0-only](LICENSES/GPL-2.0-only.txt). Do not redistribute a built kernel or
disk image. Not affiliated with Apple, Qualcomm, Radxa or MediaTek.
