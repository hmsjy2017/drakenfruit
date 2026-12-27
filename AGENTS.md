# Notes for coding agents

Drakenfruit is a UniXNU device port: macOS 27.3 on the Radxa Dragon Q8B (SC8280XP). Read `docs/hardware.md` before touching a driver and
`docs/building.md` before building. Everything here is in English.

- Build with `make` (docker). Never commit `work/`, `dist/` or anything taken from Apple: kernel caches, trust caches, `bluetoothd`,
  the boot logo, volumes, corecrypto. Never publish a built kernel.
- `device/` is copied to `work/device` for each build; edit the original.
- XNU changes are patches in `device/patches/xnu`, applied in the order of `series`. UniXNU's own files are changed only through `patches/`. The key store is patched by `device/patches/keystore`.
- Code taken from Linux makes a file GPL-2.0-only; mark it in the first line. Everything else is BSD-2-Clause-Patent.
- Register values come from Linux on this very board. Do not guess them: a read of an unclocked block is an SError and kills the system.
- An unaligned access to device memory, `dc zva` on uncached memory and stale cache lines are the usual causes of odd crashes and stripes.
- There is no emulator for this board. A change is tested only when it ran on hardware: say plainly what was not tested.
- The disk test of the installer erases the drive. Ask first.
- Benchmarks: `docs/benchmarks.md` holds the numbers, `tools/charts.py` draws them. Change both, and keep results that look bad.
- Style: small changes, no new files without need, comments explain why, not what.
