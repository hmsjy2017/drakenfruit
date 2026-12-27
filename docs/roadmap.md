# Roadmap

Profile: `macos-27.3-26C5035r`, arm64e, 16 KiB CPU pages. The board starts through its stock UEFI, the firmware is not changed.
The closest relative is the UniXNU port `ccmd16/UniXNU-yoga-slim7x`.

Done: XNU with emulation of missing instructions, NVMe, 8 cores, all memory, Metal and OpenGL on Adreno 690, HDMI, DisplayPort on both
USB-C ports with hot plug, audio on all outputs, USB, both Ethernet ports, Wi-Fi, Bluetooth, AirDrop, shutdown and restart, installer.

Not done, roughly in order of usefulness:

1. Idle power: 13-16 W against 8-9 W in Linux. CPU core sleep and a lower memory speed vote changed nothing; turning the GPU off between
   frames has not been tried.
2. Sleep. It needs suspend and resume in every driver (`sleep-disabled = 1` in `device/board.toml` turns the menu item into a no-op).
3. AirDrop speed: about 0.2 MB/s, because AWDL frames are sent at basic rates without HT MCS.
4. Changing the HDMI resolution on the fly: UEFI picks the native mode of the monitor at start and it stays until the restart.
5. 3.5 mm jack detection and the headset microphone.
6. Other macOS versions: each needs its own UniXNU profile and matching offsets in the Bluetooth patch and `text_fixups`.
7. Boards with 8 and 32 GB of memory: the installer computes the memory window, but nobody has tried it.
