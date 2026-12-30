# Benchmarks

The same 16 GB Dragon Q8B, 28 December 2026: macOS 27.3 (26C5035r) with this port against Radxa OS based on Ubuntu 26.04 (kernel 7.0.11,
Mesa 26.2.7). Browsers and graphics were measured again on 30 December. The final 27.3.1 (26C91) is not
faster or slower: GravityMark 2 021, in Safari MotionMark 1 642 and Speedometer 16.0. Higher is better, except for ping.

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

30 December 2026, 1920x1080, Metal with the [native driver](hardware.md#native) that is the default since v0.2.0, [through
Vulkan](hardware.md#through-vulkan) as in the releases before it, and Mesa in Linux. The GPU ran at 690 MHz in both systems.

<picture><source media="(prefers-color-scheme: dark)" srcset="img/graphics-dark.svg"><img src="img/graphics-light.svg" alt="Graphics: native Metal, Metal through Vulkan and Linux; the numbers are in the table below"></picture>

| Test | macOS, native Metal | macOS, Metal through Vulkan | Linux |
|---|---|---|---|
| GravityMark 1.89, 200 000 asteroids | 2 038 (12.2 fps) | 1 688 (10.1 fps) | 2 298 (13.8 fps) |
| MotionMark 1.3.1, Firefox 162.0.2, 60 fps | 814 | 230 | 1 093 |
| MotionMark 1.3.1, Safari, 60 fps | 1 667 | 1 437 | no Safari |
| Speedometer 3.1, Firefox 162.0.2 | 16.4 | 14.7 | 15.8 |
| Speedometer 3.1, Safari | 15.1 | 15.1 | no Safari |
| JetStream 2.2, Firefox 162.0.2 | 150 | 154 | 168 |
| JetStream 2.2, Safari | 192 | 190 | no Safari |

- GravityMark, and MotionMark and Speedometer in Safari, are the second of two runs: the first one compiles shaders. The others ran once.
  MotionMark gives its own error: 6.7 % in Firefox with the native driver, 15 % in Linux, 2-6 % in the rest.
- The native driver ran on a clean installation of v0.2.0, Vulkan on the older one that was on the board before it.
- GravityMark uses Metal in macOS and Vulkan in Linux, where it ran without a desktop. Firefox ran in GNOME on Wayland.
- Firefox draws through OpenGL in macOS, and Apple's part of it makes a new Metal buffer for almost every draw. Through Vulkan that was very
  slow. The native driver is ahead of Linux in Leaves (989 against 823) and still far behind in Canvas Lines (5 085 against 18 437) and
  Images (101 against 221).
- In Safari the native driver is twice as fast in Canvas Arcs (6 197 against 2 948). Design is slightly slower: 288 against 304.
- Speedometer and JetStream measure mostly the CPU.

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
- The board got a small fan next to the drive during that day. The disk and the other macOS tests ran with it; the Linux tests of CPU, memory and
  network ran before it.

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
