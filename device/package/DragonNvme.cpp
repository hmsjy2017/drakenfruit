// SPDX-License-Identifier: BSD-2-Clause-Patent
// NVMe drives of the board as IOBlockStorageDevice, and the binding of UniXNU root volumes to them.
#include <IOKit/IOLib.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/sha2.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include "DragonPcie.h"

extern "C" uint64_t gPhysBase, gPhysSize;
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);

static inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

class DragonNvme : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(DragonNvme)
  struct Command { uint32_t op, nsid, rsv[2]; uint64_t meta, prp1, prp2; uint32_t dw10, dw11, dw12, dw13, dw14, dw15; };
  struct Completion { uint32_t result, rsv; uint16_t head, sq, id, status; };
  static_assert(sizeof(Command) == 64 && sizeof(Completion) == 16);
  static constexpr uint32_t kDepth = 64, kSlots = 32, kChunk = 512 * 1024, kDirect = 1024 * 1024;
  struct Queue {
    volatile Command *sq; volatile Completion *cq;
    uint64_t sqPhysical, cqPhysical;
    uint32_t tail, head, phase, doorbell, stride;
  } admin = {}, io = {};
  struct Slot { uint8_t *data; uint64_t physical; uint64_t *list; uint64_t listPhysical;   // two pages: the buffer of the slot, memory of the request
                volatile uint32_t done; volatile uint16_t status; bool busy; };
  Slot slots[kSlots] = {};
  Mmio regs;
  IOBufferMemoryDescriptor *queueMemory = nullptr, *dataMemory = nullptr, *hostMemory = nullptr;
  IOLock *poolLock = nullptr;
  IOSimpleLock *queueLock = nullptr;
  uint64_t blocks = 0;
  uint32_t blockBytes = 512, chunk = kDirect;
  volatile uint32_t active = 0;
  bool online = false, msi = false;
  char model[41] = {}, serial[21] = {}, firmware[9] = {};

  bool setup(uint64_t bar);
  void submit(Queue &q, const Command &command) {
    for (unsigned i = 0; i < 16; ++i)
      reinterpret_cast<volatile uint32_t *>(&q.sq[q.tail])[i] = reinterpret_cast<const uint32_t *>(&command)[i];
    q.tail = (q.tail + 1) % kDepth;
    barrier();
    regs.w(q.doorbell, q.tail);
  }
  bool reap(Queue &q, uint16_t *id, uint16_t *status, uint32_t *result) {
    volatile Completion &c = q.cq[q.head];
    const uint16_t s = c.status;
    if ((s & 1) != q.phase) return false;
    barrier();
    *id = c.id; *status = s >> 1; if (result) *result = c.result;
    if (++q.head == kDepth) { q.head = 0; q.phase ^= 1; }
    regs.w(q.doorbell + q.stride, q.head);
    return true;
  }
  bool adminCommand(Command &command, uint32_t *result = nullptr) {
    command.op |= 7u << 16;
    submit(admin, command);
    uint16_t id = 0, status = 0;
    for (unsigned i = 0; i < 200000; ++i) {
      if (reap(admin, &id, &status, result)) {
        if (status & 0x7ff) IOLog("DragonNvme: command %02x: error %x\n", command.op & 0xff, status);
        return !(status & 0x7ff);
      }
      IODelay(10);
    }
    IOLog("DragonNvme: command %02x: no reply, CSTS=%08x\n", command.op & 0xff, regs.r(0x1c));
    return false;
  }
  unsigned takeSlot() {
    IOLockLock(poolLock);
    for (;;) {
      for (unsigned i = 0; i < kSlots; ++i) if (!slots[i].busy) { slots[i].busy = true; IOLockUnlock(poolLock); return i; }
      IOLockSleep(poolLock, slots, THREAD_UNINT);
    }
  }
  void giveSlot(unsigned i) { IOLockLock(poolLock); slots[i].busy = false; IOLockWakeup(poolLock, slots, true); IOLockUnlock(poolLock); }
  void reapSlots() {   // for queueLock
    uint16_t id = 0, status = 0;
    while (reap(io, &id, &status, nullptr)) if (id < kSlots) { slots[id].status = status; barrier(); slots[id].done = 1; thread_wakeup(&slots[id]); }
  }
  static void interrupt(void *context) {
    auto *self = static_cast<DragonNvme *>(context);
    self->pcie.dbi.w(0x830, 1);
    IOSimpleLockLock(self->queueLock);
    self->reapSlots();
    IOSimpleLockUnlock(self->queueLock);
  }
  // MSI: the root port intercepts a write to this address, it never reaches memory. Without an interrupt polling remains.
  bool attachInterrupt(uint64_t address) {
    pcie.select(1, 0, 0);
    const uint32_t msi = pcie.capability(5);
    if (!msi || !(pcie.config.r(msi) >> 23 & 1) || armcpu_spi_attach(32 + spi, false, interrupt, this, nullptr, nullptr) != kIOReturnSuccess) return false;
    const uint32_t low = static_cast<uint32_t>(address), high = static_cast<uint32_t>(address >> 32);
    pcie.dbi.w(0x820, low); pcie.dbi.w(0x824, high);
    pcie.dbi.w(0x830, ~0u); pcie.dbi.w(0x82c, 0); pcie.dbi.w(0x828, 1);
    pcie.config.w(msi + 4, low); pcie.config.w(msi + 8, high); pcie.config.w(msi + 12, 0);
    pcie.config.update(msi, 7u << 20, 1u << 16);
    return true;
  }
  // The drive reads and writes the memory of the request itself: the port is cache coherent (dma-coherent in Linux). Memory that does not
  // fit the page lists of NVMe goes through the buffer of the slot.
  bool describe(Slot &s, IOMemoryDescriptor *buffer, uint64_t offset, uint64_t bytes, Command &command) {
    uint64_t *list = s.list + 512, last = 0;
    unsigned pages = 0;
    for (uint64_t at = 0; at < bytes;) {
      IOByteCount length = 0;
      uint64_t physical = buffer->getPhysicalSegment(offset + at, &length, kIOMemoryMapperNone);
      if (!physical || !length || (physical & (at ? 4095 : 3))) return false;
      for (uint64_t left = MIN(uint64_t(length), bytes - at); left; ++pages) {
        const uint64_t part = MIN(4096 - (physical & 4095), left);
        if (at + part < bytes && ((physical + part) & 4095)) return false;
        if (pages) list[pages - 1] = last = physical; else command.prp1 = physical;
        physical += part; at += part; left -= part;
      }
    }
    command.prp2 = pages > 2 ? s.listPhysical + 4096 : last;
    return true;
  }
  IOReturn execute(unsigned slot, Command command, unsigned patience = 10) {   // us before going to sleep
    Slot &s = slots[slot];
    s.done = 0;
    command.op |= slot << 16;
    command.nsid = 1;
    const boolean_t state = IOSimpleLockLockDisableInterrupt(queueLock);
    submit(io, command);
    IOSimpleLockUnlockEnableInterrupt(queueLock, state);
    uint64_t start = mach_absolute_time(), limit, spin;
    clock_interval_to_absolutetime_interval(10, kSecondScale, &limit);
    clock_interval_to_absolutetime_interval(msi ? patience : 60, kMicrosecondScale, &spin);
    while (!s.done) {
      const boolean_t was = IOSimpleLockLockDisableInterrupt(queueLock);
      reapSlots();
      IOSimpleLockUnlockEnableInterrupt(queueLock, was);
      if (s.done) break;
      const uint64_t waited = mach_absolute_time() - start;
      if (waited > limit) { IOLog("DragonNvme: no reply, CSTS=%08x\n", regs.r(0x1c)); online = false; quiesce(); return kIOReturnTimeout; }
      if (waited > spin) {
        uint64_t deadline;
        clock_interval_to_deadline(msi ? 5000 : 50, kMicrosecondScale, &deadline);
        assert_wait_deadline(&s, THREAD_UNINT, deadline);
        if (s.done) clear_wait(current_thread(), THREAD_AWAKENED);
        thread_block(THREAD_CONTINUE_NULL);
      }
    }
    if (s.status & 0x7ff) IOLog("DragonNvme: operation %02x: error %x\n", command.op & 0xff, s.status);
    return s.status & 0x7ff ? kIOReturnIOError : kIOReturnSuccess;
  }

public:
  DragonPcie pcie{0, 0, 0};
  uint32_t spi = 0;   // MSI of the port
  // The drive saves its state and no longer touches memory.
  void quiesce() {
    if (!regs.base) return;
    regs.update(0x14, 3u << 14, 1u << 14);
    for (unsigned i = 0; i < 20000 && (regs.r(0x1c) >> 2 & 3) != 2; ++i) IODelay(100);
    regs.update(0x14, 1, 0);
  }
  bool start(IOService *provider) override {
    if (!IOBlockStorageDevice::start(provider)) return false;
    const uint64_t bar = pcie.start();
    if (!bar || !setup(bar)) return false;
    static const struct { const char *key; uint64_t value; } limits[] = {
      {kIOMaximumBlockCountReadKey, 8192}, {kIOMaximumBlockCountWriteKey, 8192},
      {kIOMaximumByteCountReadKey, 4u << 20}, {kIOMaximumByteCountWriteKey, 4u << 20},
      {kIOMaximumSegmentCountReadKey, 1024}, {kIOMaximumSegmentCountWriteKey, 1024},
    };
    for (const auto &limit : limits) if (OSNumber *n = OSNumber::withNumber(limit.value, 64)) { setProperty(limit.key, n); n->release(); }
    OSDictionary *traits = OSDictionary::withCapacity(1);
    OSString *medium = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
    if (traits && medium && traits->setObject(kIOPropertyMediumTypeKey, medium)) setProperty(kIOPropertyDeviceCharacteristicsKey, traits);
    OSSafeReleaseNULL(medium); OSSafeReleaseNULL(traits);
    online = true;
    registerService();
    return true;
  }
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("NVMe"); }
  char *getProductString() override { return model; }
  char *getRevisionString() override { return firmware; }
  char *getAdditionalDeviceInfoString() override { return serial; }
  IOReturn reportBlockSize(UInt64 *value) override { *value = blockBytes; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = blocks - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override { *present = online; if (changed) *changed = false; return kIOReturnSuccess; }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn getWriteCacheState(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doSynchronizeCache() override {
    if (!online) return kIOReturnNotReady;
    const unsigned slot = takeSlot();
    const IOReturn result = execute(slot, Command{});
    giveSlot(slot);
    return result;
  }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageAttributes *attributes,
                            IOStorageCompletion *completion) override {
    if (!buffer || !completion || !completion->action || !count || block >= blocks || count > blocks - block ||
        buffer->getLength() < count * blockBytes) return kIOReturnBadArgument;
    if (!online) return kIOReturnNotReady;
    const bool write = buffer->getDirection() == kIODirectionOut;
    const uint64_t total = count * blockBytes;
    uint64_t done = 0;
    IOReturn result = kIOReturnSuccess;
    const unsigned slot = takeSlot();
    Slot &s = slots[slot];
    __atomic_add_fetch(&active, 1, __ATOMIC_RELAXED);
    while (done < total && !result) {
      uint64_t bytes = MIN(total - done, uint64_t(chunk));
      Command command = {};
      command.op = write ? 1 : 2;
      const bool direct = describe(s, buffer, done, bytes, command);
      if (!direct) {
        bytes = MIN(bytes, uint64_t(kChunk));
        if (write && buffer->readBytes(done, s.data, bytes) != bytes) { result = kIOReturnVMError; break; }
        command.prp1 = s.physical;
        command.prp2 = bytes <= 4096 ? 0 : bytes <= 8192 ? s.physical + 4096 : s.listPhysical;
      }
      const uint64_t lba = block + done / blockBytes;
      command.dw10 = static_cast<uint32_t>(lba);
      command.dw11 = static_cast<uint32_t>(lba >> 32);
      command.dw12 = static_cast<uint32_t>(bytes / blockBytes - 1) |
                     (write && attributes && (attributes->options & kIOStorageOptionForceUnitAccess) ? 1u << 30 : 0);
      // The drive takes a small write in 20 us, going to sleep and waking up would double that.
      const unsigned patience = write && bytes <= 131072 && active < 3 ? 30 + static_cast<unsigned>(bytes >> 11) : 10;
      if ((result = execute(slot, command, patience))) break;
      if (!write && !direct && buffer->writeBytes(done, s.data, bytes) != bytes) { result = kIOReturnVMError; break; }
      done += bytes;
    }
    __atomic_sub_fetch(&active, 1, __ATOMIC_RELAXED);
    giveSlot(slot);
    completion->action(completion->target, completion->parameter, result, done);
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(DragonNvme, IOBlockStorageDevice)

static DragonNvme *gDisks[2];   // the slots on PCIe 2A and 3B

static void copyText(char *to, const volatile uint8_t *from, unsigned bytes)
{
  for (unsigned i = 0; i < bytes; ++i) to[i] = static_cast<char>(from[i]);
  while (bytes && to[bytes - 1] == ' ') to[--bytes] = 0;
}

bool DragonNvme::setup(uint64_t bar)
{
  if (!regs.map(bar, 0x4000)) return false;
  const uint64_t cap = regs.r(0) | static_cast<uint64_t>(regs.r(4)) << 32;
  IOLog("DragonNvme: CAP=%016llx VS=%08x CC=%08x CSTS=%08x\n", cap, regs.r(8), regs.r(0x14), regs.r(0x1c));
  if (cap == ~0ull || (cap & 0xffff) + 1 < kDepth) return false;
  const unsigned limit = (static_cast<unsigned>(cap >> 24) & 0xff) * 500 + 500;
  auto ready = [&](uint32_t want) { for (unsigned i = 0; i < limit && (regs.r(0x1c) & 1) != want; ++i) IOSleep(1); return (regs.r(0x1c) & 1) == want; };
  regs.update(0x14, 1, 0);
  if (!ready(0)) { IOLog("DragonNvme: controller did not stop\n"); return false; }

  // Queues and the Identify page: one uncached region (normal memory, not registers). Data: one buffer per slot, its PRP list is prepared in advance.
  queueMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous |
      kIOMapWriteCombineCache, 0x8000 + kSlots * 8192, 0xfffffff000ull);
  dataMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
      kSlots * kChunk, 0xfffffff000ull);
  poolLock = IOLockAlloc(); queueLock = IOSimpleLockAlloc();
  if (!queueMemory || !dataMemory || !poolLock || !queueLock) return false;
  auto *memory = static_cast<uint8_t *>(queueMemory->getBytesNoCopy());
  const uint64_t physical = queueMemory->getPhysicalAddress(), dataPhysical = dataMemory->getPhysicalAddress();
  bzero(memory, 0x8000 + kSlots * 8192);
  const uint32_t stride = 4u << ((cap >> 32) & 15);
  auto queue = [&](Queue &q, unsigned index) {
    q = {};
    q.sq = reinterpret_cast<volatile Command *>(memory + index * 0x2000); q.sqPhysical = physical + index * 0x2000;
    q.cq = reinterpret_cast<volatile Completion *>(memory + index * 0x2000 + 0x1000); q.cqPhysical = q.sqPhysical + 0x1000;
    q.phase = 1; q.stride = stride; q.doorbell = 0x1000 + 2 * index * stride;
  };
  queue(admin, 0); queue(io, 1);
  for (unsigned i = 0; i < kSlots; ++i) {
    Slot &s = slots[i];
    s.data = static_cast<uint8_t *>(dataMemory->getBytesNoCopy()) + i * kChunk; s.physical = dataPhysical + i * kChunk;
    s.list = reinterpret_cast<uint64_t *>(memory + 0x8000 + i * 8192); s.listPhysical = physical + 0x8000 + i * 8192;
    for (unsigned k = 1; k < kChunk / 4096; ++k) s.list[k - 1] = s.physical + k * 4096;
  }
  barrier();
  if (const uint32_t express = pcie.capability(0x10)) {
    pcie.config.update(express + 8, 1u << 11 | 0xf0000, 0);          // snoop for all accesses
  }
  regs.w(0x24, (kDepth - 1) << 16 | (kDepth - 1));
  regs.w(0x28, static_cast<uint32_t>(admin.sqPhysical)); regs.w(0x2c, static_cast<uint32_t>(admin.sqPhysical >> 32));
  regs.w(0x30, static_cast<uint32_t>(admin.cqPhysical)); regs.w(0x34, static_cast<uint32_t>(admin.cqPhysical >> 32));
  regs.w(0x14, 4u << 20 | 6u << 16 | 1);
  if (!ready(1)) { IOLog("DragonNvme: controller not ready, CSTS=%08x\n", regs.r(0x1c)); return false; }

  const volatile uint8_t *page = memory + 0x4000;
  Command identify = {};
  identify.op = 6; identify.prp1 = physical + 0x4000; identify.dw10 = 1;
  if (!adminCommand(identify)) return false;
  copyText(serial, page + 4, 20); copyText(model, page + 24, 40); copyText(firmware, page + 64, 8);
  if (page[77] && (4096u << page[77]) < chunk) chunk = 4096u << page[77];
  // Autonomous power state transitions, the table as in Linux: for each state the deepest non-operational one whose latency is under
  // 100 ms, entered after 50 times that latency.
  uint64_t transitions[32] = {}, target = 0;
  for (int state = page[265] & 1 ? page[263] & 31 : -1; state >= 0; --state) {
    const volatile uint32_t *d = reinterpret_cast<const volatile uint32_t *>(page + 2048 + 32 * state);
    transitions[state] = target;
    const uint64_t us = uint64_t(d[1]) + d[2];
    if (d[0] >> 25 & 1 && us <= 100000 && !target) target = uint64_t(state) << 3 | MIN((us + 19) / 20, 0xffffffull) << 8;
  }
  const uint64_t wanted = uint64_t(*reinterpret_cast<const volatile uint32_t *>(page + 272)) << 12, least = uint64_t(*reinterpret_cast<const volatile uint32_t *>(page + 276)) << 12;
  identify = {};
  identify.op = 6; identify.nsid = 1; identify.prp1 = physical + 0x4000;
  if (!adminCommand(identify)) return false;
  blocks = *reinterpret_cast<const volatile uint64_t *>(page);
  blockBytes = 1u << page[128 + 4 * (page[26] & 15) + 2];
  if (!blocks || (blockBytes != 512 && blockBytes != 4096)) return false;

  Command create = {};
  create.op = 5; create.prp1 = io.cqPhysical; create.dw10 = (kDepth - 1) << 16 | 1; create.dw11 = 3;
  if (!adminCommand(create)) return false;
  create = {};
  create.op = 1; create.prp1 = io.sqPhysical; create.dw10 = (kDepth - 1) << 16 | 1; create.dw11 = 1u << 16 | 1;
  if (!adminCommand(create)) return false;
  msi = attachInterrupt(physical);
  if (transitions[0]) {
    memcpy(memory + 0x4000, transitions, sizeof transitions);
    barrier();
    Command feature = {};
    feature.op = 9; feature.prp1 = physical + 0x4000; feature.dw10 = 0x0c; feature.dw11 = 1;
    adminCommand(feature);
  }
  // A drive without its own DRAM keeps the map of its blocks in our memory (at most 128 MiB, as in Linux). Otherwise it reads the map from flash
  // for random reads, 40-60 us more each on a Netac NV3000.
  for (uint64_t bytes = MIN(wanted, 128ull << 20); bytes && bytes >= least && bytes >= 1 << 20; bytes /= 2) {
    hostMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous, bytes, 0xfffffff000ull);
    if (!hostMemory) continue;
    bzero(hostMemory->getBytesNoCopy(), bytes);
    hostMemory->performOperation(kIOMemoryIncoherentIOFlush, 0, bytes);   // zeros written back later would wipe parts of the map: reads return zeros
    auto *part = reinterpret_cast<volatile uint64_t *>(memory + 0x5000);
    part[0] = hostMemory->getPhysicalAddress(); part[1] = bytes >> 12;
    barrier();
    Command feature = {};
    feature.op = 9; feature.dw10 = 0x0d; feature.dw11 = 1; feature.dw12 = static_cast<uint32_t>(bytes >> 12);
    feature.dw13 = static_cast<uint32_t>(physical + 0x5000); feature.dw14 = static_cast<uint32_t>((physical + 0x5000) >> 32); feature.dw15 = 1;
    IOLog("DragonNvme: %llu MiB of memory for the drive: %d\n", bytes >> 20, adminCommand(feature));
    break;
  }
  if (const uint32_t express = pcie.capability(0x10)) {
    pcie.dbi.update(0x80, 3, 2);                                    // L1 on both ends of the link, the root port first
    pcie.config.update(express + 16, 3, 2);
  }
  IOLog("DragonNvme: %s, %llu blocks of %u, transfer %u KiB, interrupt %d\n", model, blocks, blockBytes, chunk / 1024, msi);
  return true;
}

// ---- System volumes ----
// UniXNU patches ask the board which device a volume belongs to. The only match is an IOMedia with this UUID on a disk of DragonNvme.
static IOService *mediaOnDisk(const char *key, OSObject *value, const char *key2 = nullptr, OSObject *value2 = nullptr)
{
  OSDictionary *matching = IOService::serviceMatching("IOMedia"), *properties = OSDictionary::withCapacity(2);
  IOService *found = nullptr;
  if (matching && properties && value && properties->setObject(key, value) && (!key2 || (value2 && properties->setObject(key2, value2))) &&
      matching->setObject("IOPropertyMatch", properties)) {
    if (OSIterator *iterator = IOService::getMatchingServices(matching)) {
      unsigned matches = 0;
      while (OSObject *object = iterator->getNextObject()) {
        IOService *media = OSDynamicCast(IOService, object);
        if (!media) continue;
        ++matches;
        unsigned depth = 0;
        for (IOService *p = media; p && depth < 64; p = p->getProvider(), ++depth) if (OSDynamicCast(DragonNvme, p)) found = media;
      }
      if (matches != 1) found = nullptr;
      if (found) found->retain();
      iterator->release();
    }
  }
  OSSafeReleaseNULL(properties); OSSafeReleaseNULL(matching);
  return found;
}

static IOService *mediaForDevice(dev_t device)
{
  OSNumber *a = OSNumber::withNumber(static_cast<unsigned>(major(static_cast<uint32_t>(device))), 32);
  OSNumber *b = OSNumber::withNumber(static_cast<unsigned>(minor(static_cast<uint32_t>(device))), 32);
  IOService *media = mediaOnDisk(kIOBSDMajorKey, a, kIOBSDMinorKey, b);
  OSSafeReleaseNULL(a); OSSafeReleaseNULL(b);
  return media;
}

extern "C" int native_verified_block_root_authorized(dev_t device)
{
  IOService *media = mediaForDevice(device);
  const int ok = media != nullptr;
  OSSafeReleaseNULL(media);
  return ok;
}

extern "C" int native_verified_block_volume_device(const char *uuid, dev_t *device, char *path, size_t size)
{
  if (!uuid || !device || !path || size < 6) return 0;
  *device = NODEV; path[0] = 0;
  OSString *wanted = OSString::withCString(uuid);
  // Volumes are published in parallel with booting, and after an unclean stop a container also replays its journal.
  IOService *media = mediaOnDisk("UUID", wanted);
  for (unsigned i = 0; !media && i < 600; ++i) {
    IOSleep(50);
    media = mediaOnDisk("UUID", wanted);
  }
  OSSafeReleaseNULL(wanted);
  if (!media) return 0;
  OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
  OSNumber *a = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey)), *b = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
  const bool ok = name && a && b;
  if (ok) {
    *device = static_cast<dev_t>(makedev(a->unsigned32BitValue(), b->unsigned32BitValue()));
    snprintf(path, size, "/dev/%s", name->getCStringNoCopy());
  }
  media->release();
  return ok;
}

// Data — an ordinary NVMe partition, not an in-memory image: base is not needed, the fingerprint comes from UUID.
extern "C" int native_ram_block_volume_seed(const char *uuid, dev_t *device, char *path, size_t size, uint64_t *base, uint64_t *bytes, uint8_t digest[32])
{
  if (!native_verified_block_volume_device(uuid, device, path, size)) return 0;
  IOService *media = mediaForDevice(*device);
  if (!media) return 0;
  OSNumber *length = OSDynamicCast(OSNumber, media->getProperty("Size"));
  *base = 0;
  *bytes = length ? length->unsigned64BitValue() & ~4095ull : 0;
  media->release();
  SHA256_CTX context;
  SHA256_Init(&context);
  SHA256_Update(&context, uuid, strlen(uuid));
  SHA256_Final(digest, &context);
  return *bytes != 0;
}

// Metal plug-in files that the boot loader put in memory (/chosen/memory-map/GpuAddon): the kernel writes them to the volume Data.
extern "C" int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes)
{
  uint64_t range[2] = {};
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (OSData *value = map ? OSDynamicCast(OSData, map->getProperty("GpuAddon")) : nullptr; value && value->getLength() == sizeof range)
    memcpy(range, value->getBytesNoCopy(), sizeof range);
  OSSafeReleaseNULL(map);
  if (!range[1] || range[1] > (64u << 20) || range[0] < gPhysBase || range[0] - gPhysBase + range[1] > gPhysSize) return 0;
  *data = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(range[0]));
  *bytes = range[1];
  return *data != nullptr;
}

// Fingerprint of the boot volume set: images are verified by SHA-256 when written to disk, only this takes part here: UUID.
extern "C" int native_verified_block_manifest_sha384(dev_t device, const char *uuid, uint8_t digest[48])
{
  dev_t actual = NODEV;
  char path[64];
  if (!digest || !native_verified_block_volume_device(uuid, &actual, path, sizeof(path)) || actual != device) return 0;
  SHA384_CTX context;
  SHA384_Init(&context);
  SHA384_Update(&context, uuid, strlen(uuid));
  SHA384_Final(digest, &context);
  return 1;
}

// ---- Start ----
extern kmod_info_t g_kernel_kmod_info;
extern "C" void dragon_storage_base_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void dragon_storage_nvme_init(void) __asm__("__GLOBAL__sub_I_DragonNvme.cpp");
extern "C" void dragon_storage_sd_init(void) __asm__("__GLOBAL__sub_I_DragonSd.cpp");
void dragonSdStart(IOService *provider);

static const OSMetaClass *storageParent;
extern "C" const OSMetaClass *native_source_storage_parent(void)
{
  if (!storageParent) panic("DragonNvme: IOStorageFamily not loaded yet");
  return storageParent;
}

// Called from bsd_init: the original storage family can already be loaded and the root is not searched for yet.
// Reboot and power-off of the board: refuse a memory dump (SCM SET_DLOAD_MODE, 0), then PSCI SYSTEM_RESET or SYSTEM_OFF.
void dragonEthernetQuiesce();
static int haltRestart(unsigned int type)
{
  // The other types only report panic stages.
  if (type != kPEHaltCPU && type != kPERestartCPU && type != kPEPanicRestartCPU && type != kPEPanicRestartCPUNoCallouts) return 0;
  // Messages must leave the UART before power is removed.
  kprintf("haltRestart: type %u\n", type);
  dragonEthernetQuiesce();
  for (DragonNvme *disk : gDisks) if (disk) disk->quiesce();
  IODelay(100000);
  {
    register uint64_t x0 __asm__("x0") = 0x42000110, x1 __asm__("x1") = 2, x2 __asm__("x2") = 0x10, x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                     "x13", "x14", "x15", "x16", "x17", "memory");
    kprintf("haltRestart: %llx %llx\n", x0, x1);
  }
  register uint64_t x0 __asm__("x0") = type != kPEHaltCPU ? 0x84000009 : 0x84000008;
  __asm__ volatile("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
  return -1;
}

// Temperature: TSENS sensors, one for each half of every core and for areas of the GPU. sysctl hw.temperature is the highest of the cores and of the GPU, °C.
static Mmio tsens[4];
static int hottest(bool gpu)
{
  static const struct {uint8_t block, first, last;} kSensors[2][2] = {{{0, 1, 8}, {1, 1, 8}}, {{2, 1, 3}, {3, 1, 4}}};
  int top = -1000;
  for (const auto &g : kSensors[gpu]) for (unsigned i = g.first; tsens[g.block].base && i <= g.last; ++i) {
    const uint32_t status = tsens[g.block].r(0xa0 + 4 * i);
    const int value = static_cast<int32_t>(status << 20) >> 20;   // tenths of a degree, 12 bits signed
    if ((status >> 21 & 1) && value > top) top = value;
  }
  return top;
}
extern "C" int dragon_cpu_temperature(void) {return hottest(false);}
static int temperatureSysctl SYSCTL_HANDLER_ARGS
{
  char text[48];
  const int cpu = hottest(false), gpu = hottest(true);
  snprintf(text, sizeof text, "CPU %d.%d GPU %d.%d", cpu / 10, cpu % 10, gpu / 10, gpu % 10);
  return sysctl_handle_string(oidp, text, 0, req);
}
SYSCTL_PROC(_hw, OID_AUTO, temperature, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, temperatureSysctl, "A", "TSENS, C");

// Core clocks: the firmware leaves both clusters at the maximum, which costs 1.5 W at idle. The lower point (A78C 1440 MHz, X1C 1516 MHz)
// has almost the lowest voltage already, the ones below save nothing more. Any noticeable work brings the maximum back within 5 ms.
extern "C" uint64_t processor_idle_time(unsigned cpu);
static void cpuGovernor(void *, wait_result_t)
{
  static const uint8_t kPoint[2][2] = {{11, 20}, {6, 20}};
  Mmio epss[2];
  epss[0].map(0x18591000, 0x1000); epss[1].map(0x18592000, 0x1000);
  uint64_t idle[8] = {}, at = 0;
  for (unsigned quiet[2] = {}, fast[2] = {1, 1};; IOSleep(5)) {
    const uint64_t now = mach_absolute_time(), span = now - at;
    at = now;
    for (unsigned d = 0; d < 2; ++d) {
      uint64_t busy = 0;    // of the busiest core
      for (unsigned i = 4 * d; i < 4 * d + 4; ++i) {
        const uint64_t total = processor_idle_time(i), rest = total - idle[i];
        idle[i] = total;
        busy = MAX(busy, rest < span ? span - rest : 0);
      }
      quiet[d] = busy * 100 < span * 15 ? quiet[d] + 1 : 0;
      const unsigned want = busy * 100 > span * 30 ? 1 : quiet[d] >= 20 ? 0 : fast[d];
      if (want == fast[d]) continue;
      fast[d] = want;
      for (unsigned i = 0; i < 4; ++i) epss[d].w(0x320 + 4 * i, kPoint[d][want]);   // each core votes, the highest vote wins
    }
  }
}

// Threshold as in the Linux device tree: 110 C for three seconds in a row powers off.
static void thermalGuard(void *, wait_result_t)
{
  static const uint32_t kBase[] = {0xc263000, 0xc265000, 0xc251000, 0xc252000};
  for (unsigned i = 0; i < 4; ++i) tsens[i].map(kBase[i], 0x1000);
  for (unsigned hot = 0;; IOSleep(1000)) {
    hot = MAX(hottest(false), hottest(true)) >= 1100 ? hot + 1 : 0;
    if (hot >= 3) { IOLog("Overheating: powering off\n"); haltRestart(kPEHaltCPU); }
  }
}

extern "C" void native_source_storage_start(void)
{
  PE_halt_restart = haltRestart;
  thread_t guard = nullptr;
  if (kernel_thread_start(thermalGuard, nullptr, &guard) == KERN_SUCCESS) thread_deallocate(guard);
  if (kernel_thread_start(cpuGovernor, nullptr, &guard) == KERN_SUCCESS) thread_deallocate(guard);
  if (OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily") != kOSReturnSuccess) panic("DragonNvme: no IOStorageFamily");
  const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
  storageParent = OSMetaClass::getMetaClassWithName(name);
  name->release();
  if (!storageParent || storageParent->getClassSize() != sizeof(IOBlockStorageDevice))
    panic("DragonNvme: size of IOBlockStorageDevice %u instead of %lu", storageParent ? storageParent->getClassSize() : 0, sizeof(IOBlockStorageDevice));
  if (OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs") != kOSReturnSuccess) panic("DragonNvme: no APFS");
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) panic("DragonNvme: preModLoad");
  dragon_storage_base_init();
  dragon_storage_nvme_init();
  dragon_storage_sd_init();
  if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) panic("DragonNvme: postModLoad");

  OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
  IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ull) : nullptr;
  if (!provider) panic("DragonNvme: no IOPlatformExpertDevice");
  const struct { DragonPcie pcie; uint32_t spi; } kSlots[2] = {{{0x1c20000, 0x3c000000, 0x9d000}, 86}, {{0x1c08000, 0x32000000, 0xa2000}, 145}};
  for (unsigned i = 0; i < 2; ++i) {
    DragonNvme *disk = OSTypeAlloc(DragonNvme);
    if (!disk || !disk->init(static_cast<OSDictionary *>(nullptr)) || !disk->attach(provider)) panic("DragonNvme: attach");
    disk->pcie = kSlots[i].pcie;
    disk->spi = kSlots[i].spi;
    gDisks[i] = disk;
    if (!disk->start(provider)) { IOLog("DragonNvme: no disk in slot %u\n", i); disk->detach(provider); }
  }
  dragonSdStart(provider);
}
