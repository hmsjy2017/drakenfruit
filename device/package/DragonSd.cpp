// SPDX-License-Identifier: GPL-2.0-only
// The microSD slot (SDCC2) as a removable IOBlockStorageDevice. Registers, clocks and the order of steps follow sdhci-msm.c, sdhci.c and the
// MMC core of Linux 7.0.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/param.h>
#include "DragonPcie.h"
#include "QcomRpmh.h"

extern "C" {
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
bool dragon_smmu_stream(uint32_t stream, uint64_t table);
bool dragon_rpmh_find(const char *const *names, QcomRpmhResource *out, unsigned count);
void dragon_rpmh_vote(const uint32_t *address, const uint32_t *value, unsigned count);
}

class DragonSd : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(DragonSd)
  static constexpr uint32_t kBlock = 512, kChunk = 1024 * 1024, kEntries = 340, kDll = 0x200, kVendor = 0x20c;
  enum : uint32_t { kNone = 0, kShort = 0x1a, kBusy = 0x1b, kLong = 9, kOcr = 2 };            // what the card answers
  enum : uint32_t { kFinished = 1, kTransferred = 2, kFailed = 1u << 15 };                      // bits of the interrupt status
  struct __attribute__((packed)) Entry { uint16_t flags, bytes; uint64_t address; };
  static_assert(sizeof(Entry) == 12);
  Mmio regs, gcc, pads, detect;
  QcomRpmhResource rails[2];                                     // the card, its signals
  IOBufferMemoryDescriptor *tableMemory = nullptr, *bounceMemory = nullptr;
  Entry *table = nullptr;
  uint64_t tablePhysical = 0, bouncePhysical = 0;
  uint8_t *bounce = nullptr;
  IOLock *lock = nullptr;
  volatile uint32_t status = 0;
  uint32_t response[4] = {}, address = 0, rate = 0;
  uint64_t blocks = 0;
  bool online = false, ejected = false, byBlock = false, counted = false, readOnly = false, tuned = false, ticking = false, used = false, asleep = false;
  char name[8] = {}, serial[12] = {};

  template <class T> volatile T &at(uint32_t offset) { return *reinterpret_cast<volatile T *>(regs.base + offset); }
  static void interrupt(void *self) {
    auto *sd = static_cast<DragonSd *>(self);
    const uint32_t now = sd->regs.r(0x30);
    sd->regs.w(0x30, now);
    __atomic_or_fetch(&sd->status, now, __ATOMIC_RELEASE);
    thread_wakeup(event_t(&sd->status));
  }
  bool wait(uint32_t wanted, unsigned ms) {
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    for (unsigned i = 0; i < 20 && !(status & (wanted | kFailed)); ++i) IODelay(1);
    while (!(status & (wanted | kFailed)) && mach_absolute_time() < deadline) {
      assert_wait_deadline(event_t(&status), THREAD_UNINT, deadline);
      if (status & (wanted | kFailed)) clear_wait(current_thread(), THREAD_AWAKENED);
      thread_block(THREAD_CONTINUE_NULL);
    }
    return (status & wanted) && !(status & kFailed);
  }
  bool poll(const Mmio &m, uint32_t offset, uint32_t mask, uint32_t want, unsigned us) {
    while ((m.r(offset) & mask) != want) { if (!us--) return false; IODelay(1); }
    return true;
  }
  void resetLines() { at<uint8_t>(0x2f) = 6; for (unsigned i = 0; i < 1000 && (at<uint8_t>(0x2f) & 6); ++i) IODelay(10); }

  // ---- Power and clocks ----
  void rail(unsigned which, uint32_t millivolts) {
    const uint32_t to[] = {rails[which].address, rails[which].address + 8, rails[which].address + 4}, value[] = {millivolts, 7, 1};
    if (millivolts) dragon_rpmh_vote(to, value, 3);
    else dragon_rpmh_vote(to + 2, &millivolts, 1);
  }
  // The controller reports every change of power and signal voltage and waits until the driver confirms it.
  void confirm() {
    uint32_t asked = 0;
    for (unsigned i = 0; i < 500 && !(asked = regs.r(0x240) & 15); ++i) IODelay(10);
    if (!asked) return;
    for (unsigned i = 0; i < 10 && (regs.r(0x240) & asked); ++i) { regs.w(0x248, asked); IODelay(10); }
    regs.w(0x24c, asked & 3 ? 5 : 4);
    regs.update(kVendor, 1u << 16, asked & 5 ? 1u << 16 : 0);
  }
  void tick(bool on) {   // the clock of the card
    if (on == ticking) return;
    gcc.update(0x14004, 1, on);
    poll(gcc, 0x14004, 1u << 31, on ? 0 : 1u << 31, 200);
    ticking = on;
  }
  bool setClock(uint32_t hertz) {
    at<uint16_t>(0x2c) = 0;
    regs.update(0x250, 1u << 3, 0);
    regs.update(kVendor, 3u << 8 | 15u << 18, 2u << 8);
    static const struct { uint32_t hertz, config; } kRates[] = {{400000, 2u << 12 | 23}, {25000000, 6u << 8 | 23}, {50000000, 6u << 8 | 11}, {100000000, 6u << 8 | 5}, {202000000, 2u << 8 | 7}};
    for (const auto &r : kRates) if (r.hertz == hertz) {
      const bool slow = hertz == 400000;
      gcc.w(0x14010, r.config);
      gcc.w(0x14014, slow); gcc.w(0x14018, slow ? 0xfc : 0); gcc.w(0x1401c, slow ? 0xfb : 0);
      gcc.update(0x1400c, 0, 1);
      if (!poll(gcc, 0x1400c, 1, 0, 500)) return false;
    }
    rate = hertz;
    at<uint16_t>(0x2c) = 1;
    unsigned i = 0;
    while (i < 2000 && !(at<uint16_t>(0x2c) & 2)) {IODelay(10); ++i;}
    at<uint16_t>(0x2c) = 7;                                      // "stable" goes away for a moment here: not asked again
    return i < 2000;
  }
  void powerOff() {
    online = tuned = false;
    tick(true);
    at<uint16_t>(0x2c) = 0;
    at<uint8_t>(0x29) = 0;
    confirm();
    rail(1, 0); rail(0, 0);
    tick(false);
  }
  void powerOn() {
    gcc.update(0x14000, 0, 1); IODelay(200);
    gcc.update(0x14000, 1, 0); IODelay(200);
    gcc.update(0x14008, 0, 1);
    gcc.update(0x52028, 0, 1u << 9);                             // GPLL9, the source of 202 MHz
    if (!poll(gcc, 0x1c000, 1u << 31, 1u << 31, 1000)) IOLog("DragonSd: GPLL9 %x\n", gcc.r(0x1c000));
    ticking = false;
    tick(true);
    regs.w(kVendor, 0xa9c);
    at<uint8_t>(0x2f) = 1;
    for (unsigned i = 0; i < 1000 && (at<uint8_t>(0x2f) & 1); ++i) IODelay(10);
    regs.w(0x21c, regs.r(0x40) | 1u << 25 | 1u << 18);           // capabilities this version does not announce itself
    regs.update(kVendor, 0, 1u << 15);
    confirm();
    rail(1, 0); rail(0, 0);                                      // only a card that was without power accepts 1.8 V again
    IOSleep(50);
    rail(0, 2960); rail(1, 2960);
    at<uint8_t>(0x29) = 0x0d;                                    // 3.0 V
    confirm();
    at<uint8_t>(0x28) = 0x18;                                    // ADMA2 with 64-bit addresses
    at<uint8_t>(0x2e) = 15;
    regs.w(0x30, ~0u);
    regs.w(0x34, 0x03ff0003); regs.w(0x38, 0x03ff0003);
    IOSleep(10);
  }

  // ---- Commands ----
  bool command(uint32_t index, uint32_t argument, uint32_t answer, uint16_t mode = 0, unsigned ms = 1000) {
    const bool data = mode & 1, busy = answer == kBusy;
    for (unsigned i = 0; regs.r(0x24) & (data || busy ? 3 : 1); ++i) { if (i == 10000) return false; IODelay(10); }
    // The sampling point follows the data of reads only.
    if (tuned) regs.update(kDll, 1u << 17 | 1u << 19, mode & 0x10 ? 1u << 17 : 1u << 19);
    status = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    regs.w(0x08, argument);
    at<uint16_t>(0x0c) = mode;
    at<uint16_t>(0x0e) = static_cast<uint16_t>(index << 8 | answer | (data ? 0x20 : 0));
    const bool ok = wait(kFinished, 1000) && (!(data || busy) || wait(kTransferred, ms));
    for (unsigned i = 0; i < 4; ++i) response[i] = regs.r(0x10 + 4 * i);
    if (!ok) resetLines();
    return ok;
  }
  bool application(uint32_t index, uint32_t argument, uint32_t answer, uint16_t mode = 0) {
    return command(55, address, kShort) && command(index, argument, answer, mode);
  }
  uint32_t field(unsigned first, unsigned width) const {         // of a long answer, which comes without its lowest byte
    first -= 8;
    const uint64_t words = response[first / 32] | uint64_t(first / 32 < 3 ? response[first / 32 + 1] : 0) << 32;
    return static_cast<uint32_t>(words >> first % 32) & static_cast<uint32_t>((1ull << width) - 1);
  }
  bool small(uint32_t index, uint32_t argument, uint16_t bytes, bool app = false) {   // a short answer on the data lines, into bounce
    table[0] = {0x23, bytes, bouncePhysical};
    regs.w(0x58, static_cast<uint32_t>(tablePhysical)); regs.w(0x5c, static_cast<uint32_t>(tablePhysical >> 32));
    at<uint16_t>(0x04) = bytes; at<uint16_t>(0x06) = 1;
    return app ? application(index, argument, kShort, 0x13) : command(index, argument, kShort, 0x13, 200);
  }
  bool ready(unsigned ms) {                                      // in the state "transfer" and done with programming
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    do {
      if (!command(13, address, kShort)) return false;
      if ((response[0] & 0x1f00) == 0x900) return true;
      IODelay(20);
    } while (mach_absolute_time() < deadline);
    return false;
  }

  // ---- Sampling point for 202 MHz: a delay line with 16 phases ----
  bool lockDll() {
    regs.update(kVendor, 2, 0);
    regs.update(kDll, 1u << 18, 0);
    regs.update(0x254, 0, 1u << 21);
    regs.update(kDll, 0, 1u << 30); regs.update(kDll, 0, 1u << 29);
    regs.update(0x254, 0xffu << 10, (rate * (regs.r(0x254) >> 18 & 1 ? 8ull : 4ull) + 9600000) / 19200000 << 10);
    IODelay(5);
    regs.update(kDll, 1u << 30, 0); regs.update(kDll, 1u << 29, 0);
    regs.update(kDll, 7u << 24, 7u << 24);
    regs.update(0x254, 1u << 21, 0);
    if ((regs.r(0x318) & 0xff) >= 0x71) {
      regs.w(0x388, 0x10800 | 1u << 26 | 1u << 27 | 1u << 29);
      regs.update(0x258, 0xff, 0x10);
    }
    regs.update(kDll, 0, 1u << 16); regs.update(kDll, 0, 1u << 18);
    return poll(regs, 0x208, 1u << 7, 1u << 7, 100);
  }
  bool phase(unsigned p) {
    regs.update(kDll, 1u << 17 | 1u << 18, 1u << 19 | 1u << 16);
    if (!poll(regs, kDll, 1u << 18, 0, 50)) return false;
    regs.update(kDll, 15u << 20, (p ^ p >> 1) << 20);
    regs.update(kDll, 0, 1u << 18);
    if (!poll(regs, kDll, 1u << 18, 1u << 18, 50)) return false;
    regs.update(kDll, 1u << 19, 1u << 17);
    return true;
  }
  bool tune() {
    for (unsigned attempt = 0; attempt < 10; ++attempt) {
      if (!lockDll()) { IOLog("DragonSd: no lock of the delay line, %x\n", regs.r(0x208)); return false; }
      uint32_t good = 0;
      for (unsigned p = 0; p < 16; ++p) if (phase(p) && small(19, 0, 64)) good |= 1u << p;
      if (!good || (good == 0xffff && attempt < 9)) continue;    // all of them good hides where the edge is
      unsigned first = 0, longest = 0;
      for (unsigned p = 0; p < 16; ++p) {                        // the longest run, which may wrap around
        unsigned run = 0;
        while (run < 16 && good >> (p + run) % 16 & 1) ++run;
        if (run > longest) { longest = run; first = p; }
      }
      const unsigned index = longest * 3 / 4, chosen = (first + (index ? index - 1 : 0)) % 16;
      IOLog("DragonSd: phases %04x, chosen %u\n", good, chosen);
      return phase(chosen);
    }
    return false;
  }

  // ---- The card ----
  bool open(bool fast) {
    powerOn();
    address = 0;
    if (!setClock(400000)) return false;
    IOSleep(10);
    command(0, 0, kNone);
    const bool second = command(8, 0x1aa, kShort) && (response[0] & 0xfff) == 0x1aa;
    for (unsigned i = 0;; ++i) {
      if (i == 100 || !application(41, 0xff8000 | (second ? 1u << 30 | 1u << 28 : 0) | (fast ? 1u << 24 : 0), kOcr)) return false;
      if (response[0] >> 31) break;
      IOSleep(10);
    }
    byBlock = response[0] >> 30 & 1;
    const bool low = fast && response[0] >> 24 & 1;
    if (low) {                                                   // signals go from 3 to 1.8 V
      if (!command(11, 0, kShort)) return false;
      at<uint16_t>(0x2c) = 0;
      IODelay(1000);
      if (regs.r(0x24) >> 20 & 15) return false;
      rail(1, 1800);
      at<uint16_t>(0x3e) = at<uint16_t>(0x3e) | 8;
      confirm();
      IOSleep(10);
      if (!setClock(400000)) return false;
      IOSleep(2);
      if ((regs.r(0x24) >> 20 & 15) != 15) return false;
    }
    if (!command(2, 0, kLong)) return false;
    for (unsigned i = 0; i < 5; ++i) name[i] = static_cast<char>(field(96 - 8 * i, 8));
    snprintf(serial, sizeof serial, "%08x", field(24, 32));
    if (!command(3, 0, kShort)) return false;
    address = response[0] & 0xffff0000;
    if (!command(9, address, kLong)) return false;
    blocks = field(126, 2) ? (uint64_t(field(48, field(126, 2) == 2 ? 28 : 22)) + 1) << 10 : uint64_t(field(62, 12) + 1) << (field(47, 3) + 2) << field(80, 4) >> 9;
    readOnly = field(12, 2);
    if (!command(7, address, kBusy) || !small(51, 0, 8, true)) return false;
    counted = bounce[3] & 2;
    const bool wide = bounce[1] & 4, modern = bounce[0] & 15;
    if (wide) { if (!application(6, 2, kShort)) return false; at<uint8_t>(0x28) = at<uint8_t>(0x28) | 2; }
    if (!byBlock && !command(16, kBlock, kShort)) return false;
    // The fastest mode of both sides: 3 is 104 MB/s, 2 is 50, 1 is 25 (12.5 at 3 V is the start).
    uint32_t mode = 0;
    if (modern && wide && small(6, 0xffffff, 64)) {
      const uint32_t can = uint32_t(bounce[12]) << 8 | bounce[13];
      mode = low && can & 8 ? 3 : low && can & 4 ? 2 : can & 2 ? 1 : 0;
      if (mode && (!small(6, 0x80fffff0 | mode, 64) || (bounce[16] & 15) != mode)) return false;
    }
    at<uint16_t>(0x3e) = (at<uint16_t>(0x3e) & ~7) | (low ? mode : 0);
    if (mode) at<uint8_t>(0x28) = at<uint8_t>(0x28) | 4;
    if (mode < 3) { regs.update(kDll, 0, 1u << 30); regs.update(kDll, 0, 1u << 29); }   // the delay line is only for 202 MHz
    if (!setClock(mode == 3 ? 202000000 : mode == 2 ? 100000000 : mode == 1 ? 50000000 : 25000000)) return false;
    if (mode == 3 && !tune()) return false;
    tuned = mode == 3;
    IOLog("DragonSd: %s, %llu MiB, mode %u, %u MHz, %u bits%s\n", name, blocks >> 11, mode, rate / 1000000, wide ? 4 : 1, readOnly ? ", read only" : "");
    return ready(1000);
  }
  bool present() const { return !(detect.r(4) & 1); }
  void tell(IOMediaState state) { messageClients(kIOMessageMediaStateHasChanged, reinterpret_cast<void *>(static_cast<uintptr_t>(state))); }
  void acquire() {                                               // the lock; waits until the system is awake
    IOLockLock(lock);
    while (asleep) IOLockSleep(lock, &asleep, THREAD_UNINT);
  }
  void watch() {
    if (!dragon_smmu_stream(0x4e0, 0)) { IOLog("DragonSd: no SMMU context\n"); return; }
    uint64_t slept = mach_continuous_time() - mach_absolute_time();
    for (bool was = false;; IOSleep(500)) {
      const bool now = present();
      const uint64_t sleep = mach_continuous_time() - mach_absolute_time();
      acquire();
      if (now && was && online && sleep - slept > 24000000 && (tick(true), !ready(100))) was = false;   // another card after system sleep: it has no address
      const bool gone = online && !(now && was);
      if (gone || (!now && ejected)) { if (online) powerOff(); ejected = false; }
      bool came = false;
      if (now && !was) {
        IOLockUnlock(lock);
        if (gone) tell(kIOMediaStateOffline);
        IOSleep(200);                                            // the contacts settle
        acquire();
        came = open(true) || (powerOff(), IOSleep(50), open(false));
        if (came) online = true;
        else { IOLog("DragonSd: the card does not answer, status %x, response %x\n", status, response[0]); powerOff(); }
      }
      if (online && ticking && !used) tick(false);               // idle for half a second
      used = false;
      IOLockUnlock(lock);
      if (gone && !came && !now) tell(kIOMediaStateOffline);
      if (came) tell(kIOMediaStateOnline);
      was = now;
      slept = sleep;
    }
  }
  // Memory of the request goes to the controller as it is; what does not fit its table goes through bounce.
  unsigned describe(IOMemoryDescriptor *buffer, uint64_t offset, uint64_t bytes) {
    unsigned n = 0;
    for (uint64_t done = 0; done < bytes;) {
      IOByteCount length = 0;
      uint64_t physical = buffer->getPhysicalSegment(offset + done, &length, kIOMemoryMapperNone);
      length = MIN(uint64_t(length), bytes - done);
      if (!physical || !length || ((physical | length) & 3)) return 0;
      for (done += length; length; ++n) {
        const uint32_t part = static_cast<uint32_t>(MIN(uint64_t(length), 32768ull));
        if (n == kEntries) return 0;
        table[n] = {0x21, static_cast<uint16_t>(part), physical};
        physical += part; length -= part;
      }
    }
    table[n - 1].flags = 0x23;
    return n;
  }
  bool transfer(IOMemoryDescriptor *buffer, uint64_t offset, uint64_t block, uint32_t bytes, bool write) {
    const uint32_t count = bytes / kBlock;
    const bool direct = describe(buffer, offset, bytes);
    if (!direct) {
      if (write && buffer->readBytes(offset, bounce, bytes) != bytes) return false;
      for (uint32_t i = 0; i * 32768 < bytes; ++i) table[i] = {uint16_t((i + 1) * 32768 >= bytes ? 0x23 : 0x21), uint16_t(MIN(bytes - i * 32768, 32768u)), bouncePhysical + i * 32768};
    }
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
      regs.w(0x58, static_cast<uint32_t>(tablePhysical)); regs.w(0x5c, static_cast<uint32_t>(tablePhysical >> 32));
      at<uint16_t>(0x04) = kBlock; at<uint16_t>(0x06) = static_cast<uint16_t>(count);
      const bool many = count > 1;
      if (many && counted) regs.w(0x00, count);
      // DMA, a block counter, and for several blocks their number (CMD23) or a stop (CMD12) that the controller sends itself.
      const uint16_t mode = static_cast<uint16_t>(3 | (many ? 0x20 | (counted ? 8 : 4) : 0) | (write ? 0 : 0x10));
      const bool ok = command((write ? 24 : 17) + many, static_cast<uint32_t>(byBlock ? block : block * kBlock), kShort, mode, 5000) && !(response[0] & 0xfdffe008 & ~0x2000u);
      if (ok && (!write || ready(1000))) return direct || write || buffer->writeBytes(offset, bounce, bytes) == bytes;
      IOLog("DragonSd: %s of %u at %llu: status %x, response %x, ADMA %x\n", write ? "write" : "read", count, block, status, response[0], regs.r(0x54));
      if (!present()) return false;
      command(12, 0, kBusy);
      if (!ready(1000)) return false;
    }
    return false;
  }

public:
  bool start(IOService *provider) override {
    static const char *const names[] = {"ldoc9", "ldoc6"};
    tableMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, 4096, 0xfffffff000ull);
    bounceMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous, kChunk, 0xfffffff000ull);
    lock = IOLockAlloc();
    if (!IOBlockStorageDevice::start(provider) || !tableMemory || !bounceMemory || !lock || !dragon_rpmh_find(names, rails, 2) ||
        !regs.map(0x8804000, 0x1000) || !gcc.map(0x100000, 0x100000) || !pads.map(0xf1e8000, 0x1000) || !detect.map(0xf100000 + 131 * 0x1000, 0x1000)) return false;
    table = static_cast<Entry *>(tableMemory->getBytesNoCopy()); tablePhysical = tableMemory->getPhysicalAddress();
    bounce = static_cast<uint8_t *>(bounceMemory->getBytesNoCopy()); bouncePhysical = bounceMemory->getPhysicalAddress();
    pads.w(0, 7u << 6 | 3u << 11 | 7u << 3 | 3u << 9 | 7u);      // 16 mA; pull-ups on the command and data lines
    detect.w(0, 0);
    if (armcpu_spi_attach(207 + 32, false, interrupt, this, nullptr, nullptr) != kIOReturnSuccess) return false;
    static const char *const limits[] = {kIOMaximumByteCountReadKey, kIOMaximumByteCountWriteKey};
    for (const char *key : limits) if (OSNumber *n = OSNumber::withNumber(4u << 20, 64)) { setProperty(key, n); n->release(); }
    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSString *bus = OSString::withCString(kIOPropertyPhysicalInterconnectTypeSecureDigital), *place = OSString::withCString(kIOPropertyInternalKey);
    if (protocol && bus && place && protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, bus) && protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, place))
      setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
    OSSafeReleaseNULL(bus); OSSafeReleaseNULL(place); OSSafeReleaseNULL(protocol);
    static IOPMPowerState states[2] = {{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}};
    PMinit();
    getPMRootDomain()->addPowerChild(this);
    registerPowerDriver(this, states, 2);
    registerService();
    thread_t thread = nullptr;
    if (kernel_thread_start([](void *self, wait_result_t) { static_cast<DragonSd *>(self)->watch(); thread_terminate(current_thread()); }, this, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    return true;
  }
  // An interrupt of a transfer that is still going on would panic the sleeping kernel.
  IOReturn setPowerState(unsigned long state, IOService *) override {
    IOLockLock(lock);
    asleep = !state;
    if (asleep && online) tick(false);
    else IOLockWakeup(lock, &asleep, false);
    IOLockUnlock(lock);
    return kIOPMAckImplied;
  }
  IOReturn doEjectMedia() override {
    acquire();
    if (online) powerOff();
    ejected = true;
    IOLockUnlock(lock);
    return kIOReturnSuccess;
  }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("SD Card"); }
  char *getProductString() override { return name; }
  char *getRevisionString() override { return const_cast<char *>(""); }
  char *getAdditionalDeviceInfoString() override { return serial; }
  IOReturn reportBlockSize(UInt64 *value) override { *value = kBlock; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = blocks - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *here, bool *changed) override { *here = online; if (changed) *changed = false; return kIOReturnSuccess; }
  IOReturn reportRemovability(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = readOnly; return kIOReturnSuccess; }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  // A write ends when the card has stored it, there is nothing left to flush.
  IOReturn doSynchronizeCache() override { return online ? kIOReturnSuccess : kIOReturnNotReady; }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageAttributes *, IOStorageCompletion *completion) override {
    if (!buffer || !completion || !completion->action || !count || block >= blocks || count > blocks - block || buffer->getLength() < count * kBlock) return kIOReturnBadArgument;
    const bool write = buffer->getDirection() == kIODirectionOut;
    const uint64_t total = count * kBlock;
    uint64_t done = 0;
    IOReturn result = kIOReturnSuccess;
    while (done < total && !result) {
      const uint32_t bytes = static_cast<uint32_t>(MIN(total - done, uint64_t(kChunk)));
      acquire();
      if (!online) result = kIOReturnNoMedia;
      else {
        tick(used = true);
        if (transfer(buffer, done, block + done / kBlock, bytes, write)) done += bytes;
        else result = kIOReturnIOError;
      }
      IOLockUnlock(lock);
    }
    completion->action(completion->target, completion->parameter, result, done);
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(DragonSd, IOBlockStorageDevice)

void dragonSdStart(IOService *provider)
{
  DragonSd *sd = OSTypeAlloc(DragonSd);
  if (!sd || !sd->init(static_cast<OSDictionary *>(nullptr)) || !sd->attach(provider)) return;
  if (!sd->start(provider)) { IOLog("DragonSd: not started\n"); sd->detach(provider); }
}
