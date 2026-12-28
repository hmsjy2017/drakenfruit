# Roadmap

- Idle power: 12 W against 8-9 W in Linux, the reason is not known.
- Deeper sleep: it takes 10 W now, because the GPU, the display and most clocks stay on. Waking up by the network.
- Graphics: speed (GravityMark gives 73 % of Linux) and [what is missing](hardware.md#metal) in Metal.
- Fairer and fuller benchmarks, above all against Linux on the same board.
- Apple Account for the whole system, not only in the App Store.
- Location and the automatic time zone.
- Changing the HDMI mode without a restart.
- 3.5 mm jack detection and the headset microphone.
- A test on the 8 GB board. The installer already computes the memory layout for 8 and 32 GB; there is no 32 GB board to try, so reports
  are welcome.
- Other macOS versions: each needs its own UniXNU profile and matching offsets in the Bluetooth patch and `text_fixups`.
