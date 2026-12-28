# Benchmarks

The same 16 GB Dragon Q8B, 28 December 2026: macOS 27.3 (26C5035r) with this port against Radxa OS based on Ubuntu 26.04 (kernel 7.0.11, Mesa 26.2.7).
CPU, memory and disk numbers were taken a day earlier, before the CPU got
a frequency governor; the CPU and memory tests were repeated with it and gave the same within 4 %. The GPU runs at 547-690 MHz in macOS
([why](hardware.md#gpu-frequency-and-power)) and at 690 MHz in Linux. Higher is better.

<picture><source media="(prefers-color-scheme: dark)" srcset="img/compute-dark.svg"><img src="img/compute-light.svg" alt="CPU and memory, macOS against Linux; the numbers are in the table below"></picture>

| Test | macOS | Linux |
|---|---|---|
| 7-Zip 26.00, 1 thread, MIPS | 6 431 | 6 386 |
| 7-Zip 26.00, 8 threads, MIPS | 46 210 | 48 174 |
| CoreMark, 1 thread | 28 355 | 28 447 |
| CoreMark, 8 threads | 196 415 | 182 815 |
| STREAM Copy, 1 process, GB/s | 36.8 | 35.2 |
| STREAM Triad, 1 process, GB/s | 35.8 | 34.7 |
| Speedometer 3.1 (Safari) | 14.4 | not run |
| MotionMark 1.3.1 (Safari, full screen, 2560x1440, 60 fps) | 1 344 | not run |
| GravityMark 1.89 (1920x1080, 200 000 asteroids; Metal and Vulkan) | 1 668 (10.0 fps) | 2 294 (13.7 fps) |

Disk: fio, a 4 GiB file, direct I/O, Netac NV3000 2 TB drive. Small blocks were measured through the file system (APFS and ext4) with
`pread` and `pwrite`; sequential access in Linux was measured without a file system.

<picture><source media="(prefers-color-scheme: dark)" srcset="img/disk-dark.svg"><img src="img/disk-light.svg" alt="NVMe drive, macOS against Linux; the numbers are in the table below"></picture>

| Test | macOS | Linux |
|---|---|---|
| Sequential read, 1 MiB blocks, queue 8, MB/s | 3 060 | 3 156 |
| Sequential write, 1 MiB blocks, queue 8, MB/s | 2 043 | 2 177 |
| Random read, 4 KiB, 1 thread, IOPS | 8 390 | 17 029 |
| Random read, 4 KiB, 8 threads, IOPS | 45 781 | 82 770 |
| Random write, 4 KiB, 1 thread, IOPS | 4 227 | 59 407 |
| Random write, 4 KiB, 8 threads, IOPS | 20 776 | 228 482 |

- macOS works in 16 KiB pages: it reads 16 KiB to get 4, and before writing 4 KiB it reads the whole page first. Hence the gap on small blocks.
- After tens of gigabytes of writes the drive itself slows down, to 2.3 GB/s for reads and 1.4 GB/s for writes. The table shows the values before that.
- The browser tests were not run in Linux: another browser would make it a comparison of browsers, not of the board.

## Power from the wall

<picture><source media="(prefers-color-scheme: dark)" srcset="img/power-dark.svg"><img src="img/power-light.svg" alt="Power, macOS against Linux; the numbers are in the table below"></picture>

| Mode | macOS | Linux |
|---|---|---|
| Idle desktop | 12 W | 8-9 W |
| Full CPU and GPU load | up to 44 W (GPU at 547-690 MHz) | 43-45 W (GPU at 690 MHz, 8 cores) |
| Asleep | 10 W | not measured |
| Shut down from the menu | 0 W | not measured |
