// SPDX-License-Identifier: BSD-2-Clause-Patent
// PCIe root ports 2A (NVMe) and 3A (network): the state left by UEFI, address windows, device configuration.
#pragma once
#include <IOKit/IOLib.h>
#include <machine/machine_routines.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t physical, vm_size_t bytes);

struct Mmio {
  uintptr_t base = 0;
  bool map(uint64_t physical, uint64_t bytes) { base = ml_io_map(physical, bytes); return base != 0; }
  uint32_t r(uint32_t at) const { return *reinterpret_cast<volatile uint32_t *>(base + at); }
  void w(uint32_t at, uint32_t value) const { *reinterpret_cast<volatile uint32_t *>(base + at) = value; }
  void update(uint32_t at, uint32_t clear, uint32_t set) const { w(at, (r(at) & ~clear) | set); }
};

struct DragonPcie {
  // A port is given by its PARF, the start of its window and its clock block in GCC; the window layout is the same.
  const uint64_t kParf, kDbi, kAtu, kConfig, kMemory;
  const uint32_t kClocks;
  static constexpr uint64_t kGcc = 0x100000, kMemoryBytes = 0x1d00000;
  DragonPcie(uint64_t parfBase, uint64_t base, uint32_t clocks)
    : kParf(parfBase), kDbi(base), kAtu(base + 0x1000), kConfig(base + 0x100000), kMemory(base + 0x300000), kClocks(clocks) {}
  Mmio gcc, parf, dbi, atu, config;

  void window(unsigned index, uint32_t type, uint64_t cpu, uint64_t bytes, uint64_t bus) const {
    const uint32_t at = index << 9;
    atu.w(at + 0x08, static_cast<uint32_t>(cpu));
    atu.w(at + 0x0c, static_cast<uint32_t>(cpu >> 32));
    atu.w(at + 0x10, static_cast<uint32_t>(cpu + bytes - 1));
    atu.w(at + 0x14, static_cast<uint32_t>(bus));
    atu.w(at + 0x18, static_cast<uint32_t>(bus >> 32));
    atu.w(at + 0x00, type);
    atu.w(at + 0x04, 1u << 31);
    for (unsigned i = 0; i < 100 && !(atu.r(at + 4) >> 31); ++i) IODelay(100);
  }

  bool linkUp() const { return (dbi.r(0x72c) & (1u << 4)) && !(dbi.r(0x72c) & (1u << 29)); }

  // Configuration of a device on the bus behind the port: window 0 is moved, access goes through config.
  void select(uint32_t bus, uint32_t device, uint32_t function) const {
    window(0, bus > 1 ? 5 : 4, kConfig, 0x10000, static_cast<uint64_t>(bus << 24 | device << 19 | function << 16));
  }
  uint32_t capability(uint8_t id) const {
    uint32_t at = config.r(0x34) & 0xfc;
    for (unsigned i = 0; at && i < 48; ++i, at = config.r(at) >> 8 & 0xfc) if ((config.r(at) & 0xff) == id) return at;
    return 0;
  }

  static uint32_t extended(const Mmio &device, uint16_t id) {
    uint32_t at = 0x100;
    for (unsigned i = 0; at >= 0x100 && i < 48; ++i, at = device.r(at) >> 20) if ((device.r(at) & 0xffff) == id) return at;
    return 0;
  }
  // The link sleeps when idle, down to L1.2 (values of Linux): the port and the device selected in config, the port first.
  void sleepLink(uint32_t threshold, uint32_t powerOn) const {
    const uint32_t express = capability(0x10), here = extended(dbi, 0x1e), there = extended(config, 0x1e);
    if (!express || !here || !there) return;
    parf.update(0x20, 1u << 5, 0);
    dbi.update(0x98, 0, 1u << 10); config.update(express + 0x28, 0, 1u << 10);   // latency reports, L1.2 depends on them
    dbi.w(here + 12, powerOn); config.w(there + 12, powerOn);
    dbi.w(here + 8, threshold | 0x4600); config.w(there + 8, threshold);
    dbi.w(here + 8, threshold | 0x460c); config.w(there + 8, threshold | 12);
    dbi.update(0x80, 3, 2); config.update(express + 0x10, 3, 2);
  }

  // A port left enabled by firmware: DBI and ATU at their usual places, configuration and memory windows.
  bool attach() {
    if (!gcc.map(kGcc, 0x100000)) return false;
    if (!(gcc.r(kClocks + 4) >> 31) || (gcc.r(kClocks + 0x24) >> 31)) {
      IOLog("DragonPcie: %llx powered down by firmware\n", kParf);
      return false;
    }
    if (!parf.map(kParf, 0x3000) || !(parf.r(0x1b0) & (1u << 8))) return false;
    parf.w(0x350, static_cast<uint32_t>(kDbi)); parf.w(0x354, 0);
    parf.w(0x634, static_cast<uint32_t>(kAtu)); parf.w(0x638, 0);
    parf.w(0x358, 0); parf.w(0x35c, 0x1000000 >> 24);
    if (!dbi.map(kDbi, 0x1000) || !atu.map(kAtu, 0x1000) || !config.map(kConfig, 0x1000)) return false;
    IOLog("DragonPcie: %llx port %08x, state %08x/%08x\n", kParf, dbi.r(0), dbi.r(0x728), dbi.r(0x72c));
    if (!linkUp()) return false;
    dbi.w(0x18, 0x00ff0100);
    dbi.w(0x20, bridgeWindow());
    dbi.update(0x04, 0, 6);
    select(1, 0, 0);
    window(1, 0, kMemory, kMemoryBytes, kMemory);
    return true;
  }
  uint32_t bridgeWindow() const {
    return (static_cast<uint32_t>((kMemory + kMemoryBytes - 1) >> 16) & 0xfff0) << 16 | (static_cast<uint32_t>(kMemory >> 16) & 0xfff0);
  }

  // Returns the physical address of the drive's BAR0 or 0.
  uint64_t start() {
    if (!attach()) return 0;
    const uint32_t id = config.r(0);
    if (id == 0xffffffff || config.r(8) >> 8 != 0x010802) {
      IOLog("DragonPcie: no NVMe on the bus: %08x class %08x\n", id, config.r(8));
      return 0;
    }
    config.w(0x10, static_cast<uint32_t>(kMemory) | 4);
    config.w(0x14, 0);
    config.update(0x04, 0, 0x406);
    IOLog("DragonPcie: NVMe %04x:%04x\n", id & 0xffff, id >> 16);
    return kMemory;
  }
};

