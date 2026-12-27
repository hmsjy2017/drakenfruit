# Roadmap

- Idle power: 13-16 W against 8-9 W in Linux. Turning the GPU off between frames has not been tried yet.
- Sleep: every driver has to learn to suspend and resume.
- Graphics: speed, responsiveness and completeness. Known gaps: the satellite view in Maps and, except for triangles, drawing queued by
  the GPU itself.
- Fairer and fuller benchmarks, above all against Linux on the same board.
- Apple Account for the whole system, not only in the App Store.
- Location and the automatic time zone.
- Changing the HDMI mode without a restart.
- 3.5 mm jack detection and the headset microphone.
- A test on the 8 GB board. The installer already computes the memory layout for 8 and 32 GB; there is no 32 GB board to try, so reports
  are welcome.
- Other macOS versions: each needs its own UniXNU profile and matching offsets in the Bluetooth patch and `text_fixups`.
