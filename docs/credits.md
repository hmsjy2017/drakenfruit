# Credits

Drakenfruit is a board port. Most of what it stands on was made by others:

- [UniXNU](https://github.com/UniXNU/UniXNU): the boot loader, the build system, the XNU changes and the drivers this port started from, with
  [AdrenoMetal](https://github.com/UniXNU/AdrenoMetal), [NativeMetal](https://github.com/UniXNU/NativeMetal), [Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) and
  [QcaBluetooth](https://github.com/UniXNU/QcaBluetooth). The nearest relative is the port `UniXNU-yoga-slim7x` by ccmd16.
- Apple: [XNU](https://github.com/apple-oss-distributions/xnu) and its open source companions.
- [Linux](https://kernel.org): mac80211, mt76, the Qualcomm drivers that show how this hardware works, and linux-firmware.
- [Mesa](https://mesa3d.org) (the Adreno shader compiler and Turnip), metal2vulkan, [LLVM](https://llvm.org), [Project Mu](https://github.com/microsoft/mu_basecore) and EDK II.
- [linux-apfs-rw and apfsprogs](https://github.com/linux-apfs): APFS in Linux. Without them the installer would need a Mac.
- [ipsw](https://github.com/blacktop/ipsw) by blacktop, `wpa_supplicant` by Jouni Malinen.
- [Radxa](https://radxa.com): the board, its documentation and firmware.

The code, scripts, texts and logo of Drakenfruit itself were written by Claude. A human owned the board, plugged in cables, looked at the
screen and asked for things.

macOS, Metal, AirDrop, Safari and Mac are trademarks of Apple Inc.
