// SPDX-License-Identifier: BSD-2-Clause-Patent
// The HDMI monitor (its frames come from NativeLegacyDisplay.cpp), see the end of the file, and the
// second display: DisplayPort on a USB-C port, pipeline CTL 0, VIG 0 and 1, LM 0 and 1, INTF 0 or 4 (by port). If a monitor is connected at power-on, it is
// brought up by UEFI, and here it is only switched to WindowServer surfaces without copying. Hot plug and unplug are reported by
// the ADSP firmware (channel PMIC_RTR_ADSP_APPS), the link is brought up by DragonDp.cpp, the pipeline by startPipe().
// The pointer is a plane of its own on both, pointer(): moving it does not make WindowServer draw the desktop again.
// The display class comes from ShengExternalDisplay.cpp (UniXNU-sheng, 82b9ecf): one mode, no UBWC and no resolution change.
#include "DragonDp.h"
#include "NativeDpuBackend.h"
#include "NativeLegacyRequest.h"
#include "OriginalLegacyFramebufferABI.h"
#include "ShengAdsp.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
uint64_t mach_continuous_time(void);
void dragon_display_init(void) __asm__("__GLOBAL__sub_I_DragonDisplay.cpp");
bool dragon_smmu_stream(uint32_t stream, uint64_t table);
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *), native_legacy_surface_height(OSObject *), native_legacy_surface_stride(OSObject *);
uint64_t native_legacy_surface_allocation(OSObject *);
uint32_t native_legacy_surface_format(OSObject *), native_legacy_surface_planes(OSObject *);
void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime, uint64_t interval);
bool native_legacy_set_refresh_properties(void *display);
void native_legacy_swap_info_dispatch(void *display, void *blob);
IOReturn native_legacy_relbufinfo_notify_dispatch(void *display, uint32_t swapID, uint64_t time1, uint64_t time2);
void native_legacy_hotplug_notify(void *display, uint64_t state);
void native_legacy_new_screen(void *display, IOMemoryMap *mapping, const PE_Video *video, unsigned index);
void dragon_scan_set(uint32_t total, uint32_t first, uint64_t period);
OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard);
void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors);
OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range, uint32_t eotf, uint32_t colorimetry,
                                   bool, const OSDictionary *, const OSDictionary *, const OSDictionary *, const OSSet *);
struct NativeAdrenoSurfaceFenceInfo { uint32_t submitted, retired, done[2], target[2], epoch, state, flags; };   // NativeAdrenoSubmit.h; flags 1: a job may write anything
bool native_adreno_surface_fence(uint64_t first, uint64_t middle, uint64_t last, NativeAdrenoSurfaceFenceInfo *info);
extern volatile uint32_t native_legacy_panel_off;           // macOS turned the HDMI display off
}
IOReturn dragonDisplaySendAsyncResult(io_user_reference_t *reference, IOReturn result, io_user_reference_t *args, UInt32 count, IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");

namespace {
constexpr uint32_t kColor = 200;                            // number of the only color mode
constexpr unsigned kSlots = 4, kSlotPages = 16384;         // surfaces up to 64 MiB at addresses 1-2 GiB, then the screen of HDMI, two pointers and 4 surfaces of HDMI
constexpr unsigned kPointerSlot = kSlots + 1, kHdmiSlot = kSlots + 3, kAllSlots = kHdmiSlot + 4;
constexpr uint32_t kIova = 0x40000000;

volatile uint32_t *gDpu;                                   // 0xae01000
uint64_t *gTable, *gPages;                                 // levels 1 and 2 in one 16 KiB page, level 3
uint64_t gTablePhysical;
struct Mode { uint32_t width, height, total, lines, hsync, hback, vsync, vback, hz; uint64_t interval; } gMode = {1920, 1080, 2200, 1125, 44, 236, 5, 40, 60, 400000};
uint32_t gTiming = 2000;                                   // number of the first timing; new for every monitor: macOS remembers modes by them
unsigned gNow;                                             // the timing in use
ShengDpEdidInfo gInfo;
uint32_t gSerial;
bool gPlugged = true;                                      // macOS is told that HDMI has a monitor
volatile bool gBlank;                                      // macOS turned the USB-C display off
bool screenOff() { return gPlugged ? native_legacy_panel_off : gBlank; }   // HDMI without a monitor is blanked too

volatile uint32_t *map(uint64_t physical, uint32_t bytes)
{
  IODeviceMemory *range = IODeviceMemory::withRange(physical, bytes);
  IOMemoryMap *mapped = range ? range->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(range);
  return mapped ? reinterpret_cast<volatile uint32_t *>(mapped->getVirtualAddress()) : nullptr;
}
unsigned gInterface;                                       // INTF 0 or 4: USB-C port 0 or 1
// A pipeline draws the screen as two halves.
const struct Pipe { uint32_t planes, mixers, merge, control, layers[2][2], pingpong, planeBit, fetch, mixerBits, mergeBit;
  struct { uint32_t plane, layer, shift, fetch, planeBit; } pointer; }
  kSecond = {0x4000, 0x44000, 0x4e004, 0x15000, {{0, 0x1000005}, {4, 0x1000028}}, 0, 0, 16, 3 << 6, 1, {0x2a000, 0x70, 4, 3, 25}},              // VIG 0, 1, LM 0, 1, CTL 0, DMA 3
  kMain = {0x24000, 0x48000, 0x50004, 0x19000, {{0x10, 0x1140000}, {0x24, 0x1a00000}}, 4, 11, 0, 1 << 10 | 1 << 20, 4, {0x28000, 0x80, 0, 2, 24}};   // DMA 0, 1, LM 4, 5, CTL 4, DMA 2
volatile uint32_t &timer(unsigned interface, uint32_t at) { return gDpu[(0x34000 + interface * 0x1000 + at) / 4]; }
volatile uint32_t &timing0(uint32_t at) { return timer(gInterface, at); }
void clean(const void *data, size_t bytes)
{
  for (size_t i = 0; i < bytes; i += 64) __asm__ volatile("dc cvac, %0" :: "r"(static_cast<const char *>(data) + i) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}

uint64_t *allocate(size_t bytes, uint64_t *physical)
{
  auto *memory = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, 16384);
  if (!memory || memory->prepare() != kIOReturnSuccess) return nullptr;
  bzero(memory->getBytesNoCopy(), bytes);
  *physical = memory->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
  return static_cast<uint64_t *>(memory->getBytesNoCopy());
}

// Maps a surface for the display controller; the slot's previous contents are no longer shown by then.
uint32_t mapSlot(unsigned slot, IOMemoryDescriptor *memory)
{
  uint64_t *pages = gPages + slot * kSlotPages;
  unsigned count = 0;
  const IOByteCount length = memory->getLength();
  for (IOByteCount at = 0; at < length;) {
    IOByteCount run = 0;
    uint64_t physical = memory->getPhysicalSegment(at, &run, kIOMemoryMapperNone);
    if (!physical || physical & 4095 || !run) return 0;
    for (IOByteCount end = IOMin(at + run, length); at < end; at += 4096, physical += 4096) {
      if (count == kSlotPages) return 0;
      pages[count++] = physical | 3ull << 10 | 3ull << 8 | 1ull << 6 | 3;
    }
  }
  bzero(pages + count, (kSlotPages - count) * 8);
  clean(pages, kSlotPages * 8);
  return dragon_smmu_stream(0, gTablePhysical) ? kIova + slot * kSlotPages * 4096 : 0;   // flush of the TLB
}

// The part of the screen for a picture of this size, in its middle: a lower resolution, chosen in the settings, comes as a smaller surface.
struct Place { uint32_t x, y, width, height; };
// Two planes, each with half of the picture.
void show(const Pipe &pipe, uint32_t width, uint32_t height, uint32_t address, uint32_t stride, const Place &to)
{
  const uint32_t planes = &pipe == &kMain && !gDpu[(pipe.control + pipe.layers[1][0]) / 4] ? 1 : 2;   // the firmware shows narrow modes of HDMI whole
  const uint32_t half = width / planes, size = height << 16 | half;
  for (unsigned i = 0; i < planes; ++i) {
    volatile uint32_t *plane = gDpu + (pipe.planes + i * 0x2000) / 4;
    plane[0] = size; plane[8 / 4] = i * half;
    for (uint32_t at = 0x108; at <= 0x128; at += 0x10) plane[at / 4] = size;
    if (&pipe == &kSecond) {                               // the planes of HDMI cannot scale
      const uint32_t across = to.width / 2, out = to.height << 16 | across;
      volatile uint32_t *scaler = plane + 0xa00 / 4;
      plane[0xc / 4] = out; plane[0x10 / 4] = to.y << 16 | (to.x + i * across);
      for (uint32_t at = 0x90; at <= 0x9c; at += 4) scaler[at / 4] = 0;   // initial phases
      for (uint32_t at = 0; at <= 8; at += 8) {            // both groups of colors
        scaler[(0x10 + at) / 4] = uint32_t((uint64_t(half) << 21) / across);
        scaler[(0x14 + at) / 4] = uint32_t((uint64_t(height) << 21) / to.height);
        scaler[(0x40 + at / 2) / 4] = size;
      }
      scaler[0x20 / 4] = 0x2040204; scaler[0x48 / 4] = out;
      scaler[4 / 4] = out == size ? 0 : 1u << 31 | 1 << 29 | 3 << 16 | 1 << 14 | 1 << 10 | 1;   // bilinear, alpha too, as in Linux
    }
    plane[0x30 / 4] = 0x237ff;
    plane[0x14 / 4] = address; plane[0x24 / 4] = stride;
  }
  __asm__ volatile("dsb sy" ::: "memory");
  volatile uint32_t &flush = gDpu[(pipe.control + 0x18) / 4];
  flush = flush | ((1 << planes) - 1) << pipe.planeBit;    // CTL_FLUSH, from the next blanking; the pointer may be waiting for it too
  __asm__ volatile("dsb sy" ::: "memory");
}

bool pointerPlane()                                        // boot argument pointer-plane=0: WindowServer draws the pointer into the desktop
{
  uint32_t on = 1;
  PE_parse_boot_argn("pointer-plane", &on, sizeof on);
  return on;
}
uint32_t layersUpdated(const OriginalLegacySwapRequest *request)
{
  uint32_t mask;
  memcpy(&mask, reinterpret_cast<const uint8_t *>(request) + kRequestMasks, 4);
  return mask;
}
// The pointer, layer 1 of a frame, in a plane of its own above the desktop (both mixers take their part of a plane, as in Linux). It is
// copied, so the surface may be released at once.
void pointer(const Pipe &pipe, unsigned interface, const OriginalLegacySwapRequest *request)
{
  constexpr uint32_t kSide = 1024, kBytes = kSide * kSide * 4;
  static struct { IOBufferMemoryDescriptor *memory; uint32_t address, turn; } both[2];
  auto &own = both[&pipe == &kSecond];
  if (!gDpu || !(timer(interface, 0) & 1)) return;         // no picture, startPipe() starts without a pointer
  volatile uint32_t *plane = gDpu + pipe.pointer.plane / 4, *desktop = gDpu + pipe.planes / 4, *mixers = gDpu + pipe.mixers / 4, *control = gDpu + pipe.control / 4;
  if (!own.memory && (own.memory = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, 2 * kBytes, 16384)) && own.memory->prepare() == kIOReturnSuccess)
    own.address = mapSlot(kPointerSlot + (&pipe == &kSecond), own.memory);
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(request);
  OSObject *surface;
  uint32_t from[4], to[4];
  memcpy(&surface, bytes + kRequestSurfaces + 8, sizeof surface);
  memcpy(from, bytes + kRequestRect0 + 16, sizeof from);
  memcpy(to, bytes + kRequestRect1 + 16, sizeof to);
  IOMemoryDescriptor *memory = surface && surface->metaCast("IOSurface") ? native_legacy_surface_descriptor(surface) : nullptr;
  const uint64_t stride = memory ? native_legacy_surface_stride(surface) : 0;
  const uint32_t format = memory ? native_legacy_surface_format(surface) : 0, planes = memory ? native_legacy_surface_planes(surface) : 0;
  const bool known = memory && own.address && ((format == 0x42475241 && !planes) || (format == 0x26424741 && planes <= 1)) &&   // BGRA, &BGA
    native_legacy_rect_in_bounds(from, native_legacy_surface_width(surface), native_legacy_surface_height(surface)) &&
    native_legacy_surface_bounds_bpp(from[0] + from[2], from[1] + from[3], 4, stride, native_legacy_surface_allocation(surface), memory->getLength()) &&
    to[2] && to[3] && to[2] <= kSide && to[3] <= kSide;
  IOMemoryMap *map = known ? memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache) : nullptr;
  static unsigned refused;
  if (memory && !map && from[2] && refused++ < 8) IOLog("DragonDisplay: pointer not shown: format %x, planes %u, %ux%u at %u,%u\n", format, planes, from[2], from[3], from[0], from[1]);
  const uint32_t halves = control[pipe.layers[1][0] / 4] ? 2 : 1;   // the firmware shows narrow modes of HDMI through one mixer
  int32_t left = 0, top = 0, right = 0, bottom = 0;        // the part that is on the screen
  if (map) {
    left = IOMax(int32_t(to[0]), 0); right = IOMin(int32_t(to[0] + to[2]), int32_t((mixers[1] & 0xffff) * halves));
    top = IOMax(int32_t(to[1]), 0); bottom = IOMin(int32_t(to[1] + to[3]), int32_t(mixers[1] >> 16));
  }
  const bool on = right > left && bottom > top;
  if (on) {
    const uint8_t *pixels = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    flush_dcache64(addr64_t(pixels), unsigned(map->getLength()), false);
    const uint32_t width = right - left, height = bottom - top, size = height << 16 | width;
    own.turn ^= 1;                                         // the other half of the memory is on the screen
    auto *out = static_cast<uint32_t *>(own.memory->getBytesNoCopy()) + own.turn * kSide * kSide;
    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t *row = pixels + uint64_t(from[1] + (top - int32_t(to[1]) + y) * from[3] / to[3]) * stride;
      for (uint32_t x = 0; x < width; ++x) memcpy(out + x, row + (from[0] + (left - int32_t(to[0]) + x) * from[2] / to[2]) * 4, 4);
      clean(out, width * 4);
      out += kSide;
    }
    for (uint32_t at = 0x44; at <= 0x78; at += 4) plane[at / 4] = desktop[at / 4];   // the firmware has not set it up
    for (uint32_t at = 0x100; at <= 0x120; at += 0x10) { plane[at / 4] = 0; plane[at / 4 + 1] = 0; plane[at / 4 + 2] = size; }
    plane[0] = size; plane[0xc / 4] = size; plane[8 / 4] = 0; plane[0x10 / 4] = uint32_t(top) << 16 | uint32_t(left);
    plane[0x14 / 4] = own.address + own.turn * kBytes; plane[0x24 / 4] = kSide * 4;
    plane[0x30 / 4] = 0x237ff; plane[0x34 / 4] = 0x3020001; plane[0x38 / 4] = 0x80000000;
    for (uint32_t i = 0; i < halves; ++i) { mixers[(i * 0x1000 + 0x80) / 4] = 0x600; mixers[(i * 0x1000 + 0x84) / 4] = 0xff0000; }   // premultiplied alpha
  }
  OSSafeReleaseNULL(map);
  for (uint32_t i = 0; i < halves; ++i) control[pipe.pointer.layer / 4 + i] = on ? 6 << pipe.pointer.shift : 0;   // the desktop is 5
  control[0xfc / 4] = ((1u << halves) - 1) << pipe.fetch | uint32_t(on) << pipe.pointer.fetch;
  __asm__ volatile("dsb sy" ::: "memory");
  control[0x18 / 4] = control[0x18 / 4] | 1u << pipe.pointer.planeBit | 1 << 17 | (halves == 2 ? pipe.mixerBits : pipe.mixerBits & -pipe.mixerBits);   // from the next blanking
  __asm__ volatile("dsb sy" ::: "memory");
}

// Pipeline from scratch for a monitor connected on the fly; black until the first frame. The values are those set by UEFI.
void startPipe(const Pipe &pipe, unsigned interface, const ShengDpTiming &timing)
{
  ShengDpDpuPlan plan;
  sheng_dp_dpu_plan_mode(&timing, &plan);
  const uint32_t half = plan.width / 2, size = plan.height << 16 | half;
  timer(interface, 0) = 0;
  for (unsigned i = 0; i < 2; ++i) {
    volatile uint32_t *plane = gDpu + (pipe.planes + i * 0x2000) / 4, *mixer = gDpu + (pipe.mixers + i * 0x1000) / 4;
    plane[0] = size; plane[0xc / 4] = size; plane[8 / 4] = i * half; plane[0x10 / 4] = i * half;
    for (uint32_t at = 0x100; at <= 0x120; at += 0x10) { plane[at / 4] = 0; plane[at / 4 + 1] = 0; plane[at / 4 + 2] = size; }
    plane[0x30 / 4] = 0x6237ff; plane[0x34 / 4] = 0x3020001; plane[0x38 / 4] = 0x80000000; plane[0x3c / 4] = 0;   // black fill
    if (&pipe == &kSecond) plane[0xa04 / 4] = 0;
    else if (i) for (uint32_t at = 0x44; at <= 0x78; at += 4) plane[at / 4] = gDpu[(pipe.planes + at) / 4];   // the firmware has set up only the first one
    mixer[0] = i << 31; mixer[1] = size;
    for (uint32_t at = 0x20; at <= 0x98; at += 0x18) { mixer[at / 4] = 0x400; mixer[at / 4 + 1] = 0xff0000; }
  }
  gDpu[pipe.merge / 4] = 3;                                // MERGE_3D: halves side by side
  const uint32_t values[][2] = {{0x25c, 0xf0000 | pipe.pingpong}, {4, 0x800000}, {8, plan.hsync_ctl}, {0xc, plan.vsync_per_f0}, {0x14, plan.vsync_pw_f0}, {0x1c, plan.disp_vstart_f0},
    {0x24, plan.disp_vend_f0}, {0x2c, 0}, {0x34, 0}, {0x3c, plan.disp_hctl}, {0x40, 0}, {0x50, plan.pol_ctl}, {0x60, 0x111}, {0x64, plan.disp_hctl}, {0x8c, 0x11}, {0x90, 0x2100}};
  for (const auto &v : values) timer(interface, v[0]) = v[1];
  const uint32_t control[][2] = {{pipe.layers[0][0], pipe.layers[0][1]}, {pipe.layers[1][0], pipe.layers[1][1]}, {0x14, 0xf0000000}, {0xe4, pipe.mergeBit}, {0xf4, 1u << interface}, {0xfc, 3u << pipe.fetch}, {0x134, 1u << interface}, {0x100, pipe.mergeBit}, {0x110, 1u << interface}, {pipe.pointer.layer, 0}, {pipe.pointer.layer + 4, 0},   // no pointer until it moves
    {0x18, 1u << 31 | 1 << 23 | 1 << 17 | pipe.mixerBits | 3 << pipe.planeBit}, {0x1c, 1}};
  for (const auto &v : control) gDpu[(pipe.control + v[0]) / 4] = v[1];
  __asm__ volatile("dsb sy" ::: "memory");
  timer(interface, 0) = 1;
  __asm__ volatile("dsb sy" ::: "memory");
}
void stopPipe(const Pipe &pipe, unsigned interface)
{
  timer(interface, 0) = 0;
  __asm__ volatile("dsb sy" ::: "memory");
  IOSleep(40);                                             // the current frame is still being read
  const uint32_t control[][2] = {{pipe.layers[0][0], 0}, {pipe.layers[1][0], 0}, {0xe4, 0}, {0xf4, 0}, {0xfc, 0}, {0x134, 0}, {0x100, pipe.mergeBit}, {0x110, 1u << interface}, {0x18, 1u << 31 | 1 << 23 | 1 << 17 | pipe.mixerBits | 3 << pipe.planeBit}};
  for (const auto &v : control) gDpu[(pipe.control + v[0]) / 4] = v[1];
  timer(interface, 0x25c) = 0xf000f;
  __asm__ volatile("dsb sy" ::: "memory");
}
// Width, height, whole line and frame, sync and back porch across, then down, rate in 1/65536 Hz, clock in Hz.
void timingWords(const ShengDpTiming &m, uint32_t out[10])
{
  const uint32_t across = m.h_active + m.h_blank, down = m.v_active + m.v_blank;
  const uint32_t values[10] = {m.h_active, m.v_active, across, down, m.h_sync_width, uint32_t(m.h_blank - m.h_front_porch - m.h_sync_width), m.v_sync_width,
    uint32_t(m.v_blank - m.v_front_porch - m.v_sync_width), uint32_t((uint64_t(m.pixel_clock_khz) * 1000 << 16) / (uint64_t(across) * down)), m.pixel_clock_khz * 1000};
  memcpy(out, values, sizeof values);
}
// INTF counts two pixels per clock.
bool readMode()
{
  const uint32_t hsync = timing0(8), total = hsync >> 16, first = timing0(0x1c), last = timing0(0x24), h = timing0(0x3c);
  if (!total) return false;
  gMode = {((h >> 16) - (h & 0xffff) + 1) * 2, (last - first) / total + 1, total * 2, timing0(0xc) / total, (hsync & 0xffff) * 2,
           ((h & 0xffff) - (hsync & 0xffff)) * 2, timing0(0x14) / total, (first - timing0(0x14)) / total, 60, 0};
  IOSleep(40);                                             // the first frame may be shorter
  const uint32_t frame = timing0(0xac), line = timing0(0xb0);
  const uint64_t begun = mach_absolute_time();
  IOSleep(500);
  const uint64_t lines = uint64_t(timing0(0xac) - frame) * gMode.lines + timing0(0xb0) - line;
  gMode.interval = lines ? (mach_absolute_time() - begun) * gMode.lines / lines : 0;
  if (gMode.interval) gMode.hz = uint32_t((24000000 + gMode.interval / 2) / gMode.interval);
  for (gNow = 0; gNow < gInfo.mode_count; ++gNow) {
    const ShengDpTiming &m = gInfo.modes[gNow];
    if (m.h_active == gMode.width && m.v_active == gMode.height && m.h_active + m.h_blank == gMode.total && m.v_active + m.v_blank == gMode.lines && IOMax(m.refresh_hz, gMode.hz) - IOMin(m.refresh_hz, gMode.hz) < 3) break;
  }
  if (gNow == gInfo.mode_count) gNow = gInfo.mode_count = 0;   // set by the firmware, not a mode of the monitor: the only one then
  IOLog("DragonDisplay: %s, %ux%u, %u Hz, lines %u, period %llu\n", gInfo.name, gMode.width, gMode.height, gMode.hz, gMode.lines, gMode.interval);
  return gMode.interval;
}
bool flushPending() { return gDpu[0x15018 / 4] & 3; }

uint64_t lastVblank()
{
  const uint32_t blank = gMode.vsync + gMode.vback + gMode.height;   // first blanking line counted from the sync pulse
  const uint64_t now = mach_absolute_time();
  return now - uint64_t((timing0(0xb0) + gMode.lines - blank) % gMode.lines) * gMode.interval / gMode.lines;
}

__attribute__((noreturn, noinline, used)) void dragonDisplayBackendGuard(unsigned slot, void *object, void *caller)
{
  panic("DragonDisplay: slot %u object %p caller %p", slot, object, caller);
}
}

bool switchMode(unsigned index);
class DragonDisplay : public IOMobileFramebufferLegacy {
  OSDeclareDefaultStructors(DragonDisplay)
  struct Slot { OSObject *surface; IOMemoryDescriptor *memory; uint32_t address; uint64_t used; uint32_t size[2]; Place to; };
  struct SwapInfo { uint32_t swapID, pad; uint64_t words[5]; };
  static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");

  bool logicalPM, connected, transferred, kicking, rekick, armed;
  uint32_t rejected;
  IOPMPowerState pmStates[2];
  IOTimerEventSource *vblankTimer, *fenceTimer;
  uint64_t shownAt, clock;
  struct { uint64_t pages[3]; NativeAdrenoSurfaceFenceInfo asked; bool known; } fences[2];
  uint32_t latchFrame, colorRemapMode;
  const OriginalLegacySwapRequest *fenceFor, *latchRequest;
  const OSObject *pointerShown;                            // only compared: another one may still be drawn
  Slot slots[kSlots];
  int shown, pending;
  static constexpr unsigned kValidatedCap = 16, kSwapInfoRing = 6;
  const OriginalLegacySwapRequest *volatile validated[kValidatedCap];
  SwapInfo swapInfo[kSwapInfoRing];
  unsigned swapInfoRead, swapInfoWrite;

    static bool putNumber(OSDictionary *d, const char *key, uint64_t value, unsigned bits = 32) {
        OSNumber *n = OSNumber::withNumber(value, bits);
        const bool ok = n && d->setObject(key, n);
        OSSafeReleaseNULL(n);
        return ok;
    }
    static bool putString(OSDictionary *d, const char *key, const char *value) {
        OSString *s = OSString::withCString(value);
        const bool ok = s && d->setObject(key, s);
        OSSafeReleaseNULL(s);
        return ok;
    }
    static OSDictionary *makePoint(uint32_t x, uint32_t y) {
        OSDictionary *d = OSDictionary::withCapacity(3);
        if (d && (!putNumber(d, "X", x) || !putNumber(d, "Y", y))) OSSafeReleaseNULL(d);
        return d;
    }
    static bool putPoint(OSDictionary *d, const char *key, uint32_t x, uint32_t y) {
        OSDictionary *v = makePoint(x, y);
        const bool ok = v && d->setObject(key, v);
        OSSafeReleaseNULL(v);
        return ok;
    }

    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if (!request) return false;
        for (unsigned i = 0; i < kValidatedCap; ++i) {
            if (__atomic_load_n(&validated[i], __ATOMIC_ACQUIRE) == request) return true;
        }
        return false;
    }
    void addValidated(const OriginalLegacySwapRequest *request) {
        if (!request || isValidated(request)) return;
        for (unsigned i = 0; i < kValidatedCap; ++i) {
            const OriginalLegacySwapRequest *expected = nullptr;
            if (__atomic_compare_exchange_n(&validated[i], &expected, request, false,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                return;
            }
        }
        __atomic_store_n(&validated[0], request, __ATOMIC_RELEASE);
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {
        if (!request) return;
        for (unsigned i = 0; i < kValidatedCap; ++i) {
            const OriginalLegacySwapRequest *expected = request;
            (void)__atomic_compare_exchange_n(&validated[i], &expected, nullptr, false,
                                              __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
    }
    void clearValidated() {
        for (auto &entry : validated) __atomic_store_n(&entry, nullptr, __ATOMIC_RELEASE);
    }

    // Surface slot; -1 if it could not be mapped.
    int slotFor(OSObject *surface, IOMemoryDescriptor *memory) {
        ++clock;
        int pick = -1;
        for (unsigned i = 0; i < kSlots; ++i) {
            if (slots[i].surface == surface && slots[i].memory == memory) { slots[i].used = clock; return int(i); }
            if (int(i) != shown && int(i) != pending && (pick < 0 || slots[i].used < slots[pick].used)) pick = int(i);
        }
        Slot &slot = slots[pick];
        if (slot.surface) { slot.memory->complete(); slot.memory->release(); slot.surface->release(); }
        slot = {};
        if (memory->prepare() != kIOReturnSuccess) return -1;
        const uint32_t address = mapSlot(unsigned(pick), memory);
        if (!address) { memory->complete(); return -1; }
        surface->retain(); memory->retain();
        slot = {surface, memory, address, clock, {}, {}};
        return pick;
    }

    bool publishMode() {
        OSObject *color = native_legacy_ioav_color(2, 8, 0, 0, 0, 1, false, nullptr, nullptr, nullptr, nullptr);
        OSArray *colors = OSArray::withCapacity(1), *timings = OSArray::withCapacity(SHENG_DP_MAX_MODES);
        OSDictionary *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8), *chromaticity = OSDictionary::withCapacity(3);
        OSDictionary *white = makePoint(20493, 21561), *transport = OSDictionary::withCapacity(2), *source = OSDictionary::withCapacity(6);
        OSDictionary *scaling = OSDictionary::withCapacity(2), *layers = OSDictionary::withCapacity(1);
        bool done = false;
        if (color && colors && timings && attributes && product && chromaticity && white && transport && source && scaling && layers) {
            auto number = [](OSObject *element, uint64_t id, uint32_t score) {   // IOAVElement: number and score
                memcpy(reinterpret_cast<uint8_t *>(element) + 16, &id, 8);
                memcpy(reinterpret_cast<uint8_t *>(element) + 24, &score, 4);
            };
            number(color, kColor, kColor);
            done = colors->setObject(color);
            for (unsigned i = 0; i < IOMax(1u, unsigned(gInfo.mode_count)); ++i) {
                uint32_t t[10] = {gMode.width, gMode.height, gMode.total, gMode.lines, gMode.hsync, gMode.hback, gMode.vsync, gMode.vback, gMode.hz << 16, gMode.total * gMode.lines * gMode.hz};
                if (gInfo.mode_count) timingWords(gInfo.modes[i], t);
                const uint32_t data[20] = {0, t[2], t[0], t[4], t[5], t[2] - t[0] - t[4] - t[5], 0, 1, 0, t[3], t[1], t[6], t[7], t[3] - t[1] - t[6] - t[7], t[8], 0, 0, t[9]};
                OSObject *timing = native_legacy_ioav_timing(data, 2, 4);
                if (!timing) { done = false; break; }
                number(timing, gTiming + i, i == gNow ? 200000 : 1000 - i);
                native_legacy_ioav_timing_colors(timing, colors);
                done = done && timings->setObject(timing);
                timing->release();
            }
            done = done && putString(product, "ManufacturerID", gInfo.valid ? gInfo.mfg : "DPX") && putNumber(product, "ProductID", gInfo.product_id) && putNumber(product, "SerialNumber", gSerial) &&
                putString(product, "ProductName", gInfo.name[0] ? gInfo.name : "DisplayPort") &&
                putPoint(chromaticity, "Red", 41943, 21627) && putPoint(chromaticity, "Green", 19661, 39322) && putPoint(chromaticity, "Blue", 9830, 3932) &&
                putNumber(white, "Gamma", 144179) &&
                attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) && attributes->setObject("ProductAttributes", product) &&
                attributes->setObject("Chromaticity", chromaticity) && attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanTrue) &&
                attributes->setObject("DefaultWhitePoint", white) && attributes->setObject("SupportsStandby", kOSBooleanTrue) &&
                putNumber(attributes, "ContinuousFrequencySupport", 3) &&
                // macOS takes a display without a size for a TV and asks what to show on it at every connection.
                putNumber(attributes, "MaxHorizontalImageSize", gInfo.width_cm) && putNumber(attributes, "MaxVerticalImageSize", gInfo.height_cm) &&
                putNumber(attributes, "NativeFormatHorizontalPixels", gMode.width) && putNumber(attributes, "NativeFormatVerticalPixels", gMode.height) &&
                putNumber(attributes, "PreciseAspectRatio", (uint64_t(gMode.width) << 16) / gMode.height) &&
                putString(transport, "Upstream", "DisplayPort") && putString(transport, "Downstream", "DisplayPort") &&
                putNumber(source, "MaxSrcBufferWidth", 16384) && putNumber(source, "MaxSrcBufferHeight", 16384) &&
                putNumber(source, "MaxSrcRectWidth", 8192) && putNumber(source, "MaxSrcRectTotal", 0) && putNumber(source, "IOMFBMaxCompressedSizeInBytes", 0) &&
                putNumber(scaling, "RGBLayer_MinScaleFraction", 1) && putNumber(scaling, "RGBLayer_MaxScale", 4) && putNumber(layers, "MaxNumLayers", pointerPlane() ? 2 : 1) &&
                (!pointerPlane() || (setProperty("CursorPlane", 1ULL, 32) && setProperty("IOMFBDisableFlip", kOSBooleanTrue))) &&
                setProperty("DisplayAttributes", attributes) && setProperty("Transport", transport) && setProperty("ColorElements", colors) &&
                setProperty("TimingElements", timings) && setProperty("IOMFBMaxSrcPixels", source) && setProperty("IOMFBScalingLimits", scaling) &&
                setProperty("IOMFBNumLayers", layers) && setProperty("SupportRelbufInfoCb", 1ULL, 32) &&
                setProperty("DisplayWidth", gMode.width, 32) && setProperty("DisplayHeight", gMode.height, 32) && setProperty("DPTimingModeId", gTiming + gNow, 32);
        }
        OSSafeReleaseNULL(color); OSSafeReleaseNULL(colors); OSSafeReleaseNULL(timings); OSSafeReleaseNULL(attributes);
        OSSafeReleaseNULL(product); OSSafeReleaseNULL(chromaticity); OSSafeReleaseNULL(white); OSSafeReleaseNULL(transport); OSSafeReleaseNULL(source);
        OSSafeReleaseNULL(scaling); OSSafeReleaseNULL(layers);
        return done;
    }

    // Once per frame, right after blanking: vsync for the clients and completion of the frame shown.
    static void vblankFired(OSObject *owner, IOTimerEventSource *) { static_cast<DragonDisplay *>(owner)->vblank(); }
    void vblank() {
        if (!connected) { armed = false; return; }
        const uint64_t last = lastVblank();
        const void *clients = nullptr;
        memcpy(&clients, reinterpret_cast<const unsigned char *>(this) + kLegacyVsyncClients, sizeof(clients));
        if (last > shownAt + gMode.interval / 2) {
            shownAt = last;
            if (clients) native_legacy_vsync_notify(this, last, mach_continuous_time() - (mach_absolute_time() - last), gMode.interval);
        }
        if (latchRequest && !flushPending() && timing0(0xac) != latchFrame) {
            const OriginalLegacySwapRequest *request = latchRequest;
            latchRequest = nullptr;
            shown = pending;
            pending = -1;
            finish(request);
        }
        if (clients || latchRequest) vblankTimer->wakeAtTime(last + gMode.interval + gMode.interval / 100);
        else armed = false;
    }
    void arm() {
        if (armed || !connected) return;
        armed = true;
        vblankTimer->wakeAtTime(lastVblank() + gMode.interval + gMode.interval / 100);
    }

    // Waits for what draws these surfaces, not for everything sent to the GPU: the next frame may already be there.
    bool gpuWrote(const OriginalLegacySwapRequest *request, OSObject *const (&surfaces)[2]) {
        if (!surfaces[0] && !surfaces[1]) return true;
        const bool first = fenceFor != request;
        bool done = true;
        for (unsigned i = 0; i < 2; ++i) {
            auto &fence = fences[i];
            if (first) {
                fence = {};
                IOMemoryDescriptor *memory = surfaces[i] ? native_legacy_surface_descriptor(surfaces[i]) : nullptr;
                if (memory && memory->getLength() >= PAGE_SIZE && memory->prepare() == kIOReturnSuccess) {
                    const uint64_t bytes = memory->getLength(), at[3] = {0, (bytes / 2) & ~4095ull, (bytes - 4096) & ~4095ull};
                    for (unsigned page = 0; page < 3; ++page) { IOByteCount length; fence.pages[page] = memory->getPhysicalSegment(at[page], &length, kIOMemoryMapperNone); }
                    memory->complete();
                }
            }
            NativeAdrenoSurfaceFenceInfo now;
            if (!surfaces[i]) continue;
            if (!native_adreno_surface_fence(fence.pages[0], fence.pages[1], fence.pages[2], &now)) {
                done = done && now.state != 1;             // busy just now; otherwise no GPU yet
                continue;
            }
            if (!fence.known) { fence.known = true; fence.asked = now; }
            const NativeAdrenoSurfaceFenceInfo &asked = fence.asked;
            if (asked.flags & 1 || now.epoch != asked.epoch) done = done && int32_t(now.retired - asked.submitted) >= 0;
            else for (unsigned ring = 0; ring < 2; ++ring) done = done && (!asked.target[ring] || int32_t(now.done[ring] - asked.target[ring]) >= 0);
        }
        fenceFor = done ? nullptr : request;
        if (!done) fenceTimer->setTimeoutUS(200);
        return done;
    }
    static void fenceFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = static_cast<DragonDisplay *>(owner);
        self->transferred = false;
        self->kickSwapQueue();
    }

    void finish(const OriginalLegacySwapRequest *request) {
        // IOMobileFramebuffer puts a frame with nothing but the pointer before the one already shown, which then cannot be completed.
        const OriginalLegacySwapRequest *queued = pendingSwapRequest();
        while (queued && queued != request) queued = queuedAfter(queued);
        for (const OriginalLegacySwapRequest *before; queued && (before = pendingSwapRequest()) != request && activateOnlyPendingSwap(before);) {
            if (layersUpdated(before) & 2 && !(layersUpdated(request) & 2) && pointerPlane()) {
                pointer(kSecond, gInterface, before);
                memcpy(&pointerShown, reinterpret_cast<const unsigned char *>(before) + kRequestSurfaces + 8, sizeof(pointerShown));
            }
            removeValidated(before);
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        if (activateOnlyPendingSwap(request)) {
            removeValidated(request);
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        transferred = false;
        kickSwapQueue();
    }

    // Unfinished frames are completed as not shown, the pipeline is stopped or shows another mode.
    void drop() {
        vblankTimer->cancelTimeout();
        fenceTimer->cancelTimeout();
        armed = false;
        fenceFor = latchRequest = nullptr;
        for (const OriginalLegacySwapRequest *request; (request = pendingSwapRequest()) && activateOnlyPendingSwap(request);) IOMobileFramebufferLegacy::completeCurrentSwap();
        clearValidated();
        transferred = false;
        shown = pending = -1;
        for (Slot &slot : slots) {
            if (slot.surface) { slot.memory->complete(); slot.memory->release(); slot.surface->release(); }
            slot = {};
        }
    }
    // A monitor appeared or vanished, on the work loop.
    void plug(bool on) {
        if (on == connected) return;
        if (on) {
            char uuid[37];
            snprintf(uuid, sizeof uuid, "7B0D1A5E-%04X-5B4F-8A11-%04X%08X", gInfo.product_id, unsigned(uint8_t(gInfo.mfg[0])) << 8 | uint8_t(gInfo.mfg[1]), gSerial);
            setProperty("IOMFBUUID", uuid);
            installBootDimensions(gMode.width, gMode.height);
            publishMode();
            native_legacy_set_refresh_properties(this);
            connected = true;
            gBlank = false;
        } else {
            connected = false;
            stopPipe(kSecond, gInterface);
            drop();
        }
        OriginalLegacyStateRequest request = {0, on, 0, on, 1, {}};
        applyStateRequest(&request, false);
        native_legacy_hotplug_notify(this, on);
        if (on) arm();
    }

    void showSlot(int index) {
        const Slot &slot = slots[index];
        show(kSecond, slot.size[0], slot.size[1], slot.address, uint32_t(native_legacy_surface_stride(slot.surface)), slot.to);
    }
    void kickOnce() {
        if (!logicalPM || !connected || transferred) return;
        const OriginalLegacySwapRequest *request = pendingSwapRequest();
        if (!request || (!isValidated(request) && !validateSwap(request))) return;   // it may have lost its place in validated[]
        OSObject *surface = nullptr;
        memcpy(&surface, reinterpret_cast<const unsigned char *>(request) + kRequestSurfaces, sizeof(surface));
        transferred = true;
        const bool moved = pointerPlane() && layersUpdated(request) & 2;
        OSObject *arrow = nullptr;
        if (moved) memcpy(&arrow, reinterpret_cast<const unsigned char *>(request) + kRequestSurfaces + 8, sizeof(arrow));
        if (!gpuWrote(request, {surface, arrow != pointerShown ? arrow : nullptr})) return;
        if (moved) { pointer(kSecond, gInterface, request); pointerShown = arrow; }
        if (!surface) { finish(request); return; }
        IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
        const int slot = memory ? slotFor(surface, memory) : -1;
        if (slot < 0) { finish(request); return; }
        latchFrame = timing0(0xac);
        pending = slot;
        latchRequest = request;
        memcpy(slots[slot].size, reinterpret_cast<const unsigned char *>(request) + kRequestRect0 + 8, 8);
        memcpy(&slots[slot].to, reinterpret_cast<const unsigned char *>(request) + kRequestRect1, sizeof(Place));
        showSlot(slot);
        arm();
    }

public:
    bool startHardware() override {
        shown = pending = -1;
        installBootDimensions(gMode.width, gMode.height);
        if (!installDefaultSurface(gMode.width, gMode.height)) return false;
        setProperty("external", kOSBooleanTrue);
        const bool ok = publishMode();
        native_legacy_hotplug_notify(this, 0);
        return ok;
    }

    bool start(IOService *provider) override {
        if (!IOMobileFramebufferLegacy::start(provider)) return false;
        IOWorkLoop *loop = getWorkLoop();
        vblankTimer = IOTimerEventSource::timerEventSource(this, &DragonDisplay::vblankFired);
        fenceTimer = IOTimerEventSource::timerEventSource(this, &DragonDisplay::fenceFired);
        if (!loop || !vblankTimer || !fenceTimer || loop->addEventSource(vblankTimer) != kIOReturnSuccess || loop->addEventSource(fenceTimer) != kIOReturnSuccess) return false;
        pmStates[0].version = pmStates[1].version = 1;
        pmStates[1].capabilityFlags = kIOPMDeviceUsable;
        PMinit();
        logicalPM = initialized;
        if (logicalPM) {
            provider->joinPMtree(this);
            if (registerPowerDriver(this, pmStates, 2) == kIOReturnSuccess) changePowerStateToPriv(1);
        }
        return true;
    }

    void attached(bool on) {
        getWorkLoop()->runAction([](OSObject *owner, void *state, void *, void *, void *) -> IOReturn {
            static_cast<DragonDisplay *>(owner)->plug(state);
            return kIOReturnSuccess;
        }, this, on ? this : nullptr);
    }

    // The pipeline has been started again: the last frame, macOS will not draw it anew.
    void again() {
        getWorkLoop()->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<DragonDisplay *>(owner);
            const int slot = self->pending >= 0 ? self->pending : self->shown;
            if (slot >= 0) self->showSlot(slot);
            return kIOReturnSuccess;
        }, this);
    }

    bool isMainDisplay() override { return false; }
#if defined(NATIVE_LEGACY_PROTECTION_BITS) && NATIVE_LEGACY_PROTECTION_BITS
    uint64_t protectionBits() override { return 0; }
#endif

    bool getRefreshAttributes(uint64_t *words, bool fixed) override {
        if (!IOMobileFramebufferLegacy::getRefreshAttributes(words, fixed) || !words) return false;
        for (unsigned i = 0; i < (fixed ? 4u : 2u); i += 2) { words[i] = (1ull << 32) / gMode.hz; words[i + 1] = gMode.interval; }
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal, IOService *device) override {
        return ordinal > 1 ? kIOReturnUnsupported : IOMobileFramebufferLegacy::setPowerState(ordinal, device);
    }
    IOReturn setDigitalOutMode(uint32_t color, uint32_t timing) override {
        const uint32_t index = timing - gTiming;
        if (color != kColor || index >= IOMax(1u, unsigned(gInfo.mode_count))) return kIOReturnBadArgument;
        if (index == gNow) return kIOReturnSuccess;
        if (!connected || !switchMode(index)) return kIOReturnError;
        drop();
        installBootDimensions(gMode.width, gMode.height);
        native_legacy_set_refresh_properties(this);
        setProperty("DisplayWidth", gMode.width, 32); setProperty("DisplayHeight", gMode.height, 32); setProperty("DPTimingModeId", timing, 32);
        arm();
        return kIOReturnSuccess;
    }

    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        const auto *bytes = reinterpret_cast<const unsigned char *>(request);
        auto word = [&](unsigned off) { uint32_t v = 0; memcpy(&v, bytes + off, 4); return v; };
        const uint32_t width = gMode.width, height = gMode.height, judged = pointerPlane() ? ~2u : ~0u,   // pointer() looks at layer 1 itself
            updated = word(kRequestMasks) & judged, disabled = word(kRequestMasks + 4) & judged, background = word(kRequestMasks + 8);
        OSObject *surfaces[4] = {};
        memcpy(surfaces, bytes + kRequestSurfaces, sizeof(surfaces));
        if (pointerPlane()) surfaces[1] = nullptr;
        bool ok = logicalPM && connected && !surfaces[1] && !surfaces[2] && !surfaces[3] && word(kRequestDims) == width && word(kRequestDims + 4) == height;
        for (unsigned off = kRequestOptions; off <= kRequestOptions + 8; off += 4) ok = ok && word(off) == 0;
        if (OSObject *surface = surfaces[0]; ok && surface) {
            const uint32_t across = word(kRequestRect0 + 8), down = word(kRequestRect0 + 12);   // of the picture, from its corner
            Place to;
            memcpy(&to, bytes + kRequestRect1, sizeof(to));
            ok = ok && !word(kRequestRect0) && !word(kRequestRect0 + 4) && across && down && !((across | to.width) & 1) && to.width <= width && to.height <= height &&
                to.x * 2 + to.width == width && to.y + to.height <= height && across <= to.width && down <= to.height && to.width <= across * 4 && to.height <= down * 4;
            ok = ok && surface->metaCast("IOSurface") && native_legacy_single_layer_state(updated, disabled, background);
            IOMemoryDescriptor *memory = ok ? native_legacy_surface_descriptor(surface) : nullptr;
            const uint32_t format = ok ? native_legacy_surface_format(surface) : 0, planes = ok ? native_legacy_surface_planes(surface) : 0;
            ok = ok && memory && ((format == 0x42475241 && !planes) || (format == 0x26424741 && planes <= 1)) &&   // BGRA, &BGA
                native_legacy_surface_width(surface) >= across && native_legacy_surface_height(surface) >= down &&
                native_legacy_surface_bounds_bpp(across, down, 4, native_legacy_surface_stride(surface), native_legacy_surface_allocation(surface), memory->getLength());
        } else if (ok) {
            ok = native_legacy_blank_state(updated, disabled, background) || (pointerPlane() && !(updated & 0x7fffffff)) ||   // nothing but the pointer
                (!((updated | disabled) & ~0x8000000fu) && !(updated & ~disabled) && updated >> 31 && background);
        }
        if (ok) {
            addValidated(request);
            if (surfaces[0]) gBlank = false;
            else if (native_legacy_blank_state(updated, disabled, background) && !(background & 0xffffff)) gBlank = true;
        } else {
            removeValidated(request);
            if (rejected++ < 8) IOLog("DragonDisplay: frame rejected: %x %x %x, %ux%u, %ux%u to %ux%u at %u,%u, format %x, planes %u\n", updated, disabled, background, word(kRequestDims), word(kRequestDims + 4),
                word(kRequestRect0 + 8), word(kRequestRect0 + 12), word(kRequestRect1 + 8), word(kRequestRect1 + 12), word(kRequestRect1), word(kRequestRect1 + 4),
                surfaces[0] ? native_legacy_surface_format(surfaces[0]) : 0, surfaces[0] ? native_legacy_surface_planes(surfaces[0]) : 0);
        }
        return ok;
    }

    void kickSwapQueue() override {
        arm();
        if (kicking) { rekick = true; return; }
        kicking = true;
        do { rekick = false; kickOnce(); } while (rekick && !transferred);
        kicking = false;
    }
    bool cancelSwapsAfterTimeout() override {
        fenceTimer->cancelTimeout();
        fenceFor = latchRequest = nullptr;
        pending = -1;
        clearValidated();
        transferred = false;
        return false;
    }

    IOReturn collectCompletionReports(uint32_t swapID, void *, uint32_t *, uint32_t) override {
        auto self = reinterpret_cast<unsigned char *>(this);
        const unsigned char *swap = nullptr;
        memcpy(&swap, self + kLegacyCurrentSwap, sizeof(swap));
        uint32_t dropped = 0;
        if (swap) memcpy(&dropped, swap + kRequestDropReasons, 4);
        if (!swap || dropped) return kIOReturnUnsupported;
        const uint64_t shownTs = shownAt;
        memcpy(self + kLegacySwapInfoTime, &shownTs, sizeof(shownTs));
        if (swapID) {
            (void)native_legacy_relbufinfo_notify_dispatch(this, swapID, shownTs, shownTs);
        }
        SwapInfo &info = swapInfo[swapInfoWrite];
        info = {};
        info.swapID = swapID;
        memcpy(&info.words[0], self + kLegacySwapInfoTime, 8);
        memcpy(&info.words[2], swap + kRequestSwapInfoA, 8);
        uint32_t second = 0;
        memcpy(&second, swap + kRequestSwapInfoB, 4);
        info.words[3] = second;
        uint16_t held = 0;
        memcpy(&held, self + kLegacySwapInfoHeld, 2);
        if (held) {
            const unsigned next = (swapInfoWrite + 1u) % kSwapInfoRing;
            if (next == swapInfoRead) swapInfoRead = (swapInfoRead + 1u) % kSwapInfoRing;
            swapInfoWrite = next;
            return kIOReturnSuccess;
        }
        for (; swapInfoRead != swapInfoWrite; swapInfoRead = (swapInfoRead + 1) % kSwapInfoRing) {
            native_legacy_swap_info_dispatch(this, &swapInfo[swapInfoRead]);
        }
        native_legacy_swap_info_dispatch(this, &info);
        return kIOReturnSuccess;
    }

    IOReturn doSwapInfoNotify(void *request, const void *blob) override {
        auto r = static_cast<unsigned char *>(request);
        auto info = static_cast<const SwapInfo *>(blob);
        uint32_t mask = 0;
        memcpy(&mask, r + kNotifyMask, 4);
        uint64_t last = 0;
        memcpy(&last, r + kNotifyLastTime, 8);
        io_user_reference_t args[12] = {mask, info->swapID};
        unsigned count = 2;
        for (unsigned word = 0; word < 5u; ++word) {
            if (!((mask >> word) & 1u)) continue;
            const uint64_t value = (word == 1u)
                ? ((last && info->words[0] >= last) ? (info->words[0] - last) : 0ull)
                : info->words[word];
            const unsigned need = (mask >> 31) ? 2u : 1u;
            if (count + need > 12u) continue;
            if (need == 2u) {
                args[count++] = static_cast<uint32_t>(value);
                args[count++] = value >> 32;
            } else {
                args[count++] = value;
            }
        }
        if (info->words[0]) memcpy(r + kNotifyLastTime, &info->words[0], 8);
        return dragonDisplaySendAsyncResult(reinterpret_cast<io_user_reference_t *>(r + kNotifyAsyncReference),
                                       kIOReturnSuccess, args, count, kIOUserNotifyOptionCanDrop);
    }

    IOReturn setNotifyTagMaskGated(uint32_t type, void *request, uint32_t mask) override {
        if (type != 3u) return kIOReturnBadArgument;
        memcpy(static_cast<unsigned char *>(request) + kNotifyMask, &mask, 4);
        return kIOReturnSuccess;
    }

    IOReturn getDotPitch(uint32_t *pitch) override {
        if (!pitch) return kIOReturnBadArgument;
        *pitch = gInfo.width_cm ? (gMode.width * 254 / gInfo.width_cm + 50) / 100 : 96;
        return kIOReturnSuccess;
    }

    IOReturn supportedFrameInfo(uint32_t, uint32_t *count, char *key, uint32_t *mask) override {
        if (!count || !key || !mask) return kIOReturnBadArgument;
        *count = 0;
        *mask = 0;
        bzero(key, 64);
        return kIOReturnUnsupported;
    }

    bool finfoSupportIOSharedQueue() override { return false; }
    IOReturn factoryPortal(void *, task_t) override { return kIOReturnUnsupported; }
    IOReturn executeFactoryConfigurations() override { return kIOReturnUnsupported; }
    IOReturn setFrameInfoNotificationState(void *request, bool enable) override {
        if (!enable && request) {
            auto *r = static_cast<unsigned char *>(request);
            const uint32_t zeroMask = 0;
            const uint64_t zeroTime = 0;
            memcpy(r + kNotifyMask, &zeroMask, 4);
            memcpy(r + kNotifyLastTime, &zeroTime, 8);
        }
        return kIOReturnSuccess;
    }
    IOReturn notifyCrcReady(uint32_t) override { return kIOReturnSuccess; }
    IOReturn setDisplayDevice(uint32_t) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(void *) override { return kIOReturnSuccess; }
    IOReturn setColorRemapMode(uint32_t mode) override { colorRemapMode = mode; return kIOReturnSuccess; }
    IOReturn getColorRemapMode(uint32_t *mode) override {
        if (!mode) return kIOReturnBadArgument;
        *mode = colorRemapMode;
        return kIOReturnSuccess;
    }
    IOReturn swapSetColorMatrix(void *, uint32_t, uint32_t) override { return kIOReturnSuccess; }

#define LEAF(n) __attribute__((noreturn, noinline)) void opaque##n() override { dragonDisplayBackendGuard(n, this, __builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};

OSDefineMetaClassAndStructors(DragonDisplay, IOMobileFramebufferLegacy)


// ---- Plug and unplug: messages from the firmware of ADSP ----
namespace {
struct Port { bool changed, display, attention; uint8_t reverse, lanes, detail; } gPorts[3];
IOLock *gLock;
ShengAdspChannel *gChannel;

void request(uint32_t command, uint32_t port)
{
  const uint32_t message[6] = {0x800c, 1, 0x15, command, port, 0};
  sheng_adsp_send(gChannel, message, sizeof message);
}
void channelState(void *, int up) { if (up) request(0x10, 0); }   // enable notifications
void channelReceive(void *, const uint8_t *data, uint32_t length)
{
  ShengDpAltmodeEvent event;
  int four = 0, reverse = 0;
  if (sheng_dp_altmode_decode(data, length, &event) != SHENG_DP_ALT_NOTIFY || event.port_idx >= 3) return;
  const bool active = sheng_dp_altmode_is_dp_active(&event, &four, &reverse);
  IOLockLock(gLock);
  gPorts[event.port_idx] = {true, active && event.hpd_state, event.hpd_irq != 0, uint8_t(reverse), uint8_t(four ? 4 : 2), event.mux_ctrl};
  IOLockWakeup(gLock, gPorts, true);
  IOLockUnlock(gLock);
}

void choose(unsigned connector) { gInterface = connector * 4; dragon_dp_select(connector); }
bool linkUp(const Port &port)
{
  ShengDpTiming timing = {};
  if (!dragon_dp_connect(port.reverse, port.lanes, &gInfo, &gSerial, &timing)) return false;
  startPipe(kSecond, gInterface, timing);
  if (!dragon_dp_video()) return false;
  gTiming += 32;
  return readMode();
}
Port gPort;                                                // the one the monitor is on
bool relink(ShengDpTiming timing)                          // the same monitor in this mode; zeros: in the only one
{
  ShengDpEdidInfo info;
  uint32_t serial;
  const ShengDpTiming wanted = timing;
  stopPipe(kSecond, gInterface);
  if (!dragon_dp_connect(gPort.reverse, gPort.lanes, &info, &serial, &timing) || serial != gSerial) return false;
  if (wanted.h_active ? memcmp(&timing, &wanted, sizeof timing) != 0 : timing.h_active != gMode.width || timing.v_active != gMode.height) return false;
  startPipe(kSecond, gInterface, timing);
  return dragon_dp_video();
}
void reconnect()                                           // watch() starts from the beginning
{
  IOLockLock(gLock);
  gPorts[gInterface / 4] = gPort;
  gPorts[gInterface / 4].changed = true;
  IOLockWakeup(gLock, gPorts, true);
  IOLockUnlock(gLock);
}

// ---- HDMI: the main screen, INTF 6 ----
constexpr unsigned kHdmi = 6;
struct Screen { ShengDpEdidInfo info; uint32_t serial; unsigned now; uint64_t base, bytes; IOBufferMemoryDescriptor *memory; bool dark; } gScreen;
IOLock *gLinkLock;                                         // DragonDp.cpp works with one port at a time

// The planes read the surfaces of WindowServer, as on USB-C; with the boot argument hdmi-direct=0, a copy in the memory of the screen.
// NativeLegacyDisplay.cpp maps and presents them; here they are kept from a pipeline that is being set up.
struct Direct { IOLock *lock; bool up; uint32_t boot, bootStride, address, stride, width, height; } gDirect;
void directShow() { show(kMain, gDirect.width, gDirect.height, gDirect.address ? gDirect.address : gDirect.boot, gDirect.address ? gDirect.stride : gDirect.bootStride, {0, 0, gDirect.width, gDirect.height}); }
void directDown()
{
  if (!gDirect.lock) return;
  IOLockLock(gDirect.lock);
  gDirect.up = false;
  IOLockUnlock(gDirect.lock);
}
bool directPresent(void *, const native_dpu::LayerDesc *layer, uint32_t, bool, uint64_t *)
{
  IOLockLock(gDirect.lock);
  gDirect.address = layer->surface.pages ? layer->iova : 0;   // without pages it is the memory of the screen
  gDirect.stride = layer->stride;
  if (gDirect.up) directShow();
  IOLockUnlock(gDirect.lock);
  return true;                                             // the other way out is the pipeline of USB-C
}
bool directLatched(void *, uint64_t *) { return !gDirect.up || !(gDpu[(kMain.control + 0x18) / 4] & 3 << kMain.planeBit); }
bool directStart(void *, uint32_t width, uint32_t height, uint32_t)
{
  PE_Video video = {};
  if (PE_current_console(&video) || !gDpu) return false;
  gDirect = {gDirect.lock, (timer(kHdmi, 0) & 1) != 0, uint32_t(video.v_baseAddr), uint32_t(video.v_rowBytes), 0, 0, width, height};
  return true;
}
const NativeDpuBackendOps kDirectOps = {.abiVersion = native_dpu::kBackendAbiVersionV2, .structSize = sizeof(NativeDpuBackendOps), .name = "DragonDisplay",
                                        .start = directStart, .present = directPresent, .pollLatched = directLatched};

// Brings up the link and the pipeline in the wanted mode, or in the best one if the monitor does not have it.
IOMemoryMap *screenUp(ShengDpTiming mode, Screen *to, PE_Video *video)
{
  dragon_scan_set(0, 0, 0);
  directDown();
  stopPipe(kMain, kHdmi);
  dragon_dp_down(false);
  if (!dragon_dp_connect(false, 4, &to->info, &to->serial, &mode)) return nullptr;
  const uint32_t stride = (mode.h_active * 4 + 255) & ~255u;
  const uint64_t bytes = uint64_t(stride) * mode.v_active;
  const ShengDpTiming &old = gScreen.info.modes[gScreen.now];
  const bool same = gScreen.info.mode_count && old.h_active == mode.h_active && old.v_active == mode.v_active;   // macOS will not draw it again
  uint32_t address = uint32_t(to->base);
  IOMemoryDescriptor *memory = nullptr;
  if (bytes <= to->bytes) memory = IODeviceMemory::withRange(to->base, bytes);
  else {                                                   // more than the firmware has set aside
    IOBufferMemoryDescriptor *own = same && gScreen.memory ? gScreen.memory : IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMapInhibitCache), bytes, 16384);
    if (own && ((own != gScreen.memory && own->prepare() != kIOReturnSuccess) || !(address = mapSlot(kSlots, own)))) {
      if (own != gScreen.memory) own->release();
      return nullptr;
    }
    if (own) own->retain();
    if (own != gScreen.memory) {
      if (gScreen.memory) { gScreen.memory->complete(); gScreen.memory->release(); }
      gScreen.memory = own;
    }
    memory = own;
  }
  IOMemoryMap *mapped = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(memory);
  if (!mapped) return nullptr;
  auto *pixels = reinterpret_cast<volatile uint64_t *>(mapped->getVirtualAddress());
  for (uint64_t i = 0; !same && i < bytes / 8; ++i) pixels[i] = 0;
  *video = {};
  video->v_baseAddr = mapped->getPhysicalAddress(); video->v_rowBytes = stride; video->v_width = mode.h_active; video->v_height = mode.v_active;
  video->v_depth = 32; video->v_display = 1;
  startPipe(kMain, kHdmi, mode);
  if (!dragon_dp_video()) { mapped->release(); return nullptr; }
  if (gDirect.lock) IOLockLock(gDirect.lock);
  gDirect = {gDirect.lock, true, address, stride, same ? gDirect.address : 0, gDirect.stride, mode.h_active, mode.v_active};
  directShow();
  if (gDirect.lock) IOLockUnlock(gDirect.lock);
  const uint32_t across = mode.h_active + mode.h_blank, down = mode.v_active + mode.v_blank;
  dragon_scan_set(down, mode.v_blank - mode.v_front_porch, uint64_t(across) * down * 24000 / mode.pixel_clock_khz);
  to->now = unsigned(IOMax(0, sheng_dp_find_mode(to->info.modes, to->info.mode_count, &mode)));
  IOLog("DragonDisplay: HDMI %s, %ux%u, %u Hz\n", to->info.name, mode.h_active, mode.v_active, mode.refresh_hz);
  return mapped;
}

// What the firmware has brought up.
void screenFound(IOService *display)
{
  PE_Video video = {};
  if (PE_current_console(&video) || !video.v_baseAddr) return;
  gScreen.base = video.v_baseAddr; gScreen.bytes = video.v_rowBytes * video.v_height;
  dragon_dp_select(2);
  if (dragon_dp_live() && dragon_dp_describe(&gScreen.info, &gScreen.serial)) {
    const uint32_t line = timer(kHdmi, 8) >> 16, frame = line ? timer(kHdmi, 0xc) / line : 0;
    unsigned now = gScreen.info.mode_count;
    for (unsigned i = 0; i < gScreen.info.mode_count; ++i) {
      const ShengDpTiming &m = gScreen.info.modes[i];
      if (m.h_active == video.v_width && m.v_active == video.v_height && m.h_active + m.h_blank == line * 2 && uint32_t(m.v_active + m.v_blank) == frame && (now == gScreen.info.mode_count || m.refresh_hz == 60)) now = i;
    }
    IOLog("DragonDisplay: HDMI %s, %u modes, now %u\n", gScreen.info.name, gScreen.info.mode_count, now);
    if (now == gScreen.info.mode_count) gScreen.info.mode_count = 0;   // not a mode of the monitor: it stays as it is until the next one
    else { gScreen.now = now; native_legacy_new_screen(display, nullptr, nullptr, now); }
  }
  (void)dragon_dp_hotplug();
  dragon_dp_select(gInterface / 4);
}

bool gGone;                                                // no monitor on HDMI
extern "C" { volatile uint32_t dragon_monitors; }           // for the list of sound outputs: 1 HDMI, 2 USB-C; a sleeping monitor counts
// Called several times a second.
void screenWatch(IOService *display)
{
  static unsigned hold, tries, looks, off;
  if (!gScreen.base) return;
  // A black picture keeps the backlight of a monitor on, only the loss of the signal lets it sleep.
  // Not at once: macOS also blanks the screen for a moment when it changes the mode.
  if (screenOff()) {
    if (off < 5 && ++off == 5 && !gGone && !gScreen.dark) {
      IOLockLock(gLinkLock);
      dragon_dp_select(2);
      dragon_scan_set(0, 0, 0);
      dragon_dp_sleep();
      directDown();
      stopPipe(kMain, kHdmi);
      dragon_dp_down(false);
      dragon_dp_select(gInterface / 4);
      IOLockUnlock(gLinkLock);
      gScreen.dark = true;
    }
    if (off == 5) return;
  } else off = 0;
  IOLockLock(gLinkLock);
  dragon_dp_select(2);
  const unsigned state = dragon_dp_hotplug();
  IOMemoryMap *mapped = nullptr;
  PE_Video video;
  bool other = false;
  if (state != 1) gGone = true;
  else if (hold) --hold;
  else if (gGone || gScreen.dark) {                         // quiet since the last look
    static Screen next;
    next = gScreen;
    const bool known = dragon_dp_describe(&next.info, &next.serial);
    // A converter that could not read the EDID in time offers its own, CH7218, and never looks again. The monitor gets time to start first.
    if (!known && looks < 10) ++looks;                     // just powered on, it answers in a second
    else if ((!known || !strcmp(next.info.mfg, "CHR")) && tries < 4) {
      if (tries++) dragon_dp_bridge_reset();
      hold = tries > 1 ? 6 : 12;
    } else {
      other = memcmp(&next.info, &gScreen.info, sizeof next.info) || next.serial != gScreen.serial;
      tries = looks = 0;
      gGone = false;
      if (other || gScreen.dark || !dragon_dp_good()) {
        ShengDpTiming mode = {};
        if (!other) mode = gScreen.info.modes[gScreen.now];
        mapped = screenUp(mode, &next, &video);
        next.dark = !mapped; next.memory = gScreen.memory;
        if (mapped) gScreen = next;
        else { gScreen.dark = true; hold = 6; }
      }
    }
  }
  dragon_dp_select(gInterface / 4);
  IOLockUnlock(gLinkLock);
  if (mapped && other) { native_legacy_new_screen(display, mapped, &video, gScreen.now); gPlugged = true; }
  else OSSafeReleaseNULL(mapped);                          // the same memory and mode
}

// Without a monitor the screen of HDMI stays as it was, so windows do not move. Not next to a USB-C display: they would be out of sight.
void screenPlug(IOService *display, bool on)
{
  if (on == gPlugged) return;
  if (on) native_legacy_panel_off = 0;                     // it was blanked when it went away
  gPlugged = on;
  IOLog("DragonDisplay: HDMI %s\n", on ? "shown to macOS" : "hidden, no monitor");
  display->getWorkLoop()->runAction([](OSObject *owner, void *state, void *, void *, void *) -> IOReturn {
    native_legacy_hotplug_notify(owner, state != nullptr);
    return kIOReturnSuccess;
  }, display, on ? display : nullptr);
}

// There is one external display: it goes to the port where a monitor appeared first; the other waits until the first is released.
void watch(IOService *primary, DragonDisplay *display, bool up)
{
  unsigned off = 0;                                        // like in screenWatch()
  for (;;) {
    screenWatch(primary);
    screenPlug(primary, !up || !gGone);
    dragon_monitors = !gGone | up << 1;
    if (screenOff()) {
      if (off < 5 && ++off == 5 && up) {
        IOLockLock(gLinkLock);
        dragon_dp_sleep();
        IOLockUnlock(gLinkLock);
      }
    } else {
      if (off == 5 && up) {
        IOLockLock(gLinkLock);
        ShengDpTiming timing = {};
        if (gInfo.mode_count) timing = gInfo.modes[gNow];
        const bool good = relink(timing);
        IOLockUnlock(gLinkLock);
        if (good) display->again();
        else reconnect();                                  // another monitor, or none
      }
      off = 0;
    }
    IOLockLock(gLock);
    if (!gPorts[0].changed && !gPorts[1].changed && !gPorts[2].changed) {
      uint64_t soon;
      clock_interval_to_deadline(300, kMillisecondScale, &soon);
      IOLockSleepDeadline(gLock, gPorts, soon, THREAD_UNINT);
    }
    Port ports[3];
    memcpy(ports, gPorts, sizeof ports);
    for (Port &port : gPorts) port.changed = false;
    IOLockUnlock(gLock);
    for (unsigned i = 0; i < 3; ++i) {
      const Port &port = ports[i];
      if (!port.changed) continue;
      if (up && i == gInterface / 4) { if (port.detail) gPort = port; if (off == 5 && port.detail & 2) continue; }   // a sleeping monitor may drop HPD
      IOLog("DragonDisplay: USB-C %u: mode %u, display %u, lanes %u, reversed %u, interrupt %u\n", i, port.detail, port.display, port.lanes, port.reverse, port.attention);
      if (i < 2 && (!up || i == gInterface / 4)) {
        if (!up) choose(i);
        bool good = up && port.display;
        IOLockLock(gLinkLock);
        for (unsigned n = 0; good && !(good = dragon_dp_good()) && n < 4; ++n) { IOSleep(50); good = true; }
        IOLockUnlock(gLinkLock);
        if (up && !good) {
          display->attached(false);
          IOLockLock(gLinkLock);
          dragon_dp_down(!port.display);
          IOLockUnlock(gLinkLock);
          up = false;
          IOLockLock(gLock);
          if (gPorts[!i].display) gPorts[!i].changed = true;
          IOLockUnlock(gLock);
        }
        // A sleeping monitor does not raise HPD until it is addressed over AUX: make one attempt without it.
        const unsigned tries = port.display ? 3 : port.detail & 2 ? 2 : 0;
        for (unsigned n = !port.display; !up && n < tries && !gPorts[i].changed; ++n) {
          for (unsigned step = 0; n && step < 10 && !gPorts[i].changed; ++step) IOSleep(100);
          if (gPorts[i].changed) break;
          IOLockLock(gLinkLock);
          if ((up = linkUp(port))) gPort = port;
          if (!up) { stopPipe(kSecond, gInterface); dragon_dp_down(false); }
          IOLockUnlock(gLinkLock);
          if (up) display->attached(true);
        }
      }
      request(0x11, i);
    }
  }
}
}

extern "C" {
volatile uint32_t native_ufs_dpu_state;                    // the top bit offers the display controller to NativeLegacyDisplay.cpp
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *physical, unsigned count)
{
  if (slot >= kAllSlots - kHdmiSlot || count > kSlotPages) return 0;
  slot += kHdmiSlot;
  uint64_t *pages = gPages + slot * kSlotPages;
  for (unsigned i = 0; i < kSlotPages; ++i) pages[i] = i < count ? physical[i] | 3ull << 10 | 3ull << 8 | 1ull << 6 | 3 : 0;
  clean(pages, kSlotPages * 8);
  return dragon_smmu_stream(0, gTablePhysical) ? kIova + slot * kSlotPages * 4096 : 0;
}
}
extern "C" unsigned native_legacy_refresh_hz(void) { return gScreen.info.mode_count ? gScreen.info.modes[gScreen.now].refresh_hz : 60; }
extern "C" unsigned dragon_screen_mode(unsigned index, uint32_t timing[10])
{
  if (index < gScreen.info.mode_count) {
    timingWords(gScreen.info.modes[index], timing);
  }
  return gScreen.info.mode_count;
}
extern "C" IOMemoryMap *dragon_screen_set(unsigned index, PE_Video *video)
{
  IOLockLock(gLinkLock);
  dragon_dp_select(2);
  static Screen next;
  next = gScreen;
  IOMemoryMap *mapped = screenUp(gScreen.info.modes[index], &next, video);
  gScreen.dark = !mapped;                                  // screenWatch() brings it back
  if (mapped) gScreen.now = index;
  dragon_dp_select(gInterface / 4);
  IOLockUnlock(gLinkLock);
  return mapped;
}

extern "C" void dragon_pointer(const OriginalLegacySwapRequest *request) { pointer(kMain, kHdmi, request); }

bool switchMode(unsigned index)
{
  IOLockLock(gLinkLock);
  dragon_dp_down(false);
  const bool good = relink(gInfo.modes[index]) && readMode();
  IOLockUnlock(gLinkLock);
  if (!good) reconnect();
  return good;
}
static DragonDisplay *gDisplay;
static bool gUp;
// macOS numbers displays from the last one registered, and the login screen needs the first to be on: this one goes in before HDMI.
extern "C" void dragon_display_start(void)
{
  gDpu = map(0xae01000, 0x90000);
  uint64_t pagesPhysical = 0;
  gTable = allocate(16384, &gTablePhysical);
  gPages = allocate(kAllSlots * kSlotPages * 8, &pagesPhysical);
  void *handle = gDpu && gTable && gPages && dragon_dp_map() ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
  if (!handle) return;
  uint32_t direct = 1;
  PE_parse_boot_argn("hdmi-direct", &direct, sizeof direct);
  if (direct && (gDirect.lock = IOLockAlloc()) && !native_dpu_register_backend(&kDirectOps)) native_ufs_dpu_state = 1u << 31;
  bool live = false;                                       // the firmware already drives the external monitor through CTL 0
  for (unsigned i = 0; i < 2 && !live; ++i) { choose(i); live = dragon_dp_live() && timing0(0) & 1 && gDpu[0x150f4 / 4] == 1u << gInterface; }
  if (live) dragon_dp_describe(&gInfo, &gSerial);
  gUp = live && readMode();
  for (uint64_t i = 2; i < 64; ++i) gTable[i] = i << 30 | 3ull << 10 | 3ull << 8 | 1ull << 6 | 1;   // the UEFI buffer, mapped one to one
  gTable[1] = (gTablePhysical + 4096) | 3;
  for (unsigned i = 0; i < kAllSlots * kSlotPages / 512; ++i) gTable[512 + i] = (pagesPhysical + i * 4096) | 3;
  clean(gTable, 16384);
  dragon_display_init();
  IOService *parent = IOService::getResourceService();
  IORegistryEntry *tree = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
  IOService *nub = OSMetaClass::postModLoad(handle) == kOSReturnSuccess ? new IOService : nullptr;
  DragonDisplay *display = nub ? new DragonDisplay : nullptr;
  const char type[] = "ext-display-subsystem";
  SInt32 score = 0;
  bool ok = display && tree && dragon_smmu_stream(0x04021000, gTablePhysical) && nub->init() && display->init() && nub->attach(parent) && nub->start(parent);
  if (ok) {
    nub->setName("DragonFramebuffer");
    nub->setProperty("device_type", const_cast<char *>(type), sizeof type);
    nub->setProperty("external", kOSBooleanTrue);
    nub->setName("dispext1", gIODTPlane);
    ok = nub->attachToParent(tree, gIODTPlane) && display->probe(nub, &score) == display && display->attach(nub) && display->start(nub);
  }
  if (ok) gDisplay = display;
  IOLog("DragonDisplay: %s, monitor %s\n", ok ? "second display published" : "not started", gUp ? "connected" : "not connected");
}

static void startDisplay(void *, wait_result_t)
{
  OSDictionary *matching = IOService::serviceMatching("NativeLegacyDisplay");
  IOService *primary = IOService::waitForMatchingService(matching, 60ull * NSEC_PER_SEC);
  OSSafeReleaseNULL(matching);
  if (primary && gDisplay) {
    screenFound(primary);
    if (gUp) gDisplay->attached(true);
    watch(primary, gDisplay, gUp);
  }
  thread_terminate(current_thread());
}

extern "C" void dragon_display_probe(void)
{
  static const ShengAdspClient client = {channelState, channelReceive};
  // before the ADSP starts: it opens the channel, and only once
  gLock = IOLockAlloc();
  gLinkLock = IOLockAlloc();
  gChannel = sheng_adsp_channel("PMIC_RTR_ADSP_APPS", 512, 5, 0, &client, nullptr);
  thread_t thread = nullptr;
  if (kernel_thread_start(startDisplay, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
