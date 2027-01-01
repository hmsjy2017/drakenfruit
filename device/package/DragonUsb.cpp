// SPDX-License-Identifier: BSD-2-Clause-Patent
// USB-DWC3 controllers in host mode: the stock AppleUSBXHCI on top of the state left by UEFI (power, clocks and PHY are already up).
// The methods come from QcomDwc3 (UniXNU): a subclass of AppleUSBXHCI, 64-bit registers written in halves, an identity table for the SMMU.
#include "DragonAudioAbi.h"
#include "OriginalUsbXhciABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>

extern "C" vm_offset_t phystokv(uint64_t);
extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void dragon_usb_init(void) __asm__("__GLOBAL__sub_I_DragonUsb.cpp");
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
int armcpu_spi_mask(uint32_t intid, bool masked);
}

namespace {
struct Port { uint64_t base; uint32_t intid, stream, gdsc, masterClock; };
// A controller for four ports (USB-A and the on-board hub), then two ports of USB-C.
const Port kPorts[] = {
  {0xa400000, 133 + 32, 0x800, 0xab004, 0xab010},
  {0xa600000, 803 + 32, 0x820, 0x0f004, 0x0f010},
  {0xa800000, 810 + 32, 0x860, 0x10004, 0x10010},
};
constexpr uint64_t kGcc = 0x100000, kSmmu = 0x15000000;

volatile uint32_t *map(uint64_t phys, uint64_t bytes)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(phys, bytes);
  IOMemoryMap *mapped = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(memory);
  return mapped ? reinterpret_cast<volatile uint32_t *>(mapped->getVirtualAddress()) : nullptr;
}
void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
void rmw(volatile uint32_t *reg, uint32_t clear, uint32_t set) { *reg = (*reg & ~clear) | set; barrier(); }

uint64_t *gTable;
uint64_t gTablePhysical;
bool gUserWake;

// Every context has its own ASID (the bank number): it is all that tells TLB entries apart. It works only for pages marked not global
// (bit 11): without it a flush leaves them in the TLB.
struct Context { uint64_t table; volatile uint32_t *cb; uint32_t asid; } gContexts[12];
bool flush(const Context &c)
{
  c.cb[0x610 / 4] = c.asid;                                             // TLBIASID; the firmware does not perform a global flush
  barrier();
  c.cb[0x7f0 / 4] = 0;
  barrier();
  for (unsigned i = 0; i < 1000 && (c.cb[0x7f4 / 4] & 1); ++i) IODelay(1);
  return !(c.cb[0x7f4 / 4] & 1);
}

// The stock driver does not clean the cache, so the stream goes through its own SMMU context: memory one to one, WB inner shareable.
bool identity(volatile uint32_t *smmu, uint32_t stream, uint64_t table = 0)
{
  if (!table && !gTable) {
    IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), 4096, 4096);
    if (!memory || memory->prepare() != kIOReturnSuccess) return false;
    gTable = static_cast<uint64_t *>(memory->getBytesNoCopy());
    gTablePhysical = memory->getPhysicalSegment(0, nullptr, 0);
    for (uint64_t i = 0; i < 512; ++i) gTable[i] = i >= 2 && i < 64 ? i << 30 | 3ull << 10 | 3ull << 8 | 1ull << 6 | 1 : 0;
    for (unsigned i = 0; i < 512; i += 8) __asm__ volatile("dc cvac, %0" :: "r"(gTable + i) : "memory");
    barrier();
  }
  const uint32_t id0 = smmu[0x20 / 4], id1 = smmu[0x24 / 4], groups = IOMin(id0 & 255, 128u), banks = id1 & 255, pages = 2u << (id1 >> 28 & 7);
  uint64_t used[2] = {};
  unsigned slot = ~0u, bank = banks - 1;
  for (unsigned i = 0; i < groups; ++i) {
    const uint32_t match = smmu[(0x800 + 4 * i) / 4], to = smmu[(0xc00 + 4 * i) / 4];
    if (!(match >> 31)) { if (slot == ~0u) slot = i; continue; }
    if (((match ^ stream) & ~(match >> 16) & 0x7fff) == 0) { slot = i; IOLog("DragonUsb: stream %x is already described: %x %x\n", stream, match, to); break; }
  }
  for (unsigned i = 0; i < groups; ++i)
    if (smmu[(0x800 + 4 * i) / 4] >> 31) used[(smmu[(0xc00 + 4 * i) / 4] & 127) / 64] |= 1ull << (smmu[(0xc00 + 4 * i) / 4] & 63);
  // The firmware keeps the last bank for bypass streams.
  while (bank && (--bank, (used[bank / 64] >> bank % 64 & 1) || (smmu[(pages + bank) * 1024] & 1))) {}
  if (slot == ~0u || !bank) return false;
  volatile uint32_t *cb = smmu + (pages + bank) * 1024;
  smmu[(0x1800 + 4 * bank) / 4] = 1;                                   // CBA2R: AArch64
  smmu[(0x1000 + 4 * bank) / 4] = 1u << 16 | 0xfu << 12 | 3u << 8;     // CBAR: stage 1
  cb[0x10 / 4] = (smmu[0x28 / 4] >> 4 & 7) | 7u << 15;                 // TCR2
  cb[0x30 / 4] = 28u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23;       // TCR: 64 GiB, 4 KiB, cacheable walk
  if (!table) table = gTablePhysical;
  cb[0x20 / 4] = uint32_t(table); cb[0x24 / 4] = uint32_t(table >> 32) | bank << 16;
  cb[0x28 / 4] = 0; cb[0x2c / 4] = 0;
  cb[0x38 / 4] = 0xff; cb[0x3c / 4] = 0;                               // MAIR: WB
  barrier();
  static unsigned contexts;
  Context &context = gContexts[__atomic_fetch_add(&contexts, 1, __ATOMIC_RELAXED) % 12];
  context = {table, cb, bank};
  flush(context);
  cb[0x58 / 4] = cb[0x58 / 4];
  cb[0] = 1u | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 12;                 // SCTLR
  barrier();
  smmu[(0xc00 + 4 * slot) / 4] = bank;
  barrier();
  smmu[(0x800 + 4 * slot) / 4] = 1u << 31 | stream;
  barrier();
  const bool ok = (cb[0] & 1) && (smmu[(0xc00 + 4 * slot) / 4] & 255) == bank && smmu[(0x800 + 4 * slot) / 4] == (1u << 31 | stream);
  IOLog("DragonUsb: SMMU stream %x: slot %u bank %u SCTLR %x S2CR %x%s\n", stream, slot, bank, cb[0], smmu[(0xc00 + 4 * slot) / 4], ok ? "" : " ERROR");
  return ok;
}
}

// Own table for a stream of another driver (DragonAudio).
// Stream 0: only flush the TLB of this table. The high 16 bits of the stream are a mask.
extern "C" bool dragon_smmu_stream(uint32_t stream, uint64_t table)
{
  static volatile uint32_t *smmu;
  if (!smmu) smmu = map(kSmmu, 0x100000);
  if (stream) {
    static bool busy;                                                  // drivers start at the same time and would take the same bank
    while (__atomic_exchange_n(&busy, true, __ATOMIC_ACQUIRE)) IOSleep(1);
    const bool ok = smmu && identity(smmu, stream, table);
    __atomic_store_n(&busy, false, __ATOMIC_RELEASE);
    return ok;
  }
  bool ok = false;                                                     // the decoder has two streams with one table
  for (const Context &c : gContexts) if (c.cb && c.table == table) ok = flush(c);
  return ok;
}

// Controller provider: a register window and one interrupt.
class DragonUsbNub : public IOService {
  OSDeclareDefaultStructors(DragonUsbNub)
  IOInterruptAction action = nullptr;
  OSObject *target = nullptr;
  void *refcon = nullptr;
  bool attached = false;
  static void fired(void *self) {
    auto *nub = static_cast<DragonUsbNub *>(self);
    if (nub->action) nub->action(nub->target, nub->refcon, nub, 0);
  }
public:
  uint32_t intid = 0;
  IOReturn getInterruptType(int source, int *type) override {
    if (source || !type) return kIOReturnNoInterrupt;
    *type = kIOInterruptTypeLevel;
    return kIOReturnSuccess;
  }
  IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
    if (source || !handler) return kIOReturnNoInterrupt;
    if (action) return kIOReturnNoResources;
    target = owner; refcon = context; action = handler;
    barrier();
    if (!attached && armcpu_spi_attach(intid, false, fired, this, nullptr, nullptr) != kIOReturnSuccess) { action = nullptr; return kIOReturnNoResources; }
    attached = true;
    armcpu_spi_mask(intid, true);
    return kIOReturnSuccess;
  }
  IOReturn unregisterInterrupt(int source) override { if (!source) { armcpu_spi_mask(intid, true); action = nullptr; } return source ? kIOReturnNoInterrupt : kIOReturnSuccess; }
  IOReturn enableInterrupt(int source) override { if (!source) { armcpu_spi_mask(intid, false); } return source ? kIOReturnNoInterrupt : kIOReturnSuccess; }
  IOReturn disableInterrupt(int source) override { if (!source) { armcpu_spi_mask(intid, true); } return source ? kIOReturnNoInterrupt : kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(DragonUsbNub, IOService)

class DragonXhci : public AppleUSBXHCI {
  OSDeclareDefaultStructors(DragonXhci)
  volatile uint32_t *regs = nullptr, *ring1 = nullptr;
  IOTimerEventSource *timer = nullptr;
  IOInterruptEventSource *isoSource = nullptr;
  uint64_t active = 0, window = 0;
  static volatile uint32_t *at(void *base, uint32_t offset) { return reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset); }

  // The controller raises one interrupt, for interrupter 0. Rings 1 (transfers) and 2 (isochronous) are served by a timer:
  // every 125 us while transfers are running and every 4 ms when idle.
  void poll() {
    if (isInactive() || !timer) return;
    if (getPowerState() == 3) {
      // The key that woke the system is lost with the restart of the controller. Without it macOS would wake only for ten seconds, dark.
      if (gUserWake) { gUserWake = false; getPMRootDomain()->requestUserActive(this, "USB wake"); }
      const uint32_t before = ring1[6];
      // Ring 2 is read by the interrupt filter, the handler only distributes completions.
      if (ring1[0x20 / 4 + 2] & 0xffff) { AppleUSBXHCI::isochronousFilterInterrupt(static_cast<IOFilterInterruptEventSource *>(isoSource)); AppleUSBXHCI::isochronousInterrupt(isoSource, 0); }
      if (ring1[2] & 0xffff) AppleUSBXHCI::ioInterrupt(nullptr, 0);
      if ((before ^ ring1[6]) & ~15u) active = mach_absolute_time();
    }
    if (mach_absolute_time() - active < window) timer->setTimeoutUS(125);
    else timer->setTimeoutMS(4);
  }
public:
  bool start(IOService *provider) override {
    regs = map(provider->getDeviceMemoryWithIndex(0)->getPhysicalAddress(), 0x8000);
    if (!regs || !AppleUSBXHCI::start(provider)) return false;
    ring1 = regs + ((regs[0x18 / 4] & ~31u) + 0x40) / 4;
    nanoseconds_to_absolutetime(5000000, &window);
    isoSource = IOInterruptEventSource::interruptEventSource(this, [](OSObject *, IOInterruptEventSource *, int) {}, nullptr, 2);
    timer = IOTimerEventSource::timerEventSource(this, [](OSObject *self, IOTimerEventSource *) { static_cast<DragonXhci *>(self)->poll(); });
    IOWorkLoop *loop = getWorkLoop();
    if (!loop || !isoSource || !timer || loop->addEventSource(isoSource) != kIOReturnSuccess || loop->addEventSource(timer) != kIOReturnSuccess) {
      AppleUSBXHCI::stop(provider);
      return false;
    }
    timer->setTimeoutMS(4);
    return true;
  }
  void stop(IOService *provider) override {
    if (timer) { timer->cancelTimeout(); getWorkLoop()->removeEventSource(timer); OSSafeReleaseNULL(timer); }
    if (isoSource) { getWorkLoop()->removeEventSource(isoSource); OSSafeReleaseNULL(isoSource); }
    AppleUSBXHCI::stop(provider);
  }
  IOReturn ringDoorbell(uint32_t slot, uint32_t endpoint) override {
    const IOReturn result = AppleUSBXHCI::ringDoorbell(slot, endpoint);
    active = mach_absolute_time();
    return result;
  }
  // An idle controller is not turned off: nothing can wake it up.
  uint32_t XHCI_DESIRED_POWER() override { return 3; }
  uint64_t XHCI_READ64(void *base, uint32_t offset) override { const uint64_t low = *at(base, offset); return low | uint64_t(*at(base, offset + 4)) << 32; }
  // After system sleep the stock driver does not start the transfers that were open before it, a keyboard would stay silent. The controller
  // therefore reports that it could not restore its state (USBSTS.SRE): the driver then starts it anew and finds all devices again.
  bool lost = false;
  uint32_t command(void *base, uint32_t offset) { return uint32_t((reinterpret_cast<uint64_t>(base) + offset) & 0x3fff) - (regs[0] & 0xff); }
  uint32_t XHCI_READ32(void *base, uint32_t offset) override {
    const uint32_t value = *at(base, offset);
    return lost && command(base, offset) == 4 ? value | 1u << 10 : value;
  }
  void XHCI_WRITE32(void *base, uint32_t offset, uint32_t value) override {
    if (command(base, offset) == 0) lost = value & 1u << 9;            // CRS
    *at(base, offset) = value;
    barrier();
  }
  // The controller needs the high half first.
  void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
    *at(base, offset + 4) = uint32_t(value >> 32);
    barrier();
    *at(base, offset) = uint32_t(value);
    barrier();
  }
};
OSDefineMetaClassAndStructors(DragonXhci, AppleUSBXHCI)

static volatile uint32_t *gPortRegs[3];

static void startPort(const Port &port, uint32_t number, volatile uint32_t *gcc)
{
  // Controller registers without power or clock hang the bus.
  const uint32_t gdsc = gcc[port.gdsc / 4], clock = gcc[port.masterClock / 4];
  if (!(gdsc >> 31) || clock >> 31) { IOLog("DragonUsb%u: UEFI did not bring up the controller: GDSC %x clock %x\n", number, gdsc, clock); return; }
  volatile uint32_t *regs = map(port.base, 0x100000);
  if (!regs) return;
  gPortRegs[number] = regs;
  const uint32_t cap = regs[0] & 0xff;
  IOLog("DragonUsb%u: cap %x hcs %x GCTL %x id %x/%x U2 %x U3 %x cmd %x sts %x\n", number, regs[0], regs[1], regs[0xc110 / 4], regs[0xc120 / 4],
        regs[0xc1a0 / 4], regs[0xc200 / 4], regs[0xc2c0 / 4], regs[cap / 4], regs[cap / 4 + 1]);
  regs[cap / 4] &= ~1u;                                                // stop it if UEFI left it running
  for (unsigned i = 0; i < 100 && !(regs[cap / 4 + 1] & 1); ++i) IODelay(1000);
  if (!dragon_smmu_stream(port.stream, 0)) { IOLog("DragonUsb%u: SMMU not configured\n", number); return; }
  rmw(regs + 0xc110 / 4, 3u << 12, 1u << 12);                          // GCTL: host
  rmw(regs + 0xc11c / 4, 0, 1u << 8 | 1u << 16 | 1u << 17);            // GUCTL1: no L1 and park mode
  const uint32_t ports2 = number ? 1 : 4, ports3 = number ? 1 : 2;
  for (uint32_t i = 0; i < ports2; ++i) rmw(regs + 0xc200 / 4 + i, 1u << 6 | 1u << 8, 0);   // PHY does not go to sleep
  for (uint32_t i = 0; i < ports3; ++i) rmw(regs + 0xc2c0 / 4 + i, 1u << 17, 0);

  auto *nub = OSTypeAlloc(DragonUsbNub);
  IODeviceMemory *range = IODeviceMemory::withRange(port.base, 0x8000);
  OSArray *ranges = range ? OSArray::withObjects((const OSObject **)&range, 1) : nullptr;
  OSData *bus = OSData::withBytes(&number, 4);
  // Asleep: the controller keeps its state and the devices their addresses.
  static IOPMPowerState states[3] = {{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {1, kIOPMSleepCapability, kIOPMSleep, kIOPMSleep, 0, 0, 0, 0, 0, 0, 0, 0}, {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}};
  if (!nub || !nub->init() || !ranges || !bus) return;
  nub->intid = port.intid;
  nub->setDeviceMemory(ranges);
  nub->setName("usb-host");
  char location[4];
  snprintf(location, sizeof(location), "%u", number);
  nub->setLocation(location);
  nub->setProperty("bus-number", bus);
  nub->setProperty("kUSBWakeExtraCurrentLimit", 1000ull, 32);
  if (!nub->attach(IOService::getPlatform())) return;
  nub->PMinit();
  IOService::getPMRootDomain()->addPowerChild(nub);                    // the platform stays on in system sleep, the ports must not
  nub->registerPowerDriver(nub, states, 3);
  nub->makeUsable();
  nub->changePowerStateTo(2);
  nub->registerService();
  auto *host = OSTypeAlloc(DragonXhci);
  const bool started = host && host->init() && host->attach(nub) && host->start(nub);
  if (started) host->changePowerStateTo(3);
  else IOLog("DragonUsb%u: controller not started\n", number);
}

// Sleep: the ports are suspended (U3) while clocks and power stay on. A device that signals resume makes the HS PHY leave L2, and the
// controller's power event interrupt ends the sleep.
struct WakePort { uint8_t controller; uint32_t intid, status, phy; };   // status: PWR_EVNT_IRQ_STAT of the port, the mask follows it
static const WakePort kWake[] = {{0, 130 + 32, 0xf8858, 0xc200}, {0, 135 + 32, 0xf89dc, 0xc204}, {0, 857 + 32, 0xf8a28, 0xc208},
  {0, 856 + 32, 0xf8a38, 0xc20c}, {1, 804 + 32, 0xf8858, 0xc200}, {2, 811 + 32, 0xf8858, 0xc200}};
static uint32_t gWakeSpis[7];
extern "C" int armcpu_sleep_register(const void *board);

// The power button is bit 7 of the PON block (slave 0, block 0x13) in the PMIC. The SPMI arbiter raises its interrupt through pin 1 of the PDC.
static const uint32_t kButtonSpi = 481 + 32;
static volatile uint32_t *gButton, *gButtonReads;                      // the arbiter channels of the PON block
static bool gButtonDown, gButtonAsleep;
static thread_call_t gButtonCall;
static void ponWrite(uint32_t offset, uint32_t bits)
{
  gButton[4] = bits;                                                   // WDATA0, then CMD: extended write long, one byte
  barrier();
  gButton[0] = offset << 4;
  for (unsigned i = 0; i < 1000 && !(gButton[2] & 1); ++i) IODelay(1);
}
static bool ponDown()
{
  gButtonReads[0] = 1u << 27 | 0x10 << 4;                              // extended read long, one byte: the level now
  for (unsigned i = 0; i < 1000 && !(gButtonReads[2] & 1); ++i) IODelay(1);
  return gButtonReads[6] & 0x80;
}
// Awake: every edge goes to audio/dragonkeys.c, which presses the power key of macOS.
static void buttonChanged(thread_call_param_t, thread_call_param_t)
{
  ponWrite(0x14, 0x80);
  const bool down = ponDown();
  if (gButtonAsleep || down == gButtonDown) return;
  gButtonDown = down;
  IOService::getPlatform()->messageClients(iokit_vendor_specific_msg(DRAGON_BUTTON + (down ? 5 : 6)));
}
static void buttonInterrupt(void *)
{
  gButton[0x108 / 4] = 0x80;
  thread_call_enter(gButtonCall);
}
static void buttonInit()
{
  volatile uint32_t *core = map(0xc440000, 0x2000), *owner = map(0xc40a000, 0x1000), *pdc = map(0xb220000, 0x1000);
  if (!core || !owner || !pdc || core[0] >> 28 != 5) return;
  for (uint32_t i = 0; i < 512 && !gButton; ++i)
    if ((core[0x900 / 4 + i] >> 8 & 0xfff) == 0x013 && core[0x900 / 4 + i] >> 24 & 1 && !(owner[0x700 / 4 + i] & 7)) { gButton = map(0xc600000 + 0x10000ull * i, 0x1000); gButtonReads = map(0xe600000 + 0x80ull * i, 0x80); }
  IOLog("DragonUsb: power button %s\n", gButton ? "found" : "belongs to the firmware");
  if (!gButtonReads || !(gButtonCall = thread_call_allocate(buttonChanged, nullptr))) gButton = nullptr;
  if (!gButton) return;
  gButton[0x100 / 4] = 0;
  const uint32_t setup[][2] = {{0x11, 0x80}, {0x12, 0x80}, {0x13, 0}, {0x14, 0x80}, {0x15, 0x80}};   // edge, on press, not on release, clear, enable
  for (auto &w : setup) ponWrite(w[0], w[1]);
  rmw(pdc + 0x10 / 4, 0, 1u << 1);
}
// Asleep only a press counts: the release of the press that asked for sleep must not end it, and the press that ends it is not a key.
static void buttonArm(bool asleep)
{
  if (!gButton) return;
  gButton[0x100 / 4] = 0;
  ponWrite(0x13, asleep ? 0 : 0x80);
  gButton[0x108 / 4] = 0x80;
  ponWrite(0x14, 0x80);
  if (!asleep) gButtonDown = ponDown();
  gButtonAsleep = asleep;
  gButton[0x100 / 4] = 1;
  barrier();
}

void dragon_fan(bool on);
extern "C" int dragon_cpu_temperature(void);
// Asleep the fan runs only when the board gets warm.
static void fanTick()
{
  const int now = dragon_cpu_temperature();                            // tenths of a degree
  if (now > 700) dragon_fan(true);
  else if (now > 0 && now < 500) dragon_fan(false);
}
static void wakePrepare()
{
  fanTick();
  buttonArm(true);
  for (unsigned i = 0; i < 6; ++i) if (volatile uint32_t *r = gPortRegs[kWake[i].controller]) {
    rmw(r + kWake[i].phy / 4, 0, 1u << 6);                             // SUSPHY: L2 is entered only with it
    IODelay(100);
    const uint32_t portsc = r[((r[0] & 0xff) + 0x400 + 16 * (kWake[i].phy - 0xc200) / 4) / 4];
    r[kWake[i].status / 4] = 0x30;                                     // LPM_IN_L2, LPM_OUT_L2
    r[kWake[i].status / 4 + 1] = portsc & 1 ? 0x20 : 0;
    barrier();
  }
}
static int wakeAsk(uint32_t intid)
{
  if (intid == kButtonSpi) return gUserWake = true;
  for (unsigned i = 0; i < 6; ++i) if (kWake[i].intid == intid && gPortRegs[kWake[i].controller][kWake[i].status / 4] & 0x20) return gUserWake = true;
  return 0;
}
static void wakeRestore()
{
  dragon_fan(true);
  buttonArm(false);
  for (unsigned i = 0; i < 6; ++i) if (volatile uint32_t *r = gPortRegs[kWake[i].controller]) {
    r[kWake[i].status / 4 + 1] = 0;
    r[kWake[i].status / 4] = 0x30;
    rmw(r + kWake[i].phy / 4, 1u << 6, 0);
  }
}
static void wakeSources()
{
  static const struct { void (*prepare)(); int (*shouldWake)(uint32_t); void (*restore)(); const uint32_t *spis; uint32_t count; void (*tick)(); uint32_t seconds; }
    board = {wakePrepare, wakeAsk, wakeRestore, gWakeSpis, 7, fanTick, 5};
  buttonInit();
  wakeRestore();                                                       // UEFI leaves the events on: a storm of interrupts while awake
  for (unsigned i = 0; i < 6; ++i) if (gPortRegs[kWake[i].controller]) {
    if (armcpu_spi_attach(kWake[i].intid, false, [](void *) {}, nullptr, nullptr, nullptr) == kIOReturnSuccess) gWakeSpis[i] = kWake[i].intid;
  }
  if (gButton && armcpu_spi_attach(kButtonSpi, false, buttonInterrupt, nullptr, nullptr, nullptr) == kIOReturnSuccess) gWakeSpis[6] = kButtonSpi;
  armcpu_sleep_register(&board);
}

static unsigned enabled = 7;   // usb=controller mask

static void startUsb(void *, wait_result_t)
{
  const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
  void *handle = loaded == kOSReturnSuccess || loaded == kOSKextReturnStartStopError ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
  volatile uint32_t *gcc = map(kGcc, 0x100000);
  if (!handle) IOLog("DragonUsb: AppleUSBXHCI 0x%x\n", loaded);
  else {
    dragon_usb_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) IOLog("DragonUsb: postModLoad\n");
    else if (gcc) for (uint32_t i = 0; i < sizeof(kPorts) / sizeof(kPorts[0]); ++i) if (enabled >> i & 1) startPort(kPorts[i], i, gcc);
    wakeSources();
  }
  thread_terminate(current_thread());
}

extern "C" void dragon_usb_probe(void)
{
  PE_parse_boot_argn("usb", &enabled, sizeof(enabled));
  thread_t thread = nullptr;
  if (enabled && kernel_thread_start(startUsb, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
