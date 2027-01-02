# Hardware and how the port works

UniXNU profile `macos-27.3-26C5035r`, and `macos-27.3.1-26C91` that `patches/26C91` makes from it: arm64e, 16 KiB CPU pages. The board starts through its stock UEFI, the firmware is not changed. The
closest relative is the UniXNU port `ccmd16/UniXNU-yoga-slim7x`.

Measured on the board in Linux (Radxa OS based on Ubuntu 26.04, kernel 7.0.11-10-qcom, EL1).

| What | Value |
|---|---|
| CPU | 4x Cortex-A78C (`410fd4b0`) + 4x Cortex-X1C (`410fd4c0`) |
| `ID_AA64MMFR0_EL1` | `0x101122`: 4, 16 and 64 KiB pages, 40-bit PA |
| `ID_AA64ISAR1_EL1` | `0x1200031`: PAC present (QARMA5, address and generic keys). **No FJCVTZS, no FCMA** |
| `ID_AA64ISAR0_EL1` | `0x10100010211120`: LSE present. **No SHA3, no SHA512** |
| `ID_AA64PFR0_EL1` | `0x1100000011111112`: **no DIT** |
| Exception level of the OS | EL1 |
| Interrupts | GICv3, 960 SPIs, GICR of CPU0 `0x17a60000`, stride `0x20000` |
| Core start | PSCI 1.1 |
| RAM | 14 GiB `0x80000000`-`0x3ffffffff` and 2 GiB `0x800000000`-`0x87fffffff`, with reserved holes |
| NVMe | two M.2 slots: PCIe 2A `0x1c20000`, DBI `0x3c000000`, ECAM `0x500000000`, domain 0002; PCIe 3B `0x1c08000`, DBI `0x32000000`, domain 0005 |
| microSD | SDCC2 `0x8804000`, SPI 207, clocks in GCC `0x114000`, SMMU stream 0x4e0, card detection on GPIO 131, power L9C, signals L6C |
| Ethernet | PCIe 3A `0x1c10000`, DBI `0x34000000`; Toshiba TC956x `1179:0220`, two functions for two ports, QCA8081 PHYs (MDIO 0x1c) |
| Console | `ttyMSM0`: GENI UART `0x884000`, SPI 583, 115200 8N1 |
| GPU | Adreno `0x3d00000`, GMU `0x3d6a000`, SMMU `0x3da0000`; SPI 300 (GPU), 305 (GMU) |
| Video decoder and encoder | Iris (VPU 2.0) `0xaa00000`, clocks `0xabf0000`, SPI 174, SMMU streams 0x2a00 and 0x2a07 |
| USB | DWC3 `0xa400000`, `0xa600000`, `0xa800000` |
| CPU clocks | EPSS `0x18590000` (L3), `0x18591000` (A78C), `0x18592000` (X1C); the firmware keeps the maximum: 1689, 2438, 2995 MHz |
| Memory bandwidth | RPMh votes through the apps RSC `0x18220000`+`0xd00`: MC0, SH0, ACV; copying is 1.5 times slower without them |
| Temperature | TSENS `0xc263000`, `0xc265000` (cores), `0xc251000`, `0xc252000` (GPU) |
| Fan | not in the Linux device tree; the firmware runs it, and [others](https://github.com/ctr54188/radxa-dragon-q8b-fan) control it through the ADSP, we do not. It stops without the 5 V of GPIO 159 |

The ID registers were read by a kernel module on each of the 8 cores and are identical.

## Constraints the port takes into account

- The UART is below 16 MiB, the UniXNU device tree generator does not accept such addresses. The kernel argument
  `geni-uart=0x884000` gives the address.
- XNU gets 15 GiB: the kernel window is 11.75 GiB at `0x100000000`, the rest (pieces below 4 GiB and the upper bank) is attached page by
  page (`owned_memory_outside_ranges`, `device/patches/xnu/upper-memory.patch`).
  On a Q8B upgraded from 8 to 32 GB, XNU reports 31.04 GiB with the same kernel window (macOS build 26C91).

## Boot

- Firmware -> `\EFI\BOOT\BOOTAA64.EFI` on the NVMe ESP (this is UniXNU.efi) -> `\EFI\UniXNU\unixnu.toml` and `Payloads` beside it.
- F2 opens the setup, F12 the boot menu; both also work over UART. BootOrder is honored only with
  Radxa Platform Configuration > Boot Device Order > Prioritize UEFI Boot Order enabled (UEFI variable `DisableBootOrder` = 0).
- The firmware describes RAM as three ranges: `0x80000000`+`0x37300000`, `0xC0000000`+`0x340000000`, `0x800000000`+`0x80000000`.

## XNU

- The CPU lacks FJCVTZS, FCMA, SHA3, SHA512, FRINTTS and the DIT bit, and macOS uses them: the kernel executes them instead
  (`device/patches/xnu/insn-emulation.patch`). The results were compared with Apple silicon. FJCVTZS has a short path right at the exception
  vector, 34 ns instead of 364: Safari's JavaScript runs it all the time.
- PCIe 2A and 3B stay up after UEFI if they have a drive, and the driver uses them as they are: DBI `0x3c000000` and `0x32000000`, from there
  ATU `+0x1000`, configuration window `+0x100000`, NVMe BAR0 `+0x300000`. UEFI powers an empty port down.
- NVMe completes by interrupt (MSI, SPI 86 and 145) after a short time of polling; the drive reads and writes the memory of the request itself, PCIe is
  cache coherent. Two things made random reads faster, each measured alone: memory for a drive without its own DRAM (Host Memory Buffer,
  +36-60 % on 4 KiB) and interrupts on a fast core (`armcpu-spi-cpu=4`, +28 % with one thread).
- PCIe devices may skip the CPU caches (No Snoop) if they are allowed to. A drive that keeps its block map in our memory then lost parts of it to zeros that the
  CPU wrote back later: in one start of many, parts of system files read as zeros and the desktop never came up. Now it is not allowed, and the zeros are
  flushed at once. The cause is a conclusion from the addresses, the failure did not come back to be measured.
- Device memory is mapped write-combined: the kernel clears buffers with `dc zva`, which faults on uncached device memory.
- `interrupts` properties in the DTS crash the kernel: IOKit looks for the interrupt parent by `AAPL,phandle`.
- The kernel memory window, physmap, zones and compressor share 48 GiB of addresses, hence `window-auto=0`.
- RAM mapped uncached must be Normal NC, not Device (`dram-normal.patch`): otherwise an unaligned access crashes System Information and
  Terminal. `sysctl kern.pmap_wcrt_on_non_dram_count` counts pages that were missed; it should be 0.
- `IOSurfaceLock` has to wait for the GPU: after `waitUntilScheduled` CoreGraphics and WebKit read canvases on the CPU without any other
  synchronization. The GPU driver does it in a hook of the lock trap (`surface-lock.patch`), otherwise a canvas is empty or a frame behind.
- Caches: Apple cores find dirty lines even on an uncached access, Cortex cores do not. The cache has to be flushed when page attributes
  change (`uncached-flush.patch`), otherwise there are stripes on the screen.
- X1C cores are used first: `fast-cpus=0xf0` (`fast-cores.patch`). The scheduler fills idle fast cores before slow ones and moves a thread
  that keeps running on a slow core to a fast one that became idle.
- USB (DWC3) and network: rings are in normal memory, snooping is on; ASPM L1 on port 3A is off.
- Shut Down and Restart in the Apple menu work (PSCI `SYSTEM_OFF` and `SYSTEM_RESET`): the board then takes 0 W and starts with a short
  press of the button. A USB-C monitor that supplies power starts it at
  once, also when the monitor is plugged into a board that is off: no OS runs then, so this is the board itself. A USB drive does not.
- System updates are blocked: the kernel does not run any program named `softwareupdated` (`deny-by-name.patch`, `deny-exec` in
  `device/board.toml`). An update would replace the system volume with one that this kernel does not match.
  `SoftwareUpdateNotificationManager` is blocked too: it announced a finished update after every start.

## Metal

There are two drivers, chosen in the installer. The native one is the default since v0.2.0. The kernel side is the same: Adreno740 and
ArmSmmu4K of UniXNU with changes for Adreno 690 (`device/patches/gpu`, `device/package/DragonGpu.cpp`). FairPlay video plays with neither:
the system cannot create a key request (error -42966).

### Native

- [NativeMetal](https://github.com/UniXNU/NativeMetal) compiles Metal shaders with the Adreno compiler of Mesa (ir3) and writes the commands of
  the GPU itself, without Vulkan. It was made for Adreno 740. `patches/NativeMetal` makes it work on Adreno 690, an older generation (a6xx):
  other registers, render passes through 4 MiB of GMEM, multisampling, coarse depth (LRZ), tessellation, indirect command buffers, binary
  archives.
- What works is compared with an M1 by a set of 1049 small programs, one per feature or format: 981 give the same result. The rest: ray
  tracing, mesh shaders, Metal 4, imageblocks, vertex amplification, variable rasterization rate, sparse textures, visible function
  tables, programmable sample positions, alpha to coverage, raster order groups, HDR photos, drawing to RGB9E5, vertex strides over 4095
  bytes, and rounding in 16-bit formats, depth included.
- A compute group with a barrier has to fit into the register file as a whole. With 32x32 threads that leaves 8 registers per thread, and
  what does not fit goes to memory, 100 times slower. The blur of Core Animation was such a case: a thread now writes its own pixel out and
  needs no barrier. Safari with moving content under 6 / 12 / 20 layers of blur, 1440p: 14 / 23 / 23 ms of compute per frame before, 3 / 4 / 4 ms
  after; 50 / 34 / 24 frames per second before, 55 / 54 / 55 after. 84 pictures of these shaders match an M1.
- UBWC, the color compression of Adreno, is off for depth, for 8-bit formats and for textures that a shader writes: Adreno 690 loses the
  picture there. Core Animation writes such textures without the usual usage flag, but marks them with bit 0x10000.
- Things that hang the GPU: early Z with late writes when there is no depth test, gathering from an empty buffer descriptor, and a shader
  that writes to a tiled texture of a format without storage support (16-bit packed ones, RGB9E5). Such textures stay linear.
- `CP_MEMCPY` and indirect arguments are read by the command processor itself. It does not wait for the previous submission after
  `CP_WAIT_FOR_IDLE` alone, `CP_WAIT_FOR_ME` is needed too: without it buffers sometimes kept old contents.
- WebGPU in Safari passes most of what was run of the official conformance tests (`api,operation`: render passes, rendering, compute, memory
  synchronization, vertex state, initialization): 3 666 of 3 814. Of the 148 failures 84 are in two tests that take the largest vertex
  stride and offset.

### Through Vulkan

- AdrenoMetal translates Metal calls, metal2vulkan translates shaders, Mesa Turnip drives the GPU.
- Our change of metal2vulkan (`patches/metal2vulkan-cells.patch`): structures that hold plain data next to an array of textures with an
  index computed by the shader.
- Of the same 1049 programs 901 give the same result as an M1. Almost everything that the native driver lacks is missing here too, and also
  tessellation with indexed control points or with factors from a compute shader, vertex descriptors in compute shaders, extended range (XR)
  and RGB9E5 targets, GPU timestamps. In the WebGPU tests drawing to a slice of a 3D texture leaves it black.
- Turnip (`patches/turnip-a690.patch`): constant buffers are loaded in the shader preamble, and the depth buffer keeps its coarse copy (LRZ)
  where it was dropped without need.

## OpenGL

- OpenGL in macOS runs on top of Metal (`AppleMetalOpenGLRenderer`), up to version 4.1. The renderer accepts only GPUs it knows, so both
  drivers pretend to be from NVIDIA there: the native one in the vendor name, the other in the device name. The system's `libGLDPlugin`
  translates GL IR shaders.
- Windows: Apple's kernel holds the front and back buffers of a window surface, here the plug-in does (`NBGLDrawable`); AppKit takes the
  front one in the same process. WebGL in Safari works through Metal.
- Tessellation runs on the GPU with the native driver: 64 patches at level 64 take 1 ms, on the CPU they took 220 ms. Isolines, `point_mode` and
  tessellation followed by a geometry shader take the renderer's software path, on an M1 too. With the driver through Vulkan all
  tessellation does.
- A `GL_SAMPLES_PASSED` query with multisampling counts pixels, not samples. Everything else was compared with an M1; colors differ in the
  lowest bit.

## Display

- Both displays show the surfaces of WindowServer without copying (HDMI: `Direct` in `DragonDisplay.cpp`,
  `device/patches/display/zz-hdmi-direct.patch`). The boot argument `hdmi-direct=0` returns the old way for HDMI, where the CPU copies each
  frame into the UEFI framebuffer (0.6 ms for 1920x1080), starting at vertical blanking to avoid tearing: the INTF block of display controller
  MDSS0 gives the scan line (`dragon_vblank`, `device/patches/display/vblank.patch`). At 1440p with a moving page `kernel_task` takes 2 % of a
  core instead of 23 %, the frame rate is the same.
- HDMI without a monitor stays connected for macOS, so that there is always a screen, but not next to a USB-C display: windows and the login
  form would be out of sight (`screenPlug`). Tested without a USB-C monitor: its frames were sent to HDMI instead.
- WindowServer counts the next frame from the reported display time, so that time is tied to the scanout. With the end of the copy
  reported instead it was 52 frames per second, not 60.
- The HDMI pointer is a hardware plane, DMA 2 (`pointer` in `DragonDisplay.cpp`, `device/patches/display/z-pointer-plane.patch`). Before v0.3.1 each movement
  of the mouse made WindowServer draw the desktop again, so the pointer was as slow as the frame. With a page that takes three refreshes per
  frame (20 layers of blur, 1440p) it moved 19 times a second, now 58-60. The enlarged pointer (shake to find) is still drawn by WindowServer.
  UEFI shows 1080p through one layer mixer, and 1440p goes through two: the pointer has to be set up in each. The boot argument
  `pointer-plane=0` in `EFI/UniXNU/unixnu.toml` returns the old way. Tested with the capture device at 1080p and 1440p, 60 Hz, on 27.3.1, also after sleep.
  Not tested: real monitors, 75 Hz, and the beta of 27.3, for which it was only built. The USB-C display has the
  same in DMA 3, tested at 1440p through a USB-C to HDMI adapter.
- UEFI chooses the first HDMI mode. After that `DragonDisplay.cpp` watches HPD, reads the EDID of the new monitor, trains the link again and
  gives macOS the new list of modes (`device/patches/display/modes.patch`).
- UEFI leaves the DP link register `+0x50` at 1, which buffers the stream parameters: the new ones read back, but the old mode stays on the
  wire. Linux has 0 there.
- HDMI is a DisplayPort converter, Chrontel CH7218A, powered by GPIO 159. If it has not read the EDID of the monitor yet, it gives its own
  (`CHR`); the driver waits and then resets it.
- macOS follows a new monitor only on a display marked `external`. WindowServer takes the display that registered last as the main one, so
  the USB-C display starts before HDMI. An external display with 10-bit colorimetry crashes WindowServer, so 8-bit is reported.
- When macOS turns the display off (`native_legacy_panel_off`), the driver tells the monitors to sleep over AUX and stops the links: a black
  picture would keep the backlight on. The picture is back a second after a key. The power of the HDMI converter stays: GPIO 159 also feeds
  the fan, and the board is still at work. Not tested: a real HDMI monitor, only a KVM.
- For most of the smaller sizes in System Settings macOS gives a smaller surface and the driver scales it, the monitor keeps its native mode:
  the CPU does it for HDMI, whose planes cannot scale, and the planes themselves for USB-C.
- Tested with a capture device whose EDID was switched between 1080p and 1440p, with sound playing and after sleep. Not tested: real monitors
  swapped by hand, a start without a monitor, and a USB-C monitor since this change.
- 4K at 120 Hz needs HBR3 on four lanes, which many monitors admit only in the extended DPCD field `0x2200`, reduced blanking (1076 MHz, from a
  DisplayID block of the EDID: the usual timing descriptor ends at 655 MHz) and the display controller at 600 MHz instead of 300, with the voltage
  for it (`controllerSpeed` in `DragonDp.cpp`). The monitor starts in the mode it prefers, 120 Hz is chosen in the settings. Tested with the mode
  added by hand: link to the HDMI converter trained, 120 frames a second, no underruns while six cores copied memory. **Not tested: a picture on a
  real 4K 120 Hz monitor**; the DisplayID parser ran only on a made-up EDID. Televisions describe this mode with 1188 MHz, which does not fit
  without compression (DSC): they stay at 60 Hz.

## USB-C: the second display

- If a monitor is connected at power-on, UEFI brings up DisplayPort by itself (MDSS0 DP0, INTF 0) and scales its buffer to it with two
  planes (VIG 0 and 1, CTL 0). `DragonDisplay.cpp` switches these planes to WindowServer surfaces through its own SMMU table (stream
  0x1000, mask 0x402), without copying. They scale a smaller surface (`show`, registers as in `dpu_hw_setup_scaler3` of Linux, bilinear).
  Each plane scales its half alone, so one column in the middle is slightly softer.
- macOS gets all modes of the EDID that have a detailed timing. A mode that cannot be scaled from the native one trains the link again
  (`switchMode`).
- IOMobileFramebuffer puts a frame with only the pointer in front of the frame that is already on the screen. `finish()` completes both,
  otherwise the old frame was shown again and moving windows got 3-4 frames per second. A frame waits for the GPU jobs that write its own
  surfaces, not for all of them.
- Tested through a USB-C to HDMI adapter with a capture device, 60 Hz: 1440p, 1280x1440 as a real mode, scaled sizes from 800x600 to 2048x1152, display off,
  sleep, restart. A window dragged at 1440p and at scaled 1080p moves 57-60 times a second; the pointer 60, sometimes 51-52 with Safari open, the reason is not known. At 50 Hz
  the link trains and the timing is right, but the capture device shows no signal. Not tested: refresh rates above 60 Hz.
- Hot plug is reported by the ADSP firmware: channel `PMIC_RTR_ADSP_APPS`, owner 0x800c. It opens the channel only once, so the client
  registers before the firmware starts. Starting the ADSP renegotiates USB-C and the UEFI link is lost; the kernel brings it back in a
  couple of seconds.
- `DragonDp.cpp` does what Linux does: SBU switch (GPIO 164 and 101), PHY `0x88eb000`, AUX, EDID, link training, stream. After UEFI the
  controller needs a reset while the link clock is running, otherwise it emits no training patterns. `startPipe()` starts the DPU pipeline.
- A sleeping monitor does not raise HPD until it is asked over AUX.
- The PHY is given to DisplayPort entirely, so the port has only USB 2 while a monitor is connected.
- DP registers are accessible only with the link clock on (DISPCC `0xaf0205c`, `0xaf02090` for HDMI): otherwise the kernel dies of SError.
- HDMI is DP2 and INTF 6. INTF counts two pixels per clock.
- The other port: DP1 (`0xae98000`), PHY `0x8903000`, INTF 4, SBU switch on GPIO 47 and 48. macOS has one external display: it goes to the
  port where a monitor appeared first. Sound goes to the same port.
- The audio clock is recovered from the link clock, so DP register `0x610` depends on the link speed. With a wrong one the sound is distorted
  or missing.
- The physical size from the EDID must be reported, otherwise macOS takes the monitor for a TV and asks for the mode every time.
- The display SMMU table has its own ASID and the TLB is flushed through its context. With a shared ASID there were stripes after
  reconnecting.

## Video

- H.264 (8 bits), HEVC and VP9 (8 and 10 bits) up to 4K at 60 frames. The kernel driver `DragonVideo.cpp` powers the decoder, loads its firmware and passes
  messages between it and processes; it follows Linux (`drivers/media/platform/qcom/iris`), values were traced there on this board. The rest is
  `video/DragonVideo.c`, a VideoToolbox decoder plug-in: it turns samples into the messages of the firmware (HFI gen 2), gives it buffers of the
  process and returns frames. What the decoder cannot do (interlaced H.264, H.264 with 10 bits) goes to the software decoder of macOS.
- The firmware is the public `vpu20_p4_gen2_s6.mbn` from linux-firmware. It is signed: TrustZone checks it and starts it (PAS 9).
- `/System/Library/Video/Plug-Ins` is the only directory the decoding service takes plug-ins from. Our directory is mounted over it, and the hash of the plug-in
  is in the trust cache.
- The plug-in is arm64e, and every pointer in its tables is signed with the code VideoToolbox expects there. The codes come from its
  disassembly.
- To macOS this board is a virtual machine, so VideoToolbox skips hardware decoders without `VTIsParavirtualized` in `Info.plist`.
  Levels above 5.0 need `VTPerProfileDetails`.
- Safari decodes in its GPU process, whose sandbox is opened for this driver (`NativeSandboxGrantProcess`); the driver itself turns away the other
  processes of WebKit.
- VP9 appears only in programs that call `VTRegisterSupplementalVideoDecoderIfAvailable`, as on a Mac.
- Pages in the tables of the SMMU must be marked not global (bit 11). Without it a flush by ASID leaves them in the TLB, and the decoder
  writes into memory that already belongs to another process. The tables of USB, sound and the display got it too.
- Ports are stopped before a session is closed, otherwise the firmware fails. After a failure the decoder stays off until a restart and macOS decodes
  in software: loading the firmware for the second time hangs the board. Linux does it with the same calls and the same clocks, the
  difference was not found.
- 1.5 seconds after the last video the decoder loses power; the firmware keeps its state in memory and continues from it.
- Tested: frames match the software decoder bit by bit in all formats above, damaged files, five videos at once, killed processes, sleep in the
  middle of a 4K video. Not tested: two monitors together with video, a board with 8 GB.

### Encoder

- H.264 (8 bits) and HEVC (8 and 10 bits), from 128 pixels to 4K, in `video/DragonVideoEncoder.c` of the same plug-in. It reads frames straight from the
  IOSurface of the program if rows are a multiple of 128 bytes, else from a copy. Other sizes, H.264 with 10 bits and HEVC with transparency are encoded by macOS
  on the CPU. No B-frames.
- With a variable bit rate the firmware gives a quarter more than asked, in Linux too, so it is asked for less. `ConstantBitRate`, and `RealTime` with
  `DataRateLimits`, switch to a constant rate.
- The low latency mode of VideoToolbox, which Safari needs for WebRTC, `MediaRecorder` and all of H.264, looks for encoders by the names of Apple's. Ours
  are registered under these names (`Info.plist`).
- Tested: pictures against the source, Safari (WebCodecs, `MediaRecorder`, WebRTC), screen recording, `avconvert`, nine encoders at once, two 4K videos decoded
  while three were encoded, killed processes, sleep in the middle. Not tested: FaceTime and other apps with a camera.

## ADSP and audio

- UEFI starts a reduced ADSP and stops it at ExitBootServices only if the loader image is marked `EfiLoaderCode`
  (`handoff-adsp.patch`). Otherwise starting it again from the kernel resets the board.
- The full firmware `qcadsp8280.mbn` comes from the Radxa package. The AudioReach graph repeats the exchange of Linux: a ring in memory,
  volume, DisplayPort output number 2 (HDMI) or 0 (USB-C), or the codec port. The DSP accesses memory as SMMU stream 0xc01.
- 3.5 mm (`DragonCodec.cpp`): WCD9385 on two SoundWire buses. Audio goes over the first (`0x3210000`), registers are reached through the
  second (`0x3330000`). The ADSP turns on LPASS clocks (service 2, module 2), codec reset is GPIO 106. The order of the steps was traced
  in Linux. Registers of the RX block and the codec match Linux while a tone is playing.
- The headset microphone is ADC2 of the codec: SoundWire port 1, decimator 0 of the TX block, a second graph in the DSP. Its noise above
  80 Hz is within about 1 dB of Linux.
- The kernel asks the codec once a second whether something went into the jack or out of it, and tells a headset from headphones by the
  voltage on the microphone line. Headphones and Headset Microphone are shown in macOS only while they are connected.
- Buttons of a headset short the microphone line through different resistors. The codec latches a press and its number, the kernel looks every
  50 ms and reports the end of the press, because a plug going out begins like one. The daemon `audio/dragonkeys.c` turns it into a media key
  of a virtual HID device: play, voice, volume up and down.
- Tested with one headset, plugged and unplugged by hand. Not tested: headphones without a microphone.
- A monitor is in the list of sound outputs while it is plugged in (`dragon_monitors`), also when the display is off. It leaves the list after
  five seconds, because it goes away for a moment when it wakes up. Tested on HDMI with a capture device, not on USB-C.
- The CoreAudio plug-in (`audio/`) writes straight into the ring; timestamps come from the 10 ms periods the DSP has completed.

## GPU frequency and power

- The GPU runs at 547 MHz and goes to 690 MHz while it is over 70 % busy and the CPU is cooler than 75 C; it goes back above 85 C (`govern()`
  in `DragonGpu.cpp`). `gpu-level=4` or `8` as a kernel argument fixes the frequency.
- The temperature condition is there for the power supply: at a constant 690 MHz with six CPU cores loaded the board took up to 57 W and
  restarted after four minutes, the firmware reported `PON by SMPL`, a power dip. With the governor five minutes of full load stay below
  44 W (CPU 95 C, GPU 60 C). Take a power supply with a reserve; a 90 W one was used here.
- CPU clusters drop to about 1.5 GHz when idle and return to the maximum within 5 ms (`cpuGovernor()` in `DragonNvme.cpp`).
- An idle desktop takes about 10 W, Linux 8 W with the same devices. The PCIe link to the Ethernet bridge has to sleep (L1.2, `sleepLink()` in
  `DragonPcie.h`): that alone is 1 W. Not while packets flow (`keepAwake()` in `DragonEthernet.cpp`): it wakes too slowly and packets get lost.
- The rest, measured by turning the same things off in Linux or macOS one by one: the GPU stays powered (0.7 W), cores wait in WFI and not in
  the PSCI state `0x40000004` (0.4 W; the core timer stops there and our XNU has no code for it), the Wi-Fi link never goes to L1 even when
  allowed, because the module stays awake (0.3 W). Otherwise the clocks that are on are the same as in Linux.
- While nobody is logged in, `audiomxd` and `configd` take more than one core and 6 W at the login screen. This is a bug of macOS 27.3, Macs have it too
  ([Apple forum](https://developer.apple.com/forums/thread/865453)). Logging in stops it.
- Tried, with next to no effect: NVMe power states and ASPM (kept, as in Linux), lower votes for memory, buses and power rails, both UFS
  controllers off, idle USB 3 PHYs suspended.

## Sleep

- The power button is the power key of macOS, sent by the same daemon as the buttons of a headset: a short press puts the board to sleep.
  macOS ignores a press under 0.35 s, so the daemon makes a tap longer. A long
  press opens the shutdown dialog.
- Suspend to idle: devices are told to sleep, seven cores are turned off through PSCI, the boot core waits in WFI (ArmCpu of UniXNU,
  `platform-sleep=1`; our part of XNU is `platform-sleep.patch`). `armcpu-edge=1` is required, or the kernel panics before sleep.
- It takes about 6.6 W: the GPU, the display controller and most clocks stay on. Turning the boot core
  off as well (`platform-sleep-psci=0x4100c344`) works but saves nothing measurable, and the timer cannot wake the board then.
- The fan is off while the board sleeps: GPIO 159 goes low. The temperature is checked every 5 seconds, above 70 °C the fan runs again until
  50 °C (not seen: after 12 minutes without the fan the cores were at 43 °C).
- USB (a key or a mouse) and the power button wake the board in under a second; the network and Bluetooth do not. USB devices ask for it
  through the power event interrupt of DWC3, which needs `SUSPHY` set. The button is bit 7 of the PMIC's PON block: its interrupt goes
  through the SPMI arbiter to pin 1 of the PDC (SPI 481) and is unmasked only for the time of sleep.
- UEFI leaves the power events of DWC3 unmasked. Attached like that, their interrupts keep a core busy and cost a frame of latency, so they are
  masked before the handlers are attached.
- USB 2 of the USB-C ports is unreliable on the board itself: errors of the same kind in UEFI, Linux (`error -71`) and macOS. Clocks, controller and
  HS PHY registers match those of the USB-A ports, and the PHY supplies are on. Signal strength of the PHY was not tuned.
- After sleep the USB controller reports a failed restore on purpose: the stock driver otherwise never restarts the open transfers and the
  keyboard stays silent. All USB devices are found anew, so a drive that is in use is disconnected.
- macOS also falls asleep by itself a minute after it turns the display off; `sudo pmset -a sleep 0` prevents that.
- Tested: 5 cycles in a row, then Ethernet, Wi-Fi scanning, Bluetooth, sound, the headset microphone, the NVMe drive and Metal.
  With a USB-C monitor: once, through an adapter.

## Ethernet

- `DragonEthernet.cpp`. Under load (5 000 packets per second) received packets raise no interrupts of their own, only the timer of the MAC does, every
  0.25 ms. With one for each packet the stack woke four threads and sent an acknowledgement nearly every time: 2 cores at 2.5 Gbit/s. Ping during
  a 1 Gbit/s transfer grew from 0.36 to 0.58 ms.
- The MAC also cuts TCP packets into segments (TSO) and handles checksums. It releases the first descriptor of such a packet last, so the ring is
  free only when all the descriptors needed are.
- We send no pause frames, Linux does.
- Tested: TCP and UDP, IPv4 and IPv6, fragments, 2 GB with a checksum both ways at once, sleep under traffic. Not tested: VLANs, links slower than
  2.5 Gbit/s with this version, both ports at once.

## Wi-Fi

- A MediaTek MT7922 module (AMD RZ616) in the M.2 E-key slot: PCIe 4 `0x1c00000`, DBI `0x30000000`, SPI 141 (MSI). Its Bluetooth half is on
  USB (`0489:e0d8`).
- The driver is mt7921e and mac80211 of Linux 7.0.14 on the [Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) shim (`device/wifi/`),
  supported by `DragonWifi.cpp`.
- The module addresses 32 bits and there is no contiguous memory below 4 GiB: the inbound window of the port maps bus address `0xc0000000`
  to a 32 MiB buffer.
- macOS sees the interface as AirPort (`vendor/sheng/wifi`); `wpa_supplicant` does scanning and keys (`wifi/`).
- `airportd` waits for `wifip2pd` without a limit, and UniXNU forbids starting it by default. Hence `deny-exec` in `board.toml`.

### NFA765 (experimental station support)

The same kernel builds mt7921e and ath11k. The E-key slot is probed once before enabling interrupts.
MediaTek `14c3:0616` and `14c3:7922` keep the 32 MiB DMA window and the existing AWDL path.
Qualcomm `17cb:1103` is accepted only with subsystem `105b:e0ce` (WCN6855 hw2.1). It uses a 96 MiB DMA
window, a 2 MiB BAR and MSI vectors set up by the PCI shim. Other IDs are left alone.

The stacks have private copies of mac80211 and the shim. The board selects one through
`device/wifi/dispatch`. On ath11k the channel update worker defers while a scan is pending, and socket
requests run outside nested work dispatch. This lets the worker return before teardown tries to cancel it.

Run the sources step before rebuilding the kernel and payload. The four Qualcomm files go in
`fw/q8b11/` alongside the MediaTek firmware. The linux-firmware hw2.0 directory supplies the files for
this hw2.1 card. The board database is pinned separately to match the one used on hardware.

The combined kernel was tested on 26C91 with each card. NFA765, by its contributor: scanning, a 160 MHz network at
5 GHz, traffic both ways, switching Wi-Fi off and on. AWDL and with it AirDrop, Bluetooth and sleep on NFA765 are unverified.

## AirDrop

- AirDrop works over AWDL: `awdl0` is made by `vendor/sheng/wifi/WifiAwdl.cpp` on top of cfg80211 on the same MT7922. Tested both ways with a
  MacBook next to the board, but slow: 100 MB to it took 5 to 15 minutes.
- The Share menu and AirDrop need an unlocked key store. There is no Secure Enclave here; the software `AppleKeyStoreState` plays its part:
  the key is random, created on first start and kept on the Data volume. **So keys have no hardware protection.**
- Some Apple services refuse to run in a virtual machine, while AMFI needs the `vmm-present` flag. `vmm-hide` in `board.toml` hides it from
  them.
- `mediaanalysisd` is in `vmm-hide` because of the video wallpapers. It sharpens the still frame of some of them (Alaskan Jellies Dark, Barracuda
  Battery) with a network; in a virtual machine that network runs on the CPU, fails to take the picture (`bind rgb_input error`) and returns
  a black one as a success, so the desktop turned black. Without the flag the frame is shown.
- Location by the Wi-Fi networks around, and the time zone set by it, need two things: `locationd` in `vmm-hide`, otherwise it believes there
  is no Wi-Fi, and driver event 15 after every scan (`WifiNet.cpp`), without which it does not take the list of networks.
  The zone was right seconds after turning it on; a clean installation from start to end was not tried since.

## Passwords

- `opendirectoryd` wants to keep the first password of a new system in the Secure Enclave (SecureToken). APFS cannot write that record here,
  the password is not stored at all and Setup Assistant waits forever after *Create a Mac Account*. `installer/resign.py --return-zero` makes
  its module `PlistFile` say that no user is eligible, so every password is an ordinary salted hash. FileVault is therefore not available.
- The patched module is shown over Apple's by `addon-opendirectory.patch`; the volume itself is not changed.
- `aks-refkey=1` lets the software key store make keys for keychain items with an access control.

## Bluetooth

- The other half of the MT7922: USB `0489:e0d8`, interface 0 has HCI events (interrupt) and ACL (bulk), interface 1 voice (SCO).
- `bluetoothd` of macOS talks to the controller in H4 through `/dev/cu.BLTH`. The device is made by `qbt_tty.c` of
  [QcaBluetooth](https://github.com/UniXNU/QcaBluetooth), the bridge to it is `device/package/DragonBluetooth.cpp`, and the daemon
  `bluetooth/dragonbt.c` loads the MediaTek firmware over USB and passes packets.
- `bluetoothd` expects Broadcom controllers, so QcaBluetooth patches it. The patch and the library it loads are made for one build,
  so there is a set for 26C5035r and one for 26C91. The installer takes `bluetoothd` from the installed system volume, patches it and signs it
  on the board.
- Headset voice (SCO) uses isochronous USB transfers added by `DragonUsb.cpp`. Tested: a keyboard (LE), music and a microphone.
  The codecs are those of macOS: AAC and SBC, no aptX or LDAC.

## Model and serial number

- Model Mac17,16 (Mac mini): the same chip as in the UniXNU profile, but a desktop.
- The serial number is computed from the processor's own number (SMEM item 137; `/sys/devices/soc0/serial_number` in Linux) with SHA-256.
  It is constant and different on every board.
- Signing in to iCloud wants `mac-address-wifi0` in `/chosen`, as the boot loader of a Mac leaves it; without it the error is
  `AAAbsintheError` -44006. It is made from the same number, so the board stays one device with any wireless module or none.

## microSD

- `DragonSd.cpp`, after `sdhci-msm.c` of Linux: UHS-I up to SDR104 (202 MHz, 1.8 V, sampling point found by tuning), 64-bit ADMA2, an interrupt per
  transfer. If a card fails that way, it is started again at 3 V and 50 MHz. Without transfers for half a second its clock stops.
- A card accepts 1.8 V only after a power cycle, and UEFI leaves it powered: the driver turns it off first.
- Transfers stop before the system sleeps and go on after it: an interrupt of one in a sleeping kernel is a panic.
- Tested with one 128 GB card: reading and writing 1 GiB against checksums from Linux, ejecting, sleep in the middle of reading and of writing.
  95 MB/s reading and 54 writing, in Linux on the same card 77 and 41. Not tested: other cards, UHS modes below SDR104, putting a card in or
  taking it out while the system runs.

## Disk

GPT: EFI, iSC, Macintosh HD, SystemOS, App, Data, Drakenfruit (ext4, the installer's build directory). The three system volumes are Apple's
images, bit for bit. Without the iSC container and its volumes with the roles Preboot, xART and Hardware launchd stops at `mount-phase-1`.
Data is filled from `/System/Library/Templates/Data`, as Apple's own installer does. An update keeps Data, but `/Library/Apple` in it belongs
to the system: when the template has changed, the kernel copies it anew before `launchd` starts (`library-apple-update.patch`).
The view of Preboot has to be mounted from a folder with exactly that name (`preboot-name.patch`): LaunchServices looks programs up by path,
and Safari's extensions crashed at every login.
