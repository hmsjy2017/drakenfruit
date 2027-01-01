// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wi-Fi: MT7922 or WCN6855 hw2.1 in the M.2 E-key slot, PCIe 4. The driver and mac80211 come from Linux (device/wifi), this file supports them:
// registers, DMA memory, interrupt, firmware files, work thread.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include "DragonPcie.h"
#include "nw_abi.h"
#include "../wifi/dispatch/dispatch.h"
#include "nw_control_endpoint.h"
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/errno.h>

extern "C" {
vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned);
void ml_io_unmap(vm_offset_t, vm_size_t);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
void sheng_ethernet_probe(void);
void sheng_wifi_net_start(const uint8_t address[6]);
bool dragon_wifi_address(uint8_t address[6]);
bool sheng_ethernet_awdl_mac(uint8_t out[6]);
void sheng_wifi_awdl_start(const uint8_t address[6]);
void dragon_bluetooth_absent(void);
void _disable_preemption(void);
void _enable_preemption(void);
}

namespace {
constexpr uint32_t kMsi = 141 + 32;
constexpr uint64_t kBus = 0xc0000000;                      // the module has 32 address bits: the port window translates these addresses to our buffer
constexpr uint32_t kMsiAddress = 0xbfff0000;               // the port turns a write here into an interrupt; outside the DMA window
bool gQualcomm;
unsigned gBlockLimit, gPoolBytes;
DragonPcie gPcie{0x1c00000, 0x30000000, 0x6b000};
Mmio gBar;
uint8_t *gMemory;
volatile uint32_t gPending, gWake;
bool gInterrupts;

// DMA memory: blocks in a row, first fit.
struct Block { uint32_t at, size; bool used; } *gBlocks;
unsigned gCount;
void *dmaAlloc(size_t bytes, uint64_t *bus)
{
  bytes = bytes >= 4096 ? round_page(bytes) : (bytes + 63) & ~63ul;
  const uint32_t align = bytes >= 4096 ? 16384 : 64;
  for (unsigned i = 0; i < gCount; ++i) {
    const Block b = gBlocks[i];
    const uint32_t at = (b.at + align - 1) & ~(align - 1), before = at - b.at;
    if (b.used || b.size < before + bytes) continue;
    const uint32_t after = b.size - before - uint32_t(bytes);
    const unsigned extra = (before != 0) + (after != 0);
    if (gCount + extra > gBlockLimit) break;
    memmove(&gBlocks[i + extra], &gBlocks[i], (gCount - i) * sizeof(Block));
    gCount += extra;
    if (before) gBlocks[i++] = {b.at, before, false};
    gBlocks[i] = {at, uint32_t(bytes), true};
    if (after) gBlocks[i + 1] = {at + uint32_t(bytes), after, false};
    bzero(gMemory + at, bytes);
    *bus = kBus + at;
    return gMemory + at;
  }
  IOLog("DragonWifi: out of DMA memory: %zu\n", bytes);
  return nullptr;
}
void dmaFree(size_t, void *address, uint64_t)
{
  const uint32_t at = uint32_t(static_cast<uint8_t *>(address) - gMemory);
  unsigned low = 0, high = gCount;
  while (high - low > 1) { const unsigned middle = (low + high) / 2; (gBlocks[middle].at <= at ? low : high) = middle; }
  if (gBlocks[low].at != at || !gBlocks[low].used) return;
  gBlocks[low].used = false;
  auto join = [](unsigned i) {
    if (i + 1 >= gCount || gBlocks[i].used || gBlocks[i + 1].used) return;
    gBlocks[i].size += gBlocks[i + 1].size;
    memmove(&gBlocks[i + 1], &gBlocks[i + 2], (gCount - i - 2) * sizeof(Block));
    --gCount;
  };
  join(low);
  if (low) join(low - 1);
}
uint64_t dmaMap(void *address, size_t, int)
{
  const size_t at = static_cast<uint8_t *>(address) - gMemory;
  return at < gPoolBytes ? kBus + at : 0;
}

void *heapAlloc(size_t bytes)
{
  auto *p = static_cast<size_t *>(IOMallocData(bytes + 16));
  if (!p) return nullptr;
  *p = bytes + 16;
  return p + 2;
}
void heapFree(void *address) { if (size_t *p = static_cast<size_t *>(address)) IOFreeData(p - 2, p[-2]); }

uint64_t nowNs() { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns; }
uint64_t bootNs() { uint64_t ns; absolutetime_to_nanoseconds(mach_continuous_time(), &ns); return ns; }
uint64_t nowMs() { return nowNs() / 1000000; }
void wake() { __atomic_store_n(&gWake, 1u, __ATOMIC_RELEASE); thread_wakeup(event_t(&gWake)); }
void rest(unsigned ms)
{
  if (!gInterrupts) return IOSleep(ms);
  assert_wait_timeout(event_t(&gWake), THREAD_UNINT, ms, NSEC_PER_MSEC);
  if (__atomic_load_n(&gWake, __ATOMIC_ACQUIRE)) clear_wait(current_thread(), THREAD_AWAKENED); else thread_block(THREAD_CONTINUE_NULL);
  __atomic_store_n(&gWake, 0u, __ATOMIC_RELEASE);
}
void poll()
{
  if (const uint32_t pending = __atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL)) nw_wifi_irq_pending(pending);
  nw_wifi_poll();
}
void interrupt(void *)
{
  const uint32_t status = gPcie.dbi.r(0x830);
  gPcie.dbi.w(0x830, status);
  __atomic_fetch_or(&gPending, status, __ATOMIC_RELEASE);
  wake();
}
void print(int level, const char *line) { if (level < 7) IOLog("DragonWifi: %s\n", line); }
void halt() { IOLog("DragonWifi: stopped\n"); for (;;) IOSleep(1000000); }

int firmware(const char *name, const uint8_t **data, size_t *size)
{
  char path[128];
  const bool ath = !strncmp(name, "ath11k/", 7);
  void *file = nullptr;
  uint64_t bytes = 0;
  for (const char *p = name; *p; ++p) if (*p == '/') name = p + 1;
  snprintf(path, sizeof path, ath ? "/private/var/ngpu/fw/q8b11/%s" : "/private/var/ngpu/fw/%s", name);
  if (sheng_fw_open(path, &file, &bytes)) return -1;
  if (!bytes || bytes > (16u << 20)) { sheng_fw_close(file); return -1; }
  auto *copy = static_cast<uint8_t *>(IOMallocData(bytes));   // read once, stays until power-off
  const int error = copy ? sheng_fw_read(file, 0, copy, bytes) : -1;
  sheng_fw_close(file);
  if (error) { if (copy) IOFreeData(copy, bytes); return -1; }
  *data = copy; *size = bytes;
  return 0;
}

int configRead(int at, int size, uint32_t *value)
{
  const uint32_t from = at < 0 ? gPcie.capability(0x10) + (at & 0xfff) : at;
  *value = gPcie.config.r(from & ~3u) >> 8 * (from & 3) & (size == 4 ? ~0u : (1u << 8 * size) - 1);
  return 0;
}
int configWrite(int at, int size, uint32_t value)
{
  const uint32_t from = at < 0 ? gPcie.capability(0x10) + (at & 0xfff) : at, shift = 8 * (from & 3), mask = size == 4 ? ~0u : ((1u << 8 * size) - 1) << shift;
  gPcie.config.update(from & ~3u, mask, value << shift & mask);
  return 0;
}

// Control socket through which wpa_supplicant runs mac80211.
kern_ctl_ref gControl;
struct Client { uint64_t session; uint32_t unit; } gClient;      // one client: the driver refuses a second
errno_t answer(int status)
{
  static const errno_t kErrors[][2] = {{NW_CONTROL_OK, 0}, {NW_CONTROL_INVALID, EINVAL}, {NW_CONTROL_BUSY, EWOULDBLOCK}, {NW_CONTROL_NOT_READY, ENXIO}, {NW_CONTROL_NO_MEMORY, ENOBUFS}, {NW_CONTROL_STALE, ESTALE}};
  for (auto &e : kErrors) if (e[0] == status) return e[1];
  return EIO;
}
bool openControl()
{
  kern_ctl_reg control{};
  strlcpy(control.ctl_name, NW_CONTROL_NAME, sizeof control.ctl_name);
  control.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
  control.ctl_sendsize = 256 << 10; control.ctl_recvsize = 512 << 10;
  control.ctl_connect = [](kern_ctl_ref, sockaddr_ctl *address, void **context) -> errno_t {
    uint64_t session = 0;
    if (const errno_t error = answer(nw_wifi_control_attach(&session))) return error;
    gClient = {session, address->sc_unit};
    *context = &gClient;
    return 0;
  };
  control.ctl_disconnect = [](kern_ctl_ref, uint32_t, void *context) -> errno_t { if (context) nw_wifi_control_detach(gClient.session); return 0; };
  control.ctl_send = [](kern_ctl_ref, uint32_t, void *, mbuf_t packet, int) -> errno_t {
    const int status = nw_wifi_control_receive(gClient.session, mbuf_pkthdr_len(packet), [](void *from, void *to, size_t bytes) -> int { return mbuf_copydata(static_cast<mbuf_t>(from), 0, bytes, to); }, packet);
    mbuf_freem(packet);
    return answer(status);
  };
  control.ctl_getopt = [](kern_ctl_ref, uint32_t, void *, int option, void *data, size_t *bytes) -> errno_t {
    if (option != NW_CONTROL_GET_SESSION) return ENOPROTOOPT;
    if (!data || *bytes < 8) { *bytes = 8; return EMSGSIZE; }
    memcpy(data, &gClient.session, 8);
    *bytes = 8;
    return 0;
  };
  control.ctl_rcvd = [](kern_ctl_ref, uint32_t, void *, int) { nw_wifi_control_writable(gClient.session); };
  static const nw_control_transport transport = {nullptr, [](void *, uint64_t session, const void *data, size_t bytes) -> int {
    if (session != gClient.session) return NW_CONTROL_SEND_CLOSED;
    const errno_t error = ctl_enqueuedata(gControl, gClient.unit, const_cast<void *>(data), bytes, CTL_DATA_EOR);
    return !error ? NW_CONTROL_SEND_OK : error == ENOBUFS || error == EWOULDBLOCK ? NW_CONTROL_SEND_AGAIN : NW_CONTROL_SEND_CLOSED;
  }, [](void *) { wake(); }};
  return !ctl_register(&control, &gControl) && nw_wifi_control_transport_set(&transport) == NW_CONTROL_OK;
}

bool prepare()
{
  if (!gPcie.attach()) { IOLog("DragonWifi: port is empty\n"); return false; }
  const uint32_t id = gPcie.config.r(0);
  const uint32_t subsystem = gPcie.config.r(0x2c);
  const int radio = dragon_wifi_select(id, subsystem);
  if (radio == DRAGON_WIFI_UNKNOWN) { IOLog("DragonWifi: unknown module %08x/%08x\n", id, subsystem); return false; }
  gQualcomm = radio == DRAGON_WIFI_NFA765;
  const uint32_t msi = gPcie.capability(5);
  if (!msi || msi > 0xf0) { IOLog("DragonWifi: invalid MSI capability\n"); return false; }
  uint64_t bar = gPcie.kMemory;
  if (gQualcomm) {
    const uint32_t cap = gPcie.config.r(msi);
    if (!gPcie.capability(0x10) || ((cap >> 17) & 7) > 5) return false;
    bar = (bar + 0x1fffffull) & ~0x1fffffull;
    if (bar + 0x200000 > gPcie.kMemory + gPcie.kMemoryBytes) return false;
  }
  gPoolBytes = gQualcomm ? 96 << 20 : 32 << 20;
  gBlockLimit = gQualcomm ? 32768 : 16384;
  if (gQualcomm) {
    gPcie.config.update(0x04, 6, 0);
    gPcie.config.w(0x10, uint32_t(bar));
    gPcie.config.w(0x14, 0);
    if ((gPcie.config.r(0x10) & ~15u) != bar || gPcie.config.r(0x14)) {
      IOLog("DragonWifi: BAR readback %08x:%08x expected %llx\n", gPcie.config.r(0x14), gPcie.config.r(0x10), bar);
      return false;
    }
  } else {
    gPcie.config.w(0x10, uint32_t(gPcie.kMemory) | 0xc);
    gPcie.config.w(0x14, 0);
  }
  IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), gPoolBytes, 65536);
  if (!memory) { IOLog("DragonWifi: no DMA memory\n"); return false; }
  if (memory->prepare() != kIOReturnSuccess) { memory->release(); return false; }
  const uint64_t physical = memory->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
  gMemory = static_cast<uint8_t *>(memory->getBytesNoCopy());
  gBlocks = static_cast<Block *>(IOMallocData(gBlockLimit * sizeof(Block)));
  auto releasePool = [memory] {
    if (gBlocks) IOFreeData(gBlocks, gBlockLimit * sizeof(Block));
    gBlocks = nullptr;
    gMemory = nullptr;
    memory->complete();
    memory->release();
  };
  constexpr size_t kQualcommBarBytes = 0x200000;
  if (physical && gMemory && gBlocks) {
    if (gQualcomm) gBar.base = ml_io_map_unmappable(bar, kQualcommBarBytes, 7 /* VM_WIMG_IO */);
    else gBar.map(bar, 0x100000);
  }
  if (!physical || !gMemory || !gBlocks || !gBar.base) {
    releasePool();
    IOLog("DragonWifi: DMA or BAR setup failed\n");
    return false;
  }
  if (gQualcomm) {
    // ath11k requires an IRQ. Keep bus mastering off until it is attached.
    gPcie.config.update(msi, 1u << 16, 0);
    gPcie.dbi.w(0x830, ~0u);
    gInterrupts = armcpu_spi_attach(kMsi, false, interrupt, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    if (!gInterrupts) {
      ml_io_unmap(gBar.base, kQualcommBarBytes);
      gBar.base = 0;
      releasePool();
      IOLog("DragonWifi: NFA765 IRQ attach failed\n");
      return false;
    }
  }
  gBlocks[0] = {0, gPoolBytes, false};
  gCount = 1;
  const Mmio inbound{gPcie.atu.base + 0x100};
  inbound.w(0x08, uint32_t(kBus)); inbound.w(0x0c, 0); inbound.w(0x10, uint32_t(kBus + gPoolBytes - 1));
  inbound.w(0x14, uint32_t(physical)); inbound.w(0x18, uint32_t(physical >> 32));
  inbound.w(0x00, 0); inbound.w(0x04, 1u << 31);
  gPcie.dbi.w(0x820, kMsiAddress); gPcie.dbi.w(0x824, 0); gPcie.dbi.w(0x82c, 0); gPcie.dbi.w(0x830, ~0u); gPcie.dbi.w(0x828, ~0u);
  if (!gQualcomm) {
    gPcie.config.w(msi + 4, kMsiAddress); gPcie.config.w(msi + 8, 0); gPcie.config.w(msi + 12, 0);
    gPcie.config.update(msi, 0x7 << 20, 1 << 16);
  }
  gPcie.config.update(0x04, 0, 0x406);
  if (!gQualcomm) gInterrupts = armcpu_spi_attach(kMsi, false, interrupt, nullptr, nullptr, nullptr) == kIOReturnSuccess;
  IOLog("DragonWifi: %08x/%08x, memory %llx, window %x, MSI %08x, interrupt %d\n", id, gPcie.config.r(0x2c), physical, inbound.r(4), gPcie.config.r(msi), gInterrupts);
  return true;
}

void work(void *, wait_result_t)
{
  static const lx_platform platform = {nowMs, rest, poll, print, halt, heapAlloc, heapFree, dmaAlloc, dmaFree, dmaMap, [](uint64_t, size_t, int) {}, firmware, nowNs, bootNs,
    [](unsigned us) { IODelay(us); }, _disable_preemption, _enable_preemption};
  static nw_board board;
  thread_set_thread_name(current_thread(), "wifi");
  bool published = false;
  const uint8_t *data;
  size_t size;
  if (prepare()) {
    // The USB daemon only handles MT7922. Do not leave bluetoothd waiting for it.
    if (gQualcomm) dragon_bluetooth_absent();
    unsigned tries = 0;
    const char *first = gQualcomm ? "ath11k/WCN6855/hw2.1/amss.bin" : "WIFI_RAM_CODE_MT7922_1.bin";
    while (firmware(first, &data, &size)) {
      if (gQualcomm && ++tries == 120) { IOLog("DragonWifi: missing q8b11 firmware\n"); thread_terminate(current_thread()); return; }
      IOSleep(500);
    }
    IOFreeData(const_cast<uint8_t *>(data), size);
    board.bar = reinterpret_cast<void *>(gBar.base); board.bar_len = gQualcomm ? 0x200000 : 0x100000; board.irq_base = 1;
    if (gQualcomm) {
      board.device_id = 0x1103; board.msi_cap = gPcie.capability(5);
      board.msi_target = [](uint32_t *lo, uint32_t *hi, uint32_t *data) -> int {
        *lo = kMsiAddress; *hi = 0; *data = 0; return 0;
      };
    }
    board.cfg_read = configRead; board.cfg_write = configWrite;
    nw_wifi_set_platform(&platform);
    nw_wifi_irq_mode(gInterrupts);
    if (!openControl()) IOLog("DragonWifi: no control socket\n");
    else if (!nw_wifi_start(&platform, &board)) for (uint64_t slice = nowMs();;) {
      if (!nw_wifi_step()) { if (const unsigned ms = nw_wifi_wait_ms(1000)) rest(ms); slice = nowMs(); }
      else if (nowMs() - slice > 4) { thread_yield_to_preemption(); slice = nowMs(); }
      if (!published && dragon_wifi_stage() >= 4) {
        IOLog("DragonWifi: publishing wireless interface\n");
        published = true;
        sheng_ethernet_probe();
        thread_t thread = nullptr;
        if (kernel_thread_start([](void *, wait_result_t) {
          uint8_t address[6];
          if (dragon_wifi_address(address)) {
            sheng_wifi_net_start(address);
            if (!gQualcomm) {   // Only MT7922 has a tested AWDL path.
              uint8_t awdl[6];
              for (unsigned i = 0; i < 60 && !sheng_ethernet_awdl_mac(awdl); ++i) IOSleep(500);   // awdl0 appears on a separate thread
              sheng_wifi_awdl_start(address);
            }
          }
          thread_terminate(current_thread());
        }, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
      }
    }
  } else dragon_bluetooth_absent();   // the other half of the same module
  thread_terminate(current_thread());
}
}

extern "C" {
// What the board has to provide for ShengEthernet.cpp and WifiNet.cpp (vendor/sheng/wifi).
bool dragon_wifi_supports_awdl(void) { return !gQualcomm; }
bool dragon_wifi_address(uint8_t address[6]) { nw_wifi_status status; nw_wifi_status_get(&status); memcpy(address, status.mac, 6); return address[0] | address[1] | address[2]; }
void sheng_wifi_wake(void) { wake(); }
int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size) { return firmware(name, data, size); }
void native_wifi_logf(int level, const char *format, ...)
{
  char line[160];
  va_list list;
  va_start(list, format); vsnprintf(line, sizeof line, format, list); va_end(list);
  print(level, line);
}
int boot_kthread_report(const char *, char *, unsigned) { return 0; }
unsigned boot_cpu_kick(char *, unsigned) { return 0; }
uint32_t sheng_power_mode;
void sheng_bt_set_awdl_coex(int) {}   // MT7922 shares the air between Wi-Fi and Bluetooth by itself: Bluetooth
}

extern "C" void dragon_wifi_probe(void)
{
  thread_t thread = nullptr;
  if (kernel_thread_start(work, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
