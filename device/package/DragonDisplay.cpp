// SPDX-License-Identifier: BSD-2-Clause-Patent
// The modes of the HDMI monitor (its frames are copied by NativeLegacyDisplay.cpp), see the end of the file, and the
// second display: DisplayPort on a USB-C port, pipeline CTL 0, VIG 0 and 1, LM 0 and 1, INTF 0 or 4 (by port). If a monitor is connected at power-on, it is
// brought up by UEFI, and here it is only switched to WindowServer surfaces without copying. Hot plug and unplug are reported by
// the ADSP firmware (channel PMIC_RTR_ADSP_APPS), the link is brought up by DragonDp.cpp, the pipeline by startPipe().
// The pointer on HDMI is a plane of its own, dragon_pointer(): moving it does not make WindowServer draw the desktop again.
// The display class comes from ShengExternalDisplay.cpp (UniXNU-sheng, 82b9ecf): one mode, no UBWC and no resolution change.
#include "DragonDp.h"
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
bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *detail);
extern volatile uint32_t native_legacy_panel_off;           // macOS turned the display off
}
IOReturn dragonDisplaySendAsyncResult(io_user_reference_t *reference, IOReturn result, io_user_reference_t *args, UInt32 count, IOOptionBits options)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");

namespace {
constexpr uint32_t kColor = 200;                            // number of the only color mode
constexpr unsigned kSlots = 4, kSlotPages = 16384;         // surfaces up to 64 MiB at addresses 1-2 GiB, two slots more for HDMI: screen and pointer
constexpr uint32_t kIova = 0x40000000;

volatile uint32_t *gDpu;                                   // 0xae01000
uint64_t *gTable, *gPages;                                 // levels 1 and 2 in one 16 KiB page, level 3
uint64_t gTablePhysical;
struct Mode { uint32_t width, height, total, lines, hsync, hback, vsync, vback, hz; uint64_t interval; } gMode = {1920, 1080, 2200, 1125, 44, 236, 5, 40, 60, 400000};
uint32_t gTiming = 2000;                                   // number of the only timing, new for every mode
ShengDpEdidInfo gInfo;
uint32_t gSerial;

volatile uint32_t *map(uint64_t physical, uint32_t bytes)
{
  IODeviceMemory *range = IODeviceMemory::withRange(physical, bytes);
  IOMemoryMap *mapped = range ? range->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(range);
  return mapped ? reinterpret_cast<volatile uint32_t *>(mapped->getVirtualAddress()) : nullptr;
}
unsigned gInterface;                                       // INTF 0 or 4: USB-C port 0 or 1
// A pipeline draws the screen as two halves.
const struct Pipe { uint32_t planes, mixers, merge, control, layers[2][2], pingpong, planeBit, fetch, mixerBits, mergeBit; }
  kSecond = {0x4000, 0x44000, 0x4e004, 0x15000, {{0, 0x1000005}, {4, 0x1000028}}, 0, 0, 16, 3 << 6, 1},              // VIG 0, 1, LM 0, 1, CTL 0
  kMain = {0x24000, 0x48000, 0x50004, 0x19000, {{0x10, 0x1140000}, {0x24, 0x1a00000}}, 4, 11, 0, 1 << 10 | 1 << 20, 4};   // DMA 0, 1, LM 4, 5, CTL 4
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
      pages[count++] = physical | 1ull << 10 | 3ull << 8 | 1ull << 6 | 3;
    }
  }
  bzero(pages + count, (kSlotPages - count) * 8);
  clean(pages, kSlotPages * 8);
  return dragon_smmu_stream(0, gTablePhysical) ? kIova + slot * kSlotPages * 4096 : 0;   // flush of the TLB
}

// The UEFI pipeline scales 1920x1080 with two planes, half a screen each; here they show the surface pixel for pixel.
void show(const Pipe &pipe, uint32_t width, uint32_t height, uint32_t address, uint32_t stride)
{
  const uint32_t half = width / 2, size = height << 16 | half;
  for (unsigned i = 0; i < 2; ++i) {
    volatile uint32_t *plane = gDpu + (pipe.planes + i * 0x2000) / 4;
    plane[0] = size; plane[8 / 4] = i * half;
    for (uint32_t at = 0x108; at <= 0x128; at += 0x10) plane[at / 4] = size;
    if (&pipe == &kSecond) plane[0xa04 / 4] = 0;           // no scaling; the planes of HDMI cannot scale
    plane[0x30 / 4] = 0x237ff;
    plane[0x14 / 4] = address; plane[0x24 / 4] = stride;
  }
  __asm__ volatile("dsb sy" ::: "memory");
  gDpu[(pipe.control + 0x18) / 4] = 3 << pipe.planeBit;    // CTL_FLUSH: both planes, from the next blanking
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
  const uint32_t control[][2] = {{pipe.layers[0][0], pipe.layers[0][1]}, {pipe.layers[1][0], pipe.layers[1][1]}, {0x14, 0xf0000000}, {0xe4, pipe.mergeBit}, {0xf4, 1u << interface}, {0xfc, 3u << pipe.fetch}, {0x134, 1u << interface}, {0x100, pipe.mergeBit}, {0x110, 1u << interface}, {0x80, 0}, {0x84, 0},   // no pointer until it moves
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
// INTF counts two pixels per clock.
bool readMode()
{
  const uint32_t hsync = timing0(8), total = hsync >> 16, first = timing0(0x1c), last = timing0(0x24), h = timing0(0x3c);
  if (!total) return false;
  gMode = {((h >> 16) - (h & 0xffff) + 1) * 2, (last - first) / total + 1, total * 2, timing0(0xc) / total, (hsync & 0xffff) * 2,
           ((h & 0xffff) - (hsync & 0xffff)) * 2, timing0(0x14) / total, (first - timing0(0x14)) / total, 60, 0};
  const uint32_t frame = timing0(0xac), line = timing0(0xb0);
  const uint64_t begun = mach_absolute_time();
  IOSleep(500);
  const uint64_t lines = uint64_t(timing0(0xac) - frame) * gMode.lines + timing0(0xb0) - line;
  gMode.interval = lines ? (mach_absolute_time() - begun) * gMode.lines / lines : 0;
  if (gMode.interval) gMode.hz = uint32_t((24000000 + gMode.interval / 2) / gMode.interval);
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

class DragonDisplay : public IOMobileFramebufferLegacy {
  OSDeclareDefaultStructors(DragonDisplay)
  struct Slot { OSObject *surface; IOMemoryDescriptor *memory; uint32_t address; uint64_t used; };
  struct SwapInfo { uint32_t swapID, pad; uint64_t words[5]; };
  static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");

  bool logicalPM, connected, transferred, kicking, rekick, armed;
  uint32_t rejected;
  IOPMPowerState pmStates[2];
  IOTimerEventSource *vblankTimer, *fenceTimer;
  uint64_t shownAt, clock;
  uint32_t fenceTarget, latchFrame, colorRemapMode;
  const OriginalLegacySwapRequest *fenceFor, *latchRequest;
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
        slot = {surface, memory, address, clock};
        return pick;
    }

    bool publishMode() {
        OSObject *color = native_legacy_ioav_color(2, 8, 0, 0, 0, 1, false, nullptr, nullptr, nullptr, nullptr);
        const uint32_t clock = gMode.total * gMode.lines * gMode.hz;
        uint32_t td[20] = {};
        td[1] = gMode.total; td[2] = gMode.width; td[3] = gMode.hsync; td[4] = gMode.hback;
        td[5] = gMode.total - gMode.width - gMode.hsync - gMode.hback; td[7] = 1;
        td[9] = gMode.lines; td[10] = gMode.height; td[11] = gMode.vsync; td[12] = gMode.vback;
        td[13] = gMode.lines - gMode.height - gMode.vsync - gMode.vback; td[14] = gMode.hz << 16; td[17] = clock;
        OSObject *timing = native_legacy_ioav_timing(td, 2, 4);
        OSArray *colors = OSArray::withCapacity(1), *timings = OSArray::withCapacity(1);
        OSDictionary *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8), *chromaticity = OSDictionary::withCapacity(3);
        OSDictionary *white = makePoint(20493, 21561), *transport = OSDictionary::withCapacity(2), *source = OSDictionary::withCapacity(6);
        OSDictionary *scaling = OSDictionary::withCapacity(2), *layers = OSDictionary::withCapacity(1);
        bool done = false;
        if (color && timing && colors && timings && attributes && product && chromaticity && white && transport && source && scaling && layers) {
            auto number = [](OSObject *element, uint64_t id, uint32_t score) {   // IOAVElement: number and score
                memcpy(reinterpret_cast<uint8_t *>(element) + 16, &id, 8);
                memcpy(reinterpret_cast<uint8_t *>(element) + 24, &score, 4);
            };
            number(color, kColor, kColor);
            number(timing, gTiming, 200000);
            done = colors->setObject(color) && timings->setObject(timing);
            native_legacy_ioav_timing_colors(timing, colors);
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
                putNumber(scaling, "RGBLayer_MinScaleFraction", 1) && putNumber(scaling, "RGBLayer_MaxScale", 1) && putNumber(layers, "MaxNumLayers", 1) &&
                setProperty("DisplayAttributes", attributes) && setProperty("Transport", transport) && setProperty("ColorElements", colors) &&
                setProperty("TimingElements", timings) && setProperty("IOMFBMaxSrcPixels", source) && setProperty("IOMFBScalingLimits", scaling) &&
                setProperty("IOMFBNumLayers", layers) && setProperty("SupportRelbufInfoCb", 1ULL, 32) &&
                setProperty("DisplayWidth", gMode.width, 32) && setProperty("DisplayHeight", gMode.height, 32) && setProperty("DPTimingModeId", gTiming, 32);
        }
        OSSafeReleaseNULL(color); OSSafeReleaseNULL(timing); OSSafeReleaseNULL(colors); OSSafeReleaseNULL(timings); OSSafeReleaseNULL(attributes);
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

    bool gpuWrote(const OriginalLegacySwapRequest *request) {
        uint32_t submitted = 0, retired = 0;
        uint32_t detail[3] = {};
        if (!native_adreno_fences_detail(&submitted, &retired, detail)) {
            if (detail[2] != 1) return true;               // no GPU yet
            fenceTimer->setTimeoutUS(200);                 // busy just now, not finished
            return false;
        }
        if (fenceFor != request) { fenceFor = request; fenceTarget = submitted; }
        if (int32_t(retired - fenceTarget) >= 0) { fenceFor = nullptr; return true; }
        fenceTimer->setTimeoutUS(200);
        return false;
    }
    static void fenceFired(OSObject *owner, IOTimerEventSource *) {
        auto *self = static_cast<DragonDisplay *>(owner);
        self->transferred = false;
        self->kickSwapQueue();
    }

    void finish(const OriginalLegacySwapRequest *request) {
        if (activateOnlyPendingSwap(request)) {
            removeValidated(request);
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        transferred = false;
        kickSwapQueue();
    }

    // A monitor appeared or vanished, on the work loop. Unfinished frames are completed as not shown.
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
        } else {
            connected = false;
            vblankTimer->cancelTimeout();
            fenceTimer->cancelTimeout();
            armed = false;
            fenceFor = latchRequest = nullptr;
            for (const OriginalLegacySwapRequest *request; (request = pendingSwapRequest()) && activateOnlyPendingSwap(request);) IOMobileFramebufferLegacy::completeCurrentSwap();
            clearValidated();
            transferred = false;
            stopPipe(kSecond, gInterface);
            shown = pending = -1;
            for (Slot &slot : slots) {
                if (slot.surface) { slot.memory->complete(); slot.memory->release(); slot.surface->release(); }
                slot = {};
            }
        }
        OriginalLegacyStateRequest request = {0, on, 0, on, 1, {}};
        applyStateRequest(&request, false);
        native_legacy_hotplug_notify(this, on);
        if (on) arm();
    }

    void kickOnce() {
        if (!logicalPM || !connected || transferred) return;
        const OriginalLegacySwapRequest *request = pendingSwapRequest();
        if (!request || !isValidated(request)) return;
        OSObject *surface = nullptr;
        memcpy(&surface, reinterpret_cast<const unsigned char *>(request) + kRequestSurfaces, sizeof(surface));
        transferred = true;
        if (!surface) { finish(request); return; }
        if (!gpuWrote(request)) return;
        IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
        const int slot = memory ? slotFor(surface, memory) : -1;
        if (slot < 0) { finish(request); return; }
        latchFrame = timing0(0xac);
        pending = slot;
        latchRequest = request;
        show(kSecond, gMode.width, gMode.height, slots[slot].address, uint32_t(native_legacy_surface_stride(surface)));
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
            if (slot >= 0) show(kSecond, gMode.width, gMode.height, self->slots[slot].address, uint32_t(native_legacy_surface_stride(self->slots[slot].surface)));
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
        return color == kColor && timing == gTiming ? kIOReturnSuccess : kIOReturnBadArgument;
    }

    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        const auto *bytes = reinterpret_cast<const unsigned char *>(request);
        auto word = [&](unsigned off) { uint32_t v = 0; memcpy(&v, bytes + off, 4); return v; };
        const uint32_t width = gMode.width, height = gMode.height, updated = word(kRequestMasks), disabled = word(kRequestMasks + 4), background = word(kRequestMasks + 8);
        OSObject *surfaces[4] = {};
        memcpy(surfaces, bytes + kRequestSurfaces, sizeof(surfaces));
        bool ok = logicalPM && connected && !surfaces[1] && !surfaces[2] && !surfaces[3] && word(kRequestDims) == width && word(kRequestDims + 4) == height;
        for (unsigned off = kRequestOptions; off <= kRequestOptions + 8; off += 4) ok = ok && word(off) == 0;
        if (OSObject *surface = surfaces[0]; ok && surface) {
            const unsigned rects[] = {kRequestRect0, kRequestRect1};
            for (unsigned off : rects) ok = ok && !word(off) && !word(off + 4) && word(off + 8) == width && word(off + 12) == height;
            ok = ok && surface->metaCast("IOSurface") && native_legacy_single_layer_state(updated, disabled, background);
            IOMemoryDescriptor *memory = ok ? native_legacy_surface_descriptor(surface) : nullptr;
            const uint32_t format = ok ? native_legacy_surface_format(surface) : 0, planes = ok ? native_legacy_surface_planes(surface) : 0;
            ok = ok && memory && ((format == 0x42475241 && !planes) || (format == 0x26424741 && planes <= 1)) &&   // BGRA, &BGA
                native_legacy_surface_width(surface) >= width && native_legacy_surface_height(surface) >= height &&
                native_legacy_surface_bounds_bpp(width, height, 4, native_legacy_surface_stride(surface), native_legacy_surface_allocation(surface), memory->getLength());
        } else if (ok) {
            ok = native_legacy_blank_state(updated, disabled, background) ||
                (!((updated | disabled) & ~0x8000000fu) && !(updated & ~disabled) && updated >> 31 && background);
        }
        if (ok) addValidated(request);
        else {
            removeValidated(request);
            if (rejected++ < 8) IOLog("DragonDisplay: frame rejected: %x %x %x, %ux%u, format %x, planes %u\n", updated, disabled, background, word(kRequestDims), word(kRequestDims + 4),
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
  ++gTiming;
  return readMode();
}

// ---- HDMI: the main screen, INTF 6 ----
constexpr unsigned kHdmi = 6;
struct Screen { ShengDpEdidInfo info; uint32_t serial; unsigned now; uint64_t base, bytes; IOBufferMemoryDescriptor *memory; bool dark; } gScreen;
IOLock *gLinkLock;                                         // DragonDp.cpp works with one port at a time

// Brings up the link and the pipeline in the wanted mode, or in the best one if the monitor does not have it.
IOMemoryMap *screenUp(ShengDpTiming mode, Screen *to, PE_Video *video)
{
  dragon_scan_set(0, 0, 0);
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
  show(kMain, mode.h_active, mode.v_active, address, stride);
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

// Called several times a second. Without a monitor the screen stays as it was, so windows do not move.
void screenWatch(IOService *display)
{
  static bool gone;
  static unsigned hold, tries, looks, off;
  if (!gScreen.base) return;
  // A black picture keeps the backlight of a monitor on, only the loss of the signal lets it sleep.
  // Not at once: macOS also blanks the screen for a moment when it changes the mode.
  if (native_legacy_panel_off) {
    if (off < 5 && ++off == 5 && !gone && !gScreen.dark) {
      IOLockLock(gLinkLock);
      dragon_dp_select(2);
      dragon_scan_set(0, 0, 0);
      dragon_dp_sleep();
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
  if (state != 1) gone = true;
  else if (hold) --hold;
  else if (gone || gScreen.dark) {                         // quiet since the last look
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
      gone = false;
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
  if (mapped && other) native_legacy_new_screen(display, mapped, &video, gScreen.now);
  else OSSafeReleaseNULL(mapped);                          // the same memory and mode
}

// There is one external display: it goes to the port where a monitor appeared first; the other waits until the first is released.
void watch(IOService *primary, DragonDisplay *display, bool up)
{
  unsigned off = 0;                                        // like in screenWatch()
  Port now = {};
  for (;;) {
    screenWatch(primary);
    if (native_legacy_panel_off) {
      if (off < 5 && ++off == 5 && up) {
        IOLockLock(gLinkLock);
        dragon_dp_sleep();
        IOLockUnlock(gLinkLock);
      }
    } else {
      if (off == 5 && up) {
        ShengDpTiming timing = {};
        ShengDpEdidInfo info;
        uint32_t serial;
        IOLockLock(gLinkLock);
        stopPipe(kSecond, gInterface);
        bool good = dragon_dp_connect(now.reverse, now.lanes, &info, &serial, &timing) && serial == gSerial && timing.h_active == gMode.width && timing.v_active == gMode.height;
        if (good) { startPipe(kSecond, gInterface, timing); good = dragon_dp_video(); }
        IOLockUnlock(gLinkLock);
        if (good) display->again();
        else {                                             // another monitor, or none
          IOLockLock(gLock);
          gPorts[gInterface / 4] = now;
          gPorts[gInterface / 4].changed = true;
          IOLockUnlock(gLock);
        }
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
      if (up && i == gInterface / 4) { if (port.detail) now = port; if (off == 5 && port.detail & 2) continue; }   // a sleeping monitor may drop HPD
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
          if ((up = linkUp(port))) now = port;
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

extern "C" unsigned native_legacy_refresh_hz(void) { return gScreen.info.mode_count ? gScreen.info.modes[gScreen.now].refresh_hz : 60; }
extern "C" unsigned dragon_screen_mode(unsigned index, uint32_t timing[10])
{
  if (index < gScreen.info.mode_count) {
    const ShengDpTiming &m = gScreen.info.modes[index];
    const uint32_t across = m.h_active + m.h_blank, down = m.v_active + m.v_blank;
    const uint32_t values[10] = {m.h_active, m.v_active, across, down, m.h_sync_width, uint32_t(m.h_blank - m.h_front_porch - m.h_sync_width), m.v_sync_width,
      uint32_t(m.v_blank - m.v_front_porch - m.v_sync_width), uint32_t((uint64_t(m.pixel_clock_khz) * 1000 << 16) / (uint64_t(across) * down)), m.pixel_clock_khz * 1000};
    memcpy(timing, values, sizeof values);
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

// The pointer of the HDMI screen: DMA 2 above the desktop (LM 4 and 5 take their part of a plane, as in Linux). It is copied,
// so the surface may be released at once. No pixels - hidden.
extern "C" void dragon_pointer(const uint8_t *pixels, uint32_t stride, const uint32_t from[4], const uint32_t to[4])
{
  constexpr uint32_t kSide = 1024, kBytes = kSide * kSide * 4;
  static IOBufferMemoryDescriptor *memory;
  static uint32_t address, turn;
  if (!gDpu || !(timer(kHdmi, 0) & 1)) return;             // no picture, screenUp() starts without a pointer
  volatile uint32_t *plane = gDpu + 0x28000 / 4, *desktop = gDpu + kMain.planes / 4, *mixers = gDpu + kMain.mixers / 4, *control = gDpu + kMain.control / 4;
  if (!memory && (memory = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, 2 * kBytes, 16384)) && memory->prepare() == kIOReturnSuccess)
    address = mapSlot(kSlots + 1, memory);
  const uint32_t halves = control[kMain.layers[1][0] / 4] ? 2 : 1;   // the firmware shows narrow modes through one mixer
  int32_t left = 0, top = 0, right = 0, bottom = 0;        // the part that is on the screen
  if (pixels && address && to[2] && to[3] && to[2] <= kSide && to[3] <= kSide) {
    left = IOMax(int32_t(to[0]), 0); right = IOMin(int32_t(to[0] + to[2]), int32_t((mixers[1] & 0xffff) * halves));
    top = IOMax(int32_t(to[1]), 0); bottom = IOMin(int32_t(to[1] + to[3]), int32_t(mixers[1] >> 16));
  }
  const bool on = right > left && bottom > top;
  if (on) {
    const uint32_t width = right - left, height = bottom - top, size = height << 16 | width;
    turn ^= 1;                                             // the other half of the memory is on the screen
    auto *out = static_cast<uint32_t *>(memory->getBytesNoCopy()) + turn * kSide * kSide;
    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t *row = pixels + uint64_t(from[1] + (top - int32_t(to[1]) + y) * from[3] / to[3]) * stride;
      for (uint32_t x = 0; x < width; ++x) memcpy(out + x, row + (from[0] + (left - int32_t(to[0]) + x) * from[2] / to[2]) * 4, 4);
      clean(out, width * 4);
      out += kSide;
    }
    for (uint32_t at = 0x44; at <= 0x78; at += 4) plane[at / 4] = desktop[at / 4];   // the firmware has not set it up
    for (uint32_t at = 0x100; at <= 0x120; at += 0x10) { plane[at / 4] = 0; plane[at / 4 + 1] = 0; plane[at / 4 + 2] = size; }
    plane[0] = size; plane[0xc / 4] = size; plane[8 / 4] = 0; plane[0x10 / 4] = uint32_t(top) << 16 | uint32_t(left);
    plane[0x14 / 4] = address + turn * kBytes; plane[0x24 / 4] = kSide * 4;
    plane[0x30 / 4] = 0x237ff; plane[0x34 / 4] = 0x3020001; plane[0x38 / 4] = 0x80000000;
    for (uint32_t i = 0; i < halves; ++i) { mixers[(i * 0x1000 + 0x80) / 4] = 0x600; mixers[(i * 0x1000 + 0x84) / 4] = 0xff0000; }   // premultiplied alpha
  }
  for (uint32_t i = 0; i < halves; ++i) control[0x80 / 4 + i] = on ? 6 : 0;   // the desktop is 5
  control[0xfc / 4] = (1u << halves) - 1 | on << 2;
  __asm__ volatile("dsb sy" ::: "memory");
  control[0x18 / 4] = 1 << 24 | 1 << 17 | (halves == 2 ? kMain.mixerBits : 1 << 10);   // from the next blanking
  __asm__ volatile("dsb sy" ::: "memory");
}

static DragonDisplay *gDisplay;
static bool gUp;
// macOS numbers displays from the last one registered, and the login screen needs the first to be on: this one goes in before HDMI.
extern "C" void dragon_display_start(void)
{
  gDpu = map(0xae01000, 0x90000);
  uint64_t pagesPhysical = 0;
  gTable = allocate(16384, &gTablePhysical);
  gPages = allocate((kSlots + 2) * kSlotPages * 8, &pagesPhysical);
  void *handle = gDpu && gTable && gPages && dragon_dp_map() ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
  if (!handle) return;
  bool live = false;                                       // the firmware already drives the external monitor through CTL 0
  for (unsigned i = 0; i < 2 && !live; ++i) { choose(i); live = dragon_dp_live() && timing0(0) & 1 && gDpu[0x150f4 / 4] == 1u << gInterface; }
  if (live) dragon_dp_describe(&gInfo, &gSerial);
  gUp = live && readMode();
  for (uint64_t i = 2; i < 64; ++i) gTable[i] = i << 30 | 1ull << 10 | 3ull << 8 | 1ull << 6 | 1;   // the UEFI buffer, mapped one to one
  gTable[1] = (gTablePhysical + 4096) | 3;
  for (unsigned i = 0; i < (kSlots + 2) * kSlotPages / 512; ++i) gTable[512 + i] = (pagesPhysical + i * 4096) | 3;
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
