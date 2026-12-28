# Roadmap

- Idle power: 10 W against 8 W in Linux. What is left is [known](hardware.md#gpu-frequency-and-power): the GPU, core sleep and Wi-Fi.
- Deeper sleep: it takes 9 W now, because the GPU, the display and most clocks stay on. Waking up by the network.
- Fairer and fuller benchmarks, above all against Linux on the same board.
- Apple Account for the whole system, not only in the App Store.
- Location and the automatic time zone.
- 3.5 mm jack detection and the headset microphone.
- A test on the 8 GB board. The installer already computes the memory layout for 8 and 32 GB; there is no 32 GB board to try, so reports
  are welcome.
- Other macOS versions: each needs its own UniXNU profile and matching offsets in the Bluetooth patch and `text_fixups`.
