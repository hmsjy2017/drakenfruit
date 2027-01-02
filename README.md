<p align="center"><img src="docs/img/logo.svg" width="180" alt="Drakenfruit logo: a halved dragon fruit with a dragon's eye"></p>
<h1 align="center">Drakenfruit</h1>
<p align="center">macOS 27 on the <a href="https://radxa.com/products/dragon/q8b/">Radxa Dragon Q8B</a>. Native: no virtual machine, no hypervisor.<br>
Built on <a href="https://github.com/UniXNU/UniXNU">UniXNU</a>, which brings macOS to ARM64 devices that are not made by Apple.</p>

<p align="center"><a href="docs/img/demo.mp4?raw=true"><img src="docs/img/demo.webp" width="800" alt="The board starts, macOS shows the desktop, Safari opens Wikipedia and its window is dragged around"></a><br>
<sub>From the Radxa logo to Safari in one take, captured from HDMI. Click to download it in 1080p60.</sub></p>

| <a href="docs/img/about.jpg"><img src="docs/img/about.jpg" alt="About window and Terminal: macOS 27.3 on Snapdragon 8cx Gen 3, SIP enabled"></a> | <a href="docs/img/webgl.jpg"><img src="docs/img/webgl.jpg" alt="WebGL aquarium in Safari at 60 fps"></a> | <a href="docs/img/maps.jpg"><img src="docs/img/maps.jpg" alt="Maps and Control Center with Wi-Fi, Bluetooth and AirDrop"></a> |
|:---:|:---:|:---:|
| 8 cores, 15 GiB, SIP enabled | WebGL in Safari, 60 fps | Maps; Wi-Fi, Bluetooth, AirDrop |

> [!IMPORTANT]
> **New in v0.3.0: the final macOS 27.3.1.** Until now only the beta of 27.3 worked. To move from it, run the installer and choose *Update*.
>
> **Since v0.2.0: a native Metal driver for the Adreno 690.** Metal used to be translated to Vulkan. Now shaders are compiled straight to the
> GPU's own code and its commands are written directly. It is more complete and faster: by 21 % in GravityMark, where it
> reaches 89 % of Linux on the same board, and 3.5 times in MotionMark in Firefox ([benchmarks](docs/benchmarks.md#browsers-and-graphics)).
> New installations get it. To switch an older one, run the installer, choose *Update* and then *Native Metal*.

## Install

Start Linux on the board from a USB stick or a microSD card (preferably [Armbian](https://armbian.com/boards/radxa-dragon-q8b)) and run:

    sudo bash -c "$(wget -qO- https://raw.githubusercontent.com/wf1nder/drakenfruit/main/install.sh)"

You need an NVMe drive of 128 GB or more (**it will be erased**) and Internet access. It took 6 minutes on a fast
connection, with 15 GB to download. For license reasons the kernel is compiled on your board. [Details and requirements](docs/install.md)

> [!WARNING]
> - Apple's license allows macOS only on Apple computers. Running it here is your own responsibility.
> - This is an experiment, not a product. Do not keep your only copy of anything on it.
> - Never update from System Settings. Updates are blocked; run the installer again instead.
> - Do not sign in with your main Apple Account, [it may get blocked](docs/install.md#apple-account).

> [!TIP]
> **Homebrew, `git` or a compiler?** They need Apple's Command Line Tools, and `xcode-select --install` does not work here. Run this in
> Terminal instead ([why](docs/install.md#updates)):
>
>     sudo install-command-line-tools

> [!TIP]
> **Want Wi-Fi, Bluetooth and AirDrop?** The board comes without a wireless module. Put a **MediaTek MT7922** (also sold as **AMD RZ616**)
> with antennas into its M.2 E-key slot: this port has drivers for it. The **Qualcomm NFA765** (subsystem `105b:e0ce` only) has experimental Wi-Fi, without
> Bluetooth and AirDrop. No other module was tested.

## Status

**Works**

- **System**: macOS 27.3.1 (26C91), or the beta of 27.3 (26C5035r) if you choose it; SIP; shutdown and restart; about 20 seconds from the Radxa logo to the desktop
- **CPU and memory**: all 8 cores, the fast ones first; 15 of 16 GiB
- **Graphics**: [native Metal driver](docs/hardware.md#metal), OpenGL 4.1, WebGL, WebGPU, desktop at 60 fps, screen recording
- **Video**: [hardware decoding](docs/hardware.md#video) of H.264, HEVC and VP9 and encoding of H.264 and HEVC up to 4K at 60 fps, in Safari and everything else that uses VideoToolbox
- **Displays**: HDMI (tried 1080p and 1440p) and one USB-C monitor on either port (tried 4K), both with hot plug; 4K at 120 Hz is there, but [not tried on a real monitor](docs/hardware.md#display); they sleep when macOS turns the display off
- **Sound**: HDMI, USB-C monitors, 3.5 mm headphones and headsets with a microphone and buttons, Bluetooth
- **Ports**: NVMe, microSD, USB, both Ethernet ports
- **Wireless**, with the module above: Wi-Fi, Bluetooth, AirDrop both ways, location and the automatic time zone
- **Apple Account** in the App Store and in System Settings, with iCloud Drive and Notes ([details](docs/install.md#apple-account))
- **Sleep** from the Apple menu, by the power button and after idle time; a USB keyboard, a mouse or the power button wakes the board. Asleep it takes 6.7 W and the fan stops
- **Keychain**, on a software key store instead of the Secure Enclave

**Costs more power than Linux** when idle: 10 W against 8 W. Under full load both take up to 45 W ([measurements](docs/benchmarks.md))

**Does not work**

- Waking up from sleep by the network or Bluetooth: `sudo pmset -a sleep 0` keeps a board you use remotely awake
- Updates from System Settings: they are blocked, run the installer again instead
- iCloud Keychain; iMessage and FaceTime were not tested
- FileVault, Apple Pay and everything else that needs real hardware keys
- Protected (FairPlay) video

> [!NOTE]
> **Metal here is one huge hack.** Apple has no driver for the Adreno GPU, so this port brings its own. Most of Metal is there: the desktop,
> Safari with WebGL and WebGPU, OpenGL and most apps work. Ray tracing, mesh shaders and Metal 4 are not, so some apps and games draw wrong or
> do not start. [How it works](docs/hardware.md#metal)

**Which boards**: 8 and 16 GB work. 32 GB worked on one board that was upgraded from 8 GB. **4 GB will not work**: that is too little
for this kernel, the installer stops with an error ([why](docs/install.md#requirements)).

## Performance

CPU, memory and network speed are on a par with Linux on the same board. 4 KiB disk writes are much slower. 3D graphics is about 11 % slower
in GravityMark, with the native Metal driver.

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/img/compute-dark.svg"><img src="docs/img/compute-light.svg" alt="CPU and memory tests: macOS is on a par with Linux, up to 11 percent faster in memory copying"></picture>

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/img/graphics-dark.svg"><img src="docs/img/graphics-light.svg" alt="Graphics tests: the native Metal driver is faster than Metal through Vulkan and close to Linux in GravityMark"></picture>

Disk, network, power, details and methods: [benchmarks](docs/benchmarks.md).

## More

- [How the port works](docs/hardware.md)
- [Building it yourself](docs/building.md), on Linux only
- [AGENTS.md](AGENTS.md) for coding agents
- [Credits](docs/credits.md)

The whole project is pure vibe code: not one line was written by hand.

[BSD-2-Clause-Patent](LICENSE); files derived from Linux are [GPL-2.0-only](LICENSES/GPL-2.0-only.txt). Do not redistribute a built kernel or
disk image. Not affiliated with Apple, Qualcomm, Radxa or MediaTek.
