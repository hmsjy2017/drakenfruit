// SPDX-License-Identifier: GPL-2.0-only
// Network interfaces en0 and en1: Toshiba TC956x bridge on PCIe 3A, each port has its own MAC (DesignWare XGMAC, a PCIe function) and PHY
// Qualcomm QCA8081, up to 2.5 Gbit/s.
// The family binding comes from ShengEthernet.cpp of the UniXNU-sheng port (82b9ecf). Without a controller en0 stays a stub with no link:
// IOTimeSyncFamily builds its clock from the Ethernet MAC address, and without it clocksyncd is silent and WindowServer waits for it forever.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <kern/thread.h>
#include <sys/errno.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__   // slots 2-5 of IONetworkController
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#pragma clang diagnostic pop
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread_call.h>
#include <net/kpi_interface.h>
#include <sys/kpi_mbuf.h>
#include "DragonPcie.h"

extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);

// Hardware side of one port: PCIe, the path to the PHY and one ring each for receive and transmit. Packets are copied through permanent buffers.
class Tc956x {
  struct Descriptor { volatile uint32_t w[4]; };
  static constexpr uint32_t kCount = 512, kBuffer = 2048, kMsi = 312 + 32, kOwn = 1u << 31, kLast = 1u << 28, kFirst = 1u << 29;
  static constexpr uint32_t kPhy = 0x1c;
  static uint32_t load;       // packets received in this second by both ports
  static bool awake;
  static Tc956x *chips[2];   // running ports; the PCIe and bridge setup they share is done by port 0
  uint32_t port = 0, kMac = 0x40000, kXpcs = 0x43a00, kPma = 0x44000, kEmac = 0x1070, kMsigen = 0xf000, kClock = 0x1004, kReset = 0x1008;
  static constexpr uint64_t kBus = 0x1000000000ull;   // address of board memory as seen by MAC
  DragonPcie own{0x1c10000, 0x34000000, 0xa0000}, *pcie = &own;
  Mmio sfr, bridge;
  Descriptor *rx = nullptr, *tx = nullptr;
  uint8_t *data = nullptr;
  uint64_t physical = 0;
  uint32_t rxAt = 0, txAt = 0, mss = 0;
  IOLock *txLock = nullptr;
  thread_call_t receiver = nullptr;

  static void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
  uint64_t bufferAt(uint32_t i) const { return kBus + physical + 0x4000 + i * uint64_t(kBuffer); }   // receive first, then transmit
  uint32_t mac(uint32_t at) const { return sfr.r(kMac + at); }
  void mac(uint32_t at, uint32_t value) const { sfr.w(kMac + at, value); }
  bool wait(uint32_t at, uint32_t mask, uint32_t value) const {
    for (unsigned i = 0; i < 20000; ++i) { if ((sfr.r(at) & mask) == value) return true; IODelay(10); }
    IOLog("DragonEthernet: register %x = %08x, expected %x/%x\n", at, sfr.r(at), value, mask);
    return false;
  }
  uint32_t pcs(uint32_t device, uint32_t reg) const { sfr.w(kXpcs + 0x3fc, (device << 16 | reg) >> 8); return sfr.r(kXpcs + (reg & 0xff) * 4); }
  void pcs(uint32_t device, uint32_t reg, uint32_t value) const { sfr.w(kXpcs + 0x3fc, (device << 16 | reg) >> 8); sfr.w(kXpcs + (reg & 0xff) * 4, value); }
  void fill(uint32_t i) const {
    const uint64_t at = bufferAt(i);
    rx[i].w[0] = uint32_t(at); rx[i].w[1] = uint32_t(at >> 32); rx[i].w[2] = 0;
    barrier();
    // An interrupt for every packet; under load only the timer of register 0x313c. Without it each packet woke four threads and was acknowledged:
    // 2 cores at 2.5 Gbit/s instead of 0.4.
    rx[i].w[3] = kOwn | (awake ? 0 : 1u << 30);
  }
  static void interrupt(void *self) {   // MSI message = port number
    const Mmio &dbi = static_cast<Tc956x *>(self)->own.dbi;
    const uint32_t status = dbi.r(0x830);
    dbi.w(0x830, status);
    for (unsigned i = 0; i < 2; ++i) if (chips[i] && (status >> i & 1)) thread_call_enter(chips[i]->receiver);
  }

  bool findBridge() {
    if (!pcie->attach()) return false;
    pcie->dbi.update(0x80, 3, 0);   // no ASPM until the bridge is set up
    const struct { uint8_t bus, device; uint32_t buses; } bridges[] = {{1, 0, 0x00050201}, {2, 3, 0x00050502}};
    for (const auto &b : bridges) {
      pcie->select(b.bus, b.device, 0);
      if (pcie->config.r(0) != 0x06231179) { IOLog("DragonEthernet: bridge %u:%u = %08x\n", b.bus, b.device, pcie->config.r(0)); return false; }
      pcie->config.w(0x18, b.buses);
      pcie->config.w(0x20, pcie->bridgeWindow());
      pcie->config.w(0x24, 0x0000fff0);
      pcie->config.update(0x04, 0, 6);
    }
    if (const uint32_t express = pcie->capability(0x10)) pcie->config.update(express + 0x10, 0, 3);   // sleeping links save 2 W
    pcie->select(1, 0, 0);
    pcie->sleepLink(0x404b0000, 0);
    return true;
  }
  bool findController() {
    const uint32_t memory = uint32_t(pcie->kMemory) + 0x100000 + port * 0x400000;   // BAR 4 is aligned to 2 MiB
    pcie->select(5, 0, port);
    if (pcie->config.r(0) != 0x02201179) { IOLog("DragonEthernet: controller %u = %08x\n", port, pcie->config.r(0)); return false; }
    const uint32_t bars[] = {memory + 0x200000, memory + 0x280000, memory};
    pcie->config.update(0x04, 6, 0);
    for (unsigned i = 0; i < 3; ++i) { pcie->config.w(0x10 + 8 * i, bars[i]); pcie->config.w(0x14 + 8 * i, 0); }
    pcie->config.update(0x04, 0, 0x406);
    if (const uint32_t express = pcie->capability(0x10)) {
      pcie->config.update(express + 8, 1u << 11 | 0xf0000, 0);   // snoop for all accesses
      pcie->config.update(express + 0x10, 0, 3);
    }
    return sfr.map(memory, 0x50000) && bridge.map(memory + 0x200000, 0x4000);
  }
  bool attachInterrupt() {
    const uint32_t msi = pcie->capability(5);
    if (!msi) return false;
    chips[port] = this;
    if (port) {
      configureMsi(msi);
      return true;
    }
    if (armcpu_spi_attach(kMsi, false, interrupt, this, nullptr, nullptr) != kIOReturnSuccess) return false;
    // The root port intercepts a write to this address, it never reaches memory.
    pcie->dbi.w(0x820, uint32_t(physical)); pcie->dbi.w(0x824, uint32_t(physical >> 32));
    pcie->dbi.w(0x830, ~0u); pcie->dbi.w(0x82c, 0); pcie->dbi.w(0x828, 3);
    configureMsi(msi);
    return true;
  }
  void configureMsi(uint32_t msi) const {
    pcie->config.w(msi + 4, pcie->dbi.r(0x820)); pcie->config.w(msi + 8, pcie->dbi.r(0x824)); pcie->config.w(msi + 12, port);
    pcie->config.update(msi, 7u << 20, 1u << 16);
  }
  // Bridge: turn off what is not needed, enable the MSI block, open the window to board memory.
  void startBridge() const {
    sfr.update(0x1008, 0, 1u << 0 | 1u << 1 | 1u << 4 | 1u << 16 | 1u << 18);
    sfr.update(0x1004, 1u << 0 | 1u << 4 | 1u << 13 | 1u << 16 | 1u << 18 | 7u << 24, 0);
    const uint32_t translation[] = {35u << 1 | 1, uint32_t(kBus >> 32), 0, 0, 0};
    for (unsigned i = 0; i < 20; ++i) if (i % 8 < 5) bridge.w(0x800 + 4 * i, i < 5 ? translation[i] : 0);
    sfr.update(0x1004, 0, 1u << 18);
    sfr.update(0x1008, 1u << 18, 0);
  }
  bool startPma() const {
    sfr.update(kReset, 0, 1u << 30);
    sfr.w(kPma + 0x1b8, 0);
    for (unsigned i = 0; i < 5; ++i) {   // reference clock from the input CLK_REF_I
      sfr.w(kPma + 0x1080 + i * 0x14, 0); sfr.w(kPma + 0x1090 + i * 0x14, 0);
      sfr.w(kPma + 0x1888 + i * 8, 0x1ef04);
    }
    sfr.update(kReset, 1u << 30, 0);
    return wait(kEmac, 1u << 21, 1u << 21);
  }
  // Speed in Mbit/s: clock selection, PMA, PCS and MAC.
  bool setSpeed(uint32_t speed) const {
    const uint32_t select = speed == 2500 ? 4 : speed == 1000 ? 5 : speed == 100 ? 6 : 7, macSelect = speed == 2500 ? 2 : speed == 1000 ? 3 : speed == 100 ? 4 : 7;
    mac(0, mac(0) & ~1u); mac(4, mac(4) & ~1u);
    sfr.update(kEmac, 0x7f, 1u << 8 | 1u << 4 | select);
    if (!startPma()) return false;
    sfr.update(kReset, 1u << 31, 0);
    pcs(0x1f, 0, 0x8000);
    for (unsigned i = 0; i < 100 && (pcs(0x1f, 0) & 0x8000); ++i) IODelay(1000);
    if (pcs(3, 8) & 1) pcs(3, 7, 4);   // move the PCS away from 10GBASE-R
    pcs(0x1f, 0, pcs(0x1f, 0) & ~0x1000u);
    pcs(0x1f, 0x8001, (pcs(0x1f, 0x8001) & ~0xeu) | 4);
    pcs(0x1f, 0x8000, (pcs(0x1f, 0x8000) & ~0x204u) | (speed == 2500 ? 4 : 0));
    pcs(0x1f, 0, 0x100u | (speed == 100 ? 0x2000 : speed == 10 ? 0 : 0x40) | (speed == 2500 ? 0 : 0x1000));
    mac(4, 0x3ff002c1);
    mac(0, macSelect << 29 | 0x10001);
    return true;
  }
  // Clause 22, read only.
  uint32_t phy(uint32_t reg) const {
    mac(0x220, 1u << kPhy);
    mac(0x200, kPhy << 16 | reg);
    mac(0x204, 1u << 22 | 3u << 16);
    for (unsigned i = 0; i < 20 && (mac(0x204) & 1u << 22); ++i) IOSleep(1);
    return mac(0x204) & 0xffff;
  }

  // Under load the link must not sleep: while it wakes, the 32 KiB queue fills up and packets are lost here or, after our pause frame, in the switch.
  void keepAwake(bool on) const { awake = on; pcie->dbi.update(0x80, 3, on ? 0 : 2); }

public:
  uint32_t speed = 0;

  bool start(uint32_t index, const uint8_t address[6], thread_call_t call) {
    receiver = call;
    if ((port = index)) {
      if (!chips[0]) return false;
      pcie = &chips[0]->own;
      kMac += 0x8000; kXpcs += 0x8000; kPma += 0x8000; kEmac += 4; kMsigen += 0x100; kClock += 8; kReset += 8;
    }
    IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
                                                                             0x4000 + 2 * kCount * kBuffer, 0x4000);
    txLock = IOLockAlloc();
    if (!txLock || !memory || memory->prepare() != kIOReturnSuccess) return false;
    physical = memory->getPhysicalSegment(0, nullptr, 0);
    data = static_cast<uint8_t *>(memory->getBytesNoCopy());
    bzero(data, 0x4000);
    rx = reinterpret_cast<Descriptor *>(data); tx = rx + kCount;
    data += 0x4000;
    for (uint32_t i = 0; i < kCount; ++i) fill(i);
    if ((!port && !findBridge()) || !findController()) return false;

    if (!port) startBridge();
    sfr.w(kMsigen, 0);

    // MAC through a reset; the PHY is reset by the bridge GPIO with the number of the port.
    sfr.update(kReset, 0, 1u << 7 | 3u << 30);
    sfr.update(kClock, 1u << 7 | 1u << 14 | 7u << 29 | port << 15, 0);
    sfr.update(0x1210, 1u << port, 0);
    sfr.update(0x1208, 1u << port, 0);
    IOSleep(12);
    sfr.update(0x1210, 0, 1u << port);
    IOSleep(70);
    sfr.update(kClock, 0, 1u << 7 | 1u << 14 | 1u << 31 | port << 15);
    sfr.update(kEmac, 0x7f, 1u << 8 | 1u << 4 | 4);
    sfr.update(kReset, 1u << 7, 0);
    if (!startPma()) return false;
    sfr.update(kReset, 1u << 31, 0);
    mac(0x3000, mac(0x3000) | 1);
    if (!wait(kMac + 0x3000, 1, 0)) return false;

    mac(0x3000, mac(0x3000) | 1u << 12);                                  // separate interrupt lines per channel
    mac(0x3004, 0x1f1f88ff);                                              // AXI: 32 outstanding requests, all lengths, 64-bit address
    mac(0x3040, 0x3fffffff); mac(0x3044, 0x3fffffff);
    mac(0x3100, 1u << 16);
    const uint64_t rings = kBus + physical;
    mac(0x3110, uint32_t(rings >> 32)); mac(0x3114, uint32_t(rings) + kCount * 16);
    mac(0x3118, uint32_t(rings >> 32)); mac(0x311c, uint32_t(rings));
    mac(0x3130, kCount - 1); mac(0x3134, 3u << 24 | (kCount - 1));
    mac(0x3138, 0xc0c0);                                                  // receive only
    mac(0x313c, 100);                                                     // about 0.25 ms from a packet without an interrupt of its own
    mac(0x1100, 0x007f000a);                                              // queues: 32 KiB, store and forward
    mac(0x1150, 0x000e000c); mac(0x1140, 0x007f00a0);
    mac(0xa0, 2);
    mac(0x70, 0); mac(0x90, 1);                                           // no pause frames: a sleeping or hung board sends them without end, and the switch stalls for everybody
    mac(0x08, 1u << 4);                                                   // all multicast packets
    mac(0x300, 1u << 31 | address[4] | address[5] << 8);   // the address is latched by the write of the low part
    mac(0x304, address[0] | address[1] << 8 | address[2] << 16 | uint32_t(address[3]) << 24);
    mac(0xb4, 0);
    if (!attachInterrupt()) return false;
    mac(0x3108, 32u << 16 | kBuffer << 1 | 1);
    mac(0x3104, 32u << 16 | 1u << 12 | 1);
    mac(0x312c, uint32_t(rings) + kCount * 16);
    sfr.w(kMsigen + 0xc, 1);
    sfr.w(kMsigen, 1u << 11);
    IOLog("DragonEthernet: port %u, XGMAC %x, PHY %04x:%04x\n", port, mac(0x110), phy(2), phy(3));
    return true;
  }

  // Once a second: the new speed or 0; -1 if nothing changed.
  int poll() {
    if (!port) { if (awake && load < 5000) keepAwake(false); load = 0; }
    const uint32_t status = phy(0x11), code = status >> 7 & 7;
    const uint32_t now = (status & (1u << 10)) && (status & (1u << 11)) ? (code == 4 ? 2500 : code == 2 ? 1000 : code == 1 ? 100 : 10) : 0;
    if (now == speed) return -1;
    if (now && !setSpeed(now)) return -1;
    speed = now;
    IOLog("DragonEthernet: port %u, link %u Mbit/s, PHY %04x, PCS %04x\n", port, now, status, pcs(0x1f, 1));
    return int(now);
  }
  void promiscuous(bool on) const { if (sfr.base) mac(0x08, 1u << 4 | (on ? 1 : 0)); }

  // Before a reboot: the device is not reset with the processor and would keep writing to memory.
  static void quiesceAll() { for (unsigned i = 0; i < 2; ++i) if (chips[i]) chips[i]->quiesce(); }
  void quiesce() const {
    sfr.w(kMsigen, 0);
    pcie->select(5, 0, port);
    pcie->config.update(0x04, 4, 0);
    mac(0x3000, 1);
    IODelay(1000);
  }

  // A packet takes up to 35 descriptors. All are checked: the first one of a packet is released last. A full ring looks empty to the DMA, so some stay unused.
  bool full() const {
    for (uint32_t i = 0; speed && i < 40; ++i) if (tx[(txAt + i) % kCount].w[3] & kOwn) return true;
    return false;
  }
  bool send(mbuf_t packet, bool checksum) {
    const size_t bytes = mbuf_pkthdr_len(packet);
    mbuf_tso_request_flags_t tso = 0;
    uint32_t size = 0;
    mbuf_get_tso_requested(packet, &tso, &size);
    if (!speed || bytes > (tso ? 0x10000 + 14 : kBuffer)) return false;
    IOLockLock(txLock);
    const bool free = !full();
    if (free) {
      uint32_t flags = uint32_t(bytes) | (checksum ? 3u << 16 : 0), head = kBuffer;
      if (tso) {   // the MAC cuts the packet into segments; the first descriptor holds only the headers
        uint8_t h[14 + 40 + 20];
        mbuf_copydata(packet, 0, sizeof h, h);
        const uint32_t at = 14 + (tso & MBUF_TSO_IPV6 ? 40 : (h[14] & 15) * 4), words = h[at + 12] >> 4;
        head = at + words * 4;
        flags = 1u << 18 | words << 19 | uint32_t(bytes - head);
        if (size != mss) {
          Descriptor &d = tx[txAt];
          mss = size;
          d.w[0] = 0; d.w[1] = 0; d.w[2] = size;
          barrier();
          d.w[3] = kOwn | 1u << 30 | 1u << 26;
          txAt = (txAt + 1) % kCount;
        }
      }
      Descriptor &first = tx[txAt];
      for (size_t done = 0, part = min(size_t(head), bytes); done < bytes; done += part, part = min(size_t(kBuffer), bytes - done)) {
        Descriptor &d = tx[txAt];
        mbuf_copydata(packet, done, part, data + (kCount + txAt) * uint64_t(kBuffer));
        const uint64_t at = bufferAt(kCount + txAt);
        d.w[0] = uint32_t(at); d.w[1] = uint32_t(at >> 32); d.w[2] = uint32_t(part);
        d.w[3] = (done ? kOwn : kFirst | flags) | (done + part == bytes ? kLast : 0);
        txAt = (txAt + 1) % kCount;
      }
      barrier();
      first.w[3] = first.w[3] | kOwn;
      barrier();
      mac(0x3124, uint32_t(physical) + (kCount + txAt) * 16);
    }
    IOLockUnlock(txLock);
    return free;
  }

  void receive(IOEthernetInterface *interface, IONetworkController *controller) {
    mac(0x3160, mac(0x3160));
    uint32_t count = 0, packets = 0, octets = 0, errors = 0;
    for (; count < kCount && !(rx[rxAt].w[3] & kOwn); ++count) {
      __asm__ volatile("dmb ld" ::: "memory");
      const uint32_t status = rx[rxAt].w[3], bytes = status & 0x3fff;
      unsigned chunks = 1;
      mbuf_t packet = nullptr;
      if (interface && (status & kLast) && !(status & (1u << 30 | 1u << 15)) && bytes > 18 && bytes <= kBuffer &&
          mbuf_allocpacket(MBUF_DONTWAIT, bytes + 2, &chunks, &packet) == 0) {
        const size_t length = bytes - 4;   // without the frame checksum
        uint8_t *to = static_cast<uint8_t *>(mbuf_data(packet)) + 2;
        memcpy(to, data + rxAt * uint64_t(kBuffer), length);
        mbuf_setdata(packet, to, length);
        mbuf_pkthdr_setlen(packet, length);
        using C = IONetworkController;
        const uint32_t type = status >> 20 & 15;   // a wrong checksum sets the error bit
        const uint32_t good = type == 1 ? C::kChecksumIP | C::kChecksumTCP : type == 2 ? C::kChecksumIP | C::kChecksumUDP :
          type == 9 ? C::kChecksumTCPIPv6 : type == 10 ? C::kChecksumUDPIPv6 : 0;
        if (good) controller->setChecksumResult(packet, C::kChecksumFamilyTCPIP, good, good);
        interface->inputPacket(packet, 0, IONetworkInterface::kInputOptionQueuePacket);
        ++packets; octets += uint32_t(length);
      } else ++errors;
      fill(rxAt);
      rxAt = (rxAt + 1) % kCount;
    }
    if ((load += count) >= 5000 && !awake) keepAwake(true);
    if (count) {
      barrier();
      // Always the end of the ring: after an overrun the DMA waits at rxAt, and a tail equal to its position means "no buffers" to it.
      mac(0x312c, uint32_t(physical) + kCount * 16);
      if (interface) {
        interface->flushInputQueue();
        ifnet_stat_increment_in(interface->getIfnet(), packets, octets, errors);
      }
    }
    sfr.w(kMsigen + 0xc, 1);   // allow MSI again; if an event is pending it comes at once
  }
};

static_assert(sizeof(IOEthernetController) == DRAGON_ETHERNET_CONTROLLER_SIZE, "IOEthernetController as in the collection");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void dragon_ethernet_init(void) __asm__("__GLOBAL__sub_I_DragonEthernet.cpp");

Tc956x *Tc956x::chips[2];
uint32_t Tc956x::load;
bool Tc956x::awake;
void dragonEthernetQuiesce() { Tc956x::quiesceAll(); }

class DragonEthernet : public IOEthernetController {
  OSDeclareDefaultStructors(DragonEthernet)
  IOEthernetInterface *interface = nullptr;
  uint8_t address[6] = {};
  Tc956x chip;
  bool present = false, enabled = false;
  thread_call_t receiver = nullptr, monitor = nullptr;

  static void receive(thread_call_param_t self, thread_call_param_t) {
    auto *n = static_cast<DragonEthernet *>(self);
    n->chip.receive(n->enabled ? n->interface : nullptr, n);
  }
  static void watch(thread_call_param_t self, thread_call_param_t) {
    auto *n = static_cast<DragonEthernet *>(self);
    if (n->chip.poll() >= 0) n->linkChanged();
    uint64_t deadline;
    clock_interval_to_deadline(1, kSecondScale, &deadline);
    thread_call_enter_delayed(n->monitor, deadline);
  }
  void linkChanged() {
    const uint32_t speed = chip.speed;
    setLinkStatus(kIONetworkLinkValid | (speed ? kIONetworkLinkActive : 0), getSelectedMedium(), speed * 1000000ull);
  }

public:
  uint32_t port = 0;
  bool isPresent() const { return present; }
  bool start(IOService *provider) override;
  // Waiting for IOBSD in the family's start can loop on our own provider; IOBSD already exists by now.
  UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait | kIONetworkFeatureTSOIPv4 | kIONetworkFeatureTSOIPv6; }
  IOReturn getChecksumSupport(UInt32 *mask, UInt32 family, bool) override {
    if (family != kChecksumFamilyTCPIP) return kIOReturnUnsupported;
    *mask = kChecksumIP | kChecksumTCP | kChecksumUDP | kChecksumTCPIPv6 | kChecksumUDPIPv6;
    return kIOReturnSuccess;
  }
  IOReturn getHardwareAddress(IOEthernetAddress *out) override { memcpy(out->bytes, address, sizeof(address)); return kIOReturnSuccess; }
  IOReturn enable(IONetworkInterface *i) override { enabled = true; linkChanged(); return i->startOutputThread(); }
  IOReturn disable(IONetworkInterface *i) override { i->stopOutputThread(); enabled = false; return kIOReturnSuccess; }
  // The stack keeps the queue and slows TCP down when it grows; with a ring that drops, every burst cost retransmissions.
  bool configureInterface(IONetworkInterface *i) override { return IOEthernetController::configureInterface(i) && i->configureOutputPullModel(0) == kIOReturnSuccess; }
  IOReturn outputStart(IONetworkInterface *i, IOOptionBits) override {   // on a thread of its own, so it may wait: 1 ms is 200 packets of 512
    while (present && chip.full()) IOSleep(1);
    mbuf_t packet = nullptr;
    const IOReturn result = i->dequeueOutputPackets(1, &packet);
    if (result != kIOReturnSuccess || !packet) return result;
    UInt32 checksums = 0;
    getChecksumDemand(packet, kChecksumFamilyTCPIP, &checksums);
    const bool ok = present && chip.send(packet, checksums);
    freePacket(packet);
    ifnet_stat_increment_out(i->getIfnet(), ok, 0, !ok);
    return kIOReturnSuccess;
  }
  IOReturn setPromiscuousMode(bool on) override { chip.promiscuous(on); return kIOReturnSuccess; }
  IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(DragonEthernet, IOEthernetController)

// Locally administered address from /chosen/unique-chip-id: made by a clean installation, kept by updates.
static bool boardAddress(uint8_t mac[6], uint32_t port)
{
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
  uint64_t seed = 0;
  if (id && id->getLength() >= sizeof(seed)) memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
  OSSafeReleaseNULL(chosen);
  uint64_t hash = 0xcbf29ce484222325ull;
  for (unsigned i = 0; i < 8; ++i) hash = (hash ^ (seed >> 8 * i & 0xff)) * 0x100000001b3ull;
  memcpy(mac, &hash, 6);
  mac[0] = static_cast<uint8_t>((mac[0] & 0xfe) | 2);
  mac[5] ^= uint8_t(port);
  return seed != 0;
}

bool DragonEthernet::start(IOService *provider)
{
  if (!boardAddress(address, port) || !IOEthernetController::start(provider)) return false;
  OSDictionary *media = OSDictionary::withCapacity(1);
  IONetworkMedium *medium = IONetworkMedium::medium(kIOMediumEthernetAuto, 0);
  const bool ok = media && medium && IONetworkMedium::addMedium(media, medium) && publishMediumDictionary(media) &&
    setSelectedMedium(IONetworkMedium::getMediumWithType(getMediumDictionary(), kIOMediumEthernetAuto));
  OSSafeReleaseNULL(medium);
  OSSafeReleaseNULL(media);
  if (!ok) return false;
  setProperty("IOBuiltin", true);
  if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&interface))) return false;
  receiver = thread_call_allocate_with_options(receive, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
  monitor = thread_call_allocate_with_options(watch, this, THREAD_CALL_PRIORITY_LOW, THREAD_CALL_OPTIONS_ONCE);
  present = receiver && monitor && chip.start(port, address, receiver);
  if (present) thread_call_enter(monitor);
  else IOLog("DragonEthernet: controller not started, port %u has no link\n", port);
  return true;
}

static void startEthernet(void *, wait_result_t)
{
  const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
  void *handle = loaded == kOSReturnSuccess || loaded == kOSKextReturnStartStopError ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
  if (!handle) IOLog("DragonEthernet: IONetworkingFamily 0x%x\n", loaded);
  else {
    dragon_ethernet_init();
    IOService *provider = IOService::getPlatform();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) IOLog("DragonEthernet: postModLoad\n");
    else for (uint32_t port = 0, next = 1; port < 2 && next; ++port) {
      DragonEthernet *controller = OSTypeAlloc(DragonEthernet);
      next = 0;
      if (controller && controller->init(nullptr) && controller->attach(provider)) {
        controller->port = port;
        if (controller->start(provider)) { controller->registerService(); next = controller->isPresent(); }
        else { IOLog("DragonEthernet: not started\n"); controller->detach(provider); }
      }
      OSSafeReleaseNULL(controller);
    }
  }
  thread_terminate(current_thread());
}

// Called from vendor/sheng/LegacyDisplayProbe.cpp after the appearance of IOBSD.
extern "C" void dragon_usb_probe(void);
extern "C" void sheng_adsp_probe(void);
extern "C" void native_keystore_probe(void);
extern "C" void sheng_fp_publish_platform_properties(void);
extern "C" void dragon_audio_probe(void);
extern "C" void dragon_video_probe(void);
extern "C" void dragon_display_probe(void);
extern "C" void dragon_wifi_probe(void);
extern "C" void dragon_bluetooth_probe(void);
extern "C" void dragon_devices_probe(void)
{
  native_keystore_probe();
  sheng_adsp_probe();
  sheng_fp_publish_platform_properties();   // serial number in the root of the device tree
  dragon_audio_probe();
  dragon_display_probe();
  dragon_usb_probe();
  dragon_bluetooth_probe();
  dragon_wifi_probe();
  dragon_video_probe();
  thread_t thread = nullptr;
  if (kernel_thread_start(startEthernet, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
