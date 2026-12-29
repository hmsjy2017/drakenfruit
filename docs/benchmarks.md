# Benchmarks

The same 16 GB Dragon Q8B, 28 December 2026: macOS 27.3 (26C5035r) with this port against Radxa OS based on Ubuntu 26.04 (kernel 7.0.11,
Mesa 26.2.7). The GPU runs at 547-690 MHz in macOS ([why](hardware.md#gpu-frequency-and-power)) and at 690 MHz in Linux. Higher is better,
except for ping.

<picture><source media="(prefers-color-scheme: dark)" srcset="img/compute-dark.svg"><img src="img/compute-light.svg" alt="CPU and memory, macOS against Linux; the numbers are in the table below"></picture>

| Test | macOS | Linux |
|---|---|---|
| 7-Zip 26.00, 1 thread, MIPS | 6 329 | 6 378 |
| 7-Zip 26.00, 8 threads, MIPS | 48 007 | 47 619 |
| CoreMark, 1 thread | 28 464 | 28 531 |
| CoreMark, 8 threads | 196 681 | 182 868 |
| STREAM Copy, 1 process, GB/s | 38.1 | 34.2 |
| STREAM Triad, 1 process, GB/s | 36.6 | 33.9 |

## Browsers and graphics

| Test | macOS | Linux |
|---|---|---|
| Speedometer 3.1, Firefox 162.0.2 | 14.9 | 16.4 |
| JetStream 2.2, Firefox 162.0.2 | 153 | 170 |
| MotionMark 1.3.1, Firefox 162.0.2, 60 fps | 184 | 1 099 |
| Speedometer 3.1, Safari | 15.1 | no Safari |
| JetStream 2.2, Safari | 190 | no Safari |
| MotionMark 1.3.1, Safari, full screen, 2560x1440, 60 fps | 1 344 | no Safari |
| GravityMark 1.89 (1920x1080, 200 000 asteroids; Metal and Vulkan) | 1 644 (9.8 fps) | 2 290 (13.7 fps) |

- Firefox draws far slower in macOS than in Linux and than Safari on the same system, because it uses OpenGL. Here OpenGL is translated to Metal
  and then to Vulkan, and Apple's part of it makes a new Metal buffer for almost every draw. Each one has to be mapped for the GPU by the
  kernel: that takes about a third of the time of Firefox's drawing thread, waiting for the GPU to free old ones another seventh.
- GravityMark stays behind even with the GPU fixed at 690 MHz. Where the rest is lost is not known.
- MotionMark in Safari is from an earlier build of the same day.

## Disk

fio, a 4 GiB file (6 GiB for sequential access), direct I/O, Netac NV3000 2 TB drive, through the file system: APFS and ext4. macOS is the
average of three runs.

<picture><source media="(prefers-color-scheme: dark)" srcset="img/disk-dark.svg"><img src="img/disk-light.svg" alt="NVMe drive, macOS against Linux; the numbers are in the table below"></picture>

| Test | macOS | Linux |
|---|---|---|
| Sequential read, 1 MiB blocks, queue 8, MB/s | 3 099 | 3 164 |
| Sequential write, 1 MiB blocks, queue 8, MB/s | 2 005 | 2 290 |
| Random read, 4 KiB, 1 thread, IOPS | 13 510 | 17 118 |
| Random read, 4 KiB, 8 threads, IOPS | 80 159 | 91 725 |
| Random read, 16 KiB, 1 thread, IOPS | 9 817 | 12 528 |
| Random read, 16 KiB, 8 threads, IOPS | 60 683 | 57 185 |
| Random write, 4 KiB, 1 thread, IOPS | 6 073 | 51 470 |
| Random write, 4 KiB, 8 threads, IOPS | 23 410 | 231 619 |
| Random write, 16 KiB, 1 thread, IOPS | 32 123 | 42 859 |
| Random write, 16 KiB, 8 threads, IOPS | 73 483 | 87 195 |

- macOS works in 16 KiB pages: to write 4 KiB it reads the whole page first and then writes all of it. Hence the gap on 4 KiB writes, which is
  not there on 16 KiB ones.
- After tens of gigabytes of writes the drive itself slows down.
- The board got a small fan next to the drive during that day. The disk and the other macOS tests ran with it; Firefox on both systems and the
  Linux tests of CPU, memory, network and GravityMark ran before it.

## Network

iperf3 for 8 seconds, the 2.5 GbE port against another machine on the same network. The link gives at most about 2 350 Mbit/s.

| Test | macOS | Linux |
|---|---|---|
| Receive, Mbit/s | 2 348 | 2 348 |
| Send, Mbit/s | 2 339 | 2 347 |
| Both ways at once, receive + send, Mbit/s | 2 343 + 2 331 | 2 332 + 2 341 |
| CPU time of iperf3, receive / send, % of one core | 70 / 5 | 13 / 6 |
| Ping, average, ms (lower is better) | 0.8 | 2.0 |

## Power from the wall

<picture><source media="(prefers-color-scheme: dark)" srcset="img/power-dark.svg"><img src="img/power-light.svg" alt="Power, macOS against Linux; the numbers are in the table below"></picture>

| Mode | macOS | Linux |
|---|---|---|
| Idle desktop | 10 W | 8 W |
| Full CPU and GPU load | up to 44 W (GPU at 547-690 MHz) | 43-45 W (GPU at 690 MHz, 8 cores) |
| Asleep | 9 W | not measured |
| Shut down from the menu | 0 W | not measured |
