# Benchmarks

The same 16 GB Dragon Q8B, 28 December 2026: macOS 27.3 (26C5035r) with this port against Radxa OS based on Ubuntu 26.04 (kernel 7.0.11,
Mesa 26.2.7). Browsers and graphics were measured again on 30 and 31 December, the last
time in the final 27.3.1 (26C91). Higher is better, except for ping.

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

1920x1080 over HDMI, Metal with the [native driver](hardware.md#native) that is the default since v0.2.0 (31 December 2026, macOS 27.3.1, v0.3.2),
[through Vulkan](hardware.md#through-vulkan) as in the releases before it, and Mesa in Linux (both 30 December, the beta of 27.3). The GPU ran at 690 MHz in both systems.

<picture><source media="(prefers-color-scheme: dark)" srcset="img/graphics-dark.svg"><img src="img/graphics-light.svg" alt="Graphics: native Metal, Metal through Vulkan and Linux; the numbers are in the table below"></picture>

| Test | macOS, native Metal | macOS, Metal through Vulkan | Linux |
|---|---|---|---|
| GravityMark 1.89, 200 000 asteroids | 2 037 (12.2 fps) | 1 688 (10.1 fps) | 2 298 (13.8 fps) |
| MotionMark 1.3.1, Firefox 162.0.2, 60 fps | 814 | 230 | 1 093 |
| MotionMark 1.3.1, Safari, 60 fps | 1 690 | 1 437 | no Safari |
| Speedometer 3.1, Firefox 162.0.2 | 16.2 | 14.7 | 15.8 |
| Speedometer 3.1, Safari | 16.0 | 15.1 | no Safari |
| JetStream 2.2, Firefox 162.0.2 | 153 | 154 | 168 |
| JetStream 2.2, Safari | 191 | 190 | no Safari |

- GravityMark, and MotionMark and Speedometer in Safari, are the second of two runs: the first one compiles shaders. The others ran once.
  MotionMark gives its own error: 7-8 % with the native driver, 15 % in Linux, 2-6 % through Vulkan.
- Vulkan ran on an older installation than the native driver.
- GravityMark uses Metal in macOS and Vulkan in Linux, where it ran without a desktop. Firefox ran in GNOME on Wayland.
- Firefox draws through OpenGL in macOS, and Apple's part of it makes a new Metal buffer for almost every draw. Through Vulkan that was very
  slow. The native driver is ahead of Linux in Leaves (1 007 against 823) and still far behind in Canvas Lines (4 716 against 18 437) and
  Images (105 against 221).
- In Safari the native driver is twice as fast in Canvas Arcs (6 253 against 2 948). Design is slightly slower: 280 against 304.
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
| CPU, receive / send, % of one core | 36 / 39 | 42 / 34 |
| Ping, average, ms (lower is better) | 0.8 | 2.0 |

CPU was measured on 1 January 2027 with v0.5.1, average of three runs: `kernel_task` and iperf3 in macOS, the whole system in Linux. v0.5.0 needed 205 / 54.

## Video

1 January 2027, macOS 27.3.1 with v0.4.0, clips at 60 fps. Decoding as fast as possible, frames per second, the second of two runs:

<picture><source media="(prefers-color-scheme: dark)" srcset="img/video-dark.svg"><img src="img/video-light.svg" alt="Hardware decoding, macOS against Linux; the numbers are in the table below"></picture>

| Clip | macOS, hardware | Linux, hardware | macOS, CPU | Linux, CPU |
|---|---|---|---|---|
| H.264 1080p | 675 | 572 | 293 | about 1 400 |
| H.264 4K | 137 | 167 | 35 | 289 |
| HEVC 10 bits 1080p | 726 | 760 | 651 | 630 |
| HEVC 10 bits 4K | 213 | 246 | 157 | 158 |
| VP9 4K | 227 | 249 | not measured | 322 |

Playing in a browser window at 1080p over HDMI, Safari against Firefox 140 ESR (which also uses the decoder), average of 50 seconds:

| Clip | macOS, hardware | macOS, CPU | Linux, hardware |
|---|---|---|---|
| Nothing plays | 10.4 W | 10.4 W | 6.6 W |
| H.264 1080p | 12.4 W, CPU 2.8 % | 13.4 W, CPU 5.2 % | 8.5 W, CPU 7.6 % |
| VP9 4K | 13.2 W, CPU 2.8 % | 17.8 W, CPU 25 % | 9.0 W, CPU 8.8 % |
| HEVC 10 bits 4K | 14.3 W, CPU 3.7 % | Safari does not play it | 9.5 W, CPU 8.6 % |

- CPU is the share of all 8 cores. macOS does not show kernel time here, so its numbers are a little too low.
- macOS dropped at most 4 of 3 000 frames. Firefox dropped 197 of 2 295 in the H.264 clip and up to 8 in the others.
- Linux decodes through V4L2 (GStreamer) in hardware and through ffmpeg with 8 threads on the CPU. Its decoder may run at up to 560 MHz, ours stays at
  444 MHz, which is enough for 4K at 60 fps.
- macOS with hardware was played twice, the rest once. The first video does not change the idle power.

Encoding as fast as possible, frames per second, the second of two runs, with v0.5.0:

<picture><source media="(prefers-color-scheme: dark)" srcset="img/encode-dark.svg"><img src="img/encode-light.svg" alt="Hardware encoding, macOS against Linux; the numbers are in the table below"></picture>

| Clip | macOS, hardware | Linux, hardware | macOS, CPU |
|---|---|---|---|
| H.264 1080p, 8 Mbit/s | 611 | 564 | 78 |
| H.264 4K, 40 Mbit/s | 164 | 155 | 18 |
| HEVC 1080p, 8 Mbit/s | 585 | 553 | 10 |
| HEVC 4K, 40 Mbit/s | 166 | 156 | 3 |
| HEVC 10 bits 1080p, 8 Mbit/s | 579 | not measured | not measured |

- The frames were in memory before the start, 1 800 in 1080p and 600 in 4K. Linux (GStreamer) also copies each of them, macOS does not. Its time includes the start
  of GStreamer, a few percent of these short runs. The CPU encoder ran
  once with fewer frames and is the one of macOS.
- H.264 on 90 frames of the 1080p clip: PSNR of luma 40.2 dB at 8.0 Mbit/s, the CPU encoder of macOS gives 40.6 dB at 8.6 Mbit/s.

## Power from the wall

<picture><source media="(prefers-color-scheme: dark)" srcset="img/power-dark.svg"><img src="img/power-light.svg" alt="Power, macOS against Linux; the numbers are in the table below"></picture>

| Mode | macOS | Linux |
|---|---|---|
| Idle desktop | 10 W | 8 W (6.6 W from a microSD card on 1 January 2027) |
| Full CPU and GPU load | up to 44 W (GPU at 547-690 MHz) | 43-45 W (GPU at 690 MHz, 8 cores) |
| Asleep | 6.7 W | not measured |
| Shut down from the menu | 0 W | not measured |
