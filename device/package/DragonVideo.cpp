// SPDX-License-Identifier: GPL-2.0-only
// Hardware video decoder (Iris, VPU 2.0 of SC8280XP): power, firmware, message queues and memory of the decoder. What to decode is decided
// by the VideoToolbox plug-in (video/), which writes the messages of a session itself; here they are only checked. From Linux 7.0
// (drivers/media/platform/qcom/iris, videocc-sm8350.c).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include "DragonVideoAbi.h"
#include "QcomMdt.h"
#include "QcomRpmh.h"

class DragonVideo;
extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void dragon_video_init(void) __asm__("__GLOBAL__sub_I_DragonVideo.cpp");
bool dragon_smmu_stream(uint32_t stream, uint64_t table);
int64_t dragon_scm(uint32_t service, uint32_t command, uint64_t info, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
bool dragon_rpmh_find(const char *const *names, QcomRpmhResource *out, unsigned count);
void dragon_rpmh_vote(const uint32_t *address, const uint32_t *value, unsigned count);
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
int armcpu_spi_mask(uint32_t intid, bool masked);
}

namespace {
constexpr uint32_t kIrq = 174 + 32, kPas = 9, kPage = 4096, kBlock = 2u << 20;
constexpr uint64_t kFirmware = 0x8c600000, kFirmwareBytes = 0x700000;
// Addresses of the decoder: below 0x25800000 it takes everything for protected video.
constexpr uint32_t kQueues = 0x25c00000, kQueuesBytes = 4u << 20, kQueue = 1u << 20, kTable = 456, kErrors = kQueuesBytes - kPage;
constexpr uint32_t kFirst = 0x26000000, kEnd = 0xdfe00000, kBlocks = (kEnd - kFirst) / kBlock;
enum : uint32_t {kInit = 0x1000001, kCollapse, kOpen, kClose, kStart, kStop, kBuffer = 0x1000009, kSubscribe = 0x100000b, kPause = 0x1000011,
  kIntraCollapse = 0x3000002, kProperties = 0x3000100, kPropertiesEnd = 0x3ffffff, kSystemError = 8};

volatile uint32_t *gRegs, *gCc, *gGcc;
IOLock *gLock;
uint64_t *gLevels, gLevelsPhysical;                        // level 1 and four tables of level 2
uint64_t *gPages[kBlocks];                                 // tables of level 3, made when needed and kept
uint8_t gUsed[kBlocks];
uint8_t *gShared;                                          // the queues, as the decoder sees them from kQueues
enum {kOff, kAsleep, kOn} gState;                          // no firmware, firmware without power, works
bool gDead, gSystemAsleep;
volatile uint32_t gPending;
uint32_t gPacket;
uint64_t gBusy;                                            // time of the last message
QcomRpmhResource gRails[3];

struct Mapping {uint32_t iova, bytes; IOMemoryDescriptor *memory;};
struct Session {
  bool used, open, closed, failed;
  uint8_t started;                                         // ports, as bits
  uint32_t head, tail;                                     // in bytes, without wrapping
  uint8_t *ring;
  Mapping maps[DRAGON_VIDEO_MAPPINGS];
} gSessions[8];
constexpr uint32_t kRing = 65536;
uint32_t idOf(const Session &s) {return uint32_t(&s - gSessions + 1) << 16;}

void barrier() {__asm__ volatile("dsb sy" ::: "memory");}
void put(volatile uint32_t *base, uint32_t at, uint32_t v) {base[at / 4] = v; barrier();}
void rmw(volatile uint32_t *base, uint32_t at, uint32_t clear, uint32_t set) {put(base, at, (base[at / 4] & ~clear) | set);}
bool poll(volatile uint32_t *base, uint32_t at, uint32_t mask, uint32_t want, unsigned us)
{
  for (unsigned i = 0; i <= us / 10; ++i) {
    if ((base[at / 4] & mask) == want) return true;
    IODelay(10);
  }
  return false;
}
volatile uint32_t *map(uint64_t physical, uint64_t bytes)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(physical, bytes);
  IOMemoryMap *mapped = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(memory);
  return mapped ? reinterpret_cast<volatile uint32_t *>(mapped->getVirtualAddress()) : nullptr;
}
uint64_t ms(uint32_t n) {uint64_t t; clock_interval_to_deadline(n, kMillisecondScale, &t); return t;}

// ---- memory ----
uint64_t *table(size_t bytes, uint64_t *physical)
{
  auto *memory = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, kPage);
  if (!memory || memory->prepare() != kIOReturnSuccess) return nullptr;
  bzero(memory->getBytesNoCopy(), bytes);
  *physical = memory->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
  return static_cast<uint64_t *>(memory->getBytesNoCopy());
}
void clean(const void *data, size_t bytes)
{
  for (size_t i = 0; i < bytes; i += 64) __asm__ volatile("dc cvac, %0" :: "r"(static_cast<const char *>(data) + i) : "memory");
  barrier();
}
// Writes the pages of memory (or nothing) into a table of level 3 reached through level 2.
bool fill(uint64_t *&pages, uint32_t iova, IOMemoryDescriptor *memory, IOByteCount from)
{
  if (!pages) {
    uint64_t physical = 0;
    if (!(pages = table(kPage, &physical))) return false;
    uint64_t *entry = gLevels + 512 + (iova >> 21);
    *entry = physical | 3;
    clean(entry, 8);
  }
  unsigned count = 0;
  for (const IOByteCount length = memory ? memory->getLength() : 0; from < length && count < 512;) {
    IOByteCount run = 0;
    uint64_t physical = memory->getPhysicalSegment(from, &run, kIOMemoryMapperNone);
    if (!physical || (physical | run) & (kPage - 1)) return false;
    for (; run && count < 512; run -= kPage, from += kPage, physical += kPage) pages[count++] = physical | 3ull << 10 | 3ull << 8 | 1ull << 6 | 3;
  }
  bzero(pages + count, (512 - count) * 8);
  clean(pages, kPage);
  return true;
}
// Only while the decoder has power: otherwise the flush never ends, and the next access of the decoder stops the SMMU of the whole system.
// resume() flushes what was changed in the meantime.
bool flush() {return gState != kOn || dragon_smmu_stream(0, gLevelsPhysical);}
void unmap(Mapping &m)
{
  for (uint32_t at = m.iova; at < m.iova + m.bytes; at += kBlock) {
    (void)fill(gPages[(at - kFirst) / kBlock], at, nullptr, 0);
    gUsed[(at - kFirst) / kBlock] = 0;
  }
  (void)flush();
  m.memory->complete();
  m.memory->release();
  m = {};
}
IOReturn mapUser(Session &s, task_t task, uint64_t address, uint64_t bytes, uint64_t *iova)
{
  Mapping *m = nullptr;
  for (Mapping &each : s.maps) if (!each.memory) {m = &each; break;}
  if (!m) return kIOReturnNoResources;
  if (!bytes || (address | bytes) & (kPage - 1) || bytes > 512u << 20) return kIOReturnBadArgument;
  const unsigned blocks = unsigned((bytes + kBlock - 1) / kBlock);
  unsigned first = 0, run = 0;
  for (unsigned i = 0; i < kBlocks && run < blocks; ++i) if (gUsed[i]) run = 0; else if (!run++) first = i;
  if (run < blocks) return kIOReturnNoSpace;
  IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, bytes, IOOptionBits(kIODirectionInOut), task);
  if (!memory) return kIOReturnNoMemory;
  if (const IOReturn status = memory->prepare()) {memory->release(); return status;}
  *m = {kFirst + first * kBlock, uint32_t(bytes), memory};
  bool ok = true;
  for (unsigned i = 0; i < blocks; ++i) {
    gUsed[first + i] = 1;
    ok = ok && fill(gPages[first + i], m->iova + i * kBlock, memory, IOByteCount(i) * kBlock);
  }
  if (!ok) {unmap(*m); return kIOReturnNotAligned;}
  *iova = m->iova;
  return flush() ? kIOReturnSuccess : kIOReturnTimeout;
}

// ---- power ----
bool powered(uint32_t gdsc, bool on)
{
  rmw(gCc, gdsc, on ? 0xfff007 : 2, on ? 0x282800 : 1);
  return poll(gCc, gdsc, 1u << 31, on ? 1u << 31 : 0, 2000);
}
bool source(uint32_t config)                               // of the decoder's clock
{
  put(gCc, 0xb98, config);
  rmw(gCc, 0xb94, 0, 1);
  return poll(gCc, 0xb94, 1, 0, 500);
}
void mask(bool masked) {(void)armcpu_spi_mask(kIrq, masked);}
void powerOff()
{
  mask(true);
  rmw(gCc, 0xd18, 2, 0);                                   // the decoding core was switched by the firmware
  IODelay(1);
  (void)poll(gCc, 0xd18, 1u << 31, 1u << 31, 2000);
  rmw(gCc, 0xd34, 1, 0);
  (void)powered(0xd18, false);
  const bool running = gCc[0xbf8 / 4] >> 31 && !(gCc[0xc34 / 4] >> 31);   // without a clock its registers hang the bus
  if (running) {put(gRegs, 0xa0168, 3); put(gRegs, 0xe0000, 1);}
  if (running && poll(gRegs, 0xe0004, 1, 1, 2000)) {
    put(gRegs, 0xb005c, 1);
    if (poll(gRegs, 0xb0060, 1, 1, 2000)) {
      put(gRegs, 0xb0054, 0);
      if (poll(gRegs, 0xb0058, ~0u, 0, 2000)) {put(gRegs, 0xc0014, 3); put(gRegs, 0xc0018, 1); put(gRegs, 0xc0018, 0); put(gRegs, 0xc0014, 0);}
    }
  }
  rmw(gCc, 0xc34, 1, 0);
  rmw(gGcc, 0x28010, 1, 0);
  (void)source(0);                                         // the crystal: without a running clock the power would not come back
  (void)powered(0xbf8, false);
  rmw(gCc, 0x42c, 1, 0);
  put(gCc, 0x464, 0);
  const uint32_t none = 0x40000000;
  dragon_rpmh_vote(&gRails[2].address, &none, 1);
}
bool powerOn()
{
  // The display lives on the same rail: as Linux does with it, nominal, and the highest one for its highest frequency (600 MHz).
  static bool rails;
  if (!rails) {
    volatile uint32_t *display = map(0xaf00000, 0x4000);
    const uint32_t clock = display ? display[0x20f8 / 4] : 0;
    uint32_t mx = 0, mmcx = 0;
    qcom_rpmh_level_index(&gRails[0], 0x100, &mx);
    qcom_rpmh_level_index(&gRails[1], (clock & 31) > 1 ? 0x100 : 0x1a0, &mmcx);
    IOLog("DragonVideo: display clock %x, rails mx %u mmcx %u\n", clock, mx, mmcx);
    const uint32_t address[2] = {gRails[0].address, gRails[1].address}, value[2] = {mx, mmcx};
    dragon_rpmh_vote(address, value, 2);
    rails = true;
  }
  const uint32_t most = 0x6fffffff;
  dragon_rpmh_vote(&gRails[2].address, &most, 1);          // the path from the decoder to memory
  rmw(gGcc, 0x28004, 0, 1);
  rmw(gGcc, 0x28028, 0, 1);
  if (!powered(0xbf8, true)) {IOLog("DragonVideo: controller has no power: %x\n", gCc[0xbf8 / 4]); return false;}
  // 1332 MHz: 666 for the controller and 444 for the core, enough for 4K at 60 frames, without raising the voltage above nominal.
  static const uint32_t pll[][2] = {{0x430, 0x45}, {0x46c, 0x6000}, {0x444, 0x20485699}, {0x448, 0x2261}, {0x44c, 0x2a9a699c}, {0x438, 0}, {0x43c, 0x805},
    {0x440, 0}, {0x450, 0}, {0x454, 0}, {0x458, 0x1800000}, {0x434, 0x44}};
  rmw(gCc, 0x42c, 1, 0);
  put(gCc, 0x464, 0);
  for (const auto &w : pll) put(gCc, w[0], w[1]);
  rmw(gCc, 0x42c, 0, 4 | 1u << 23);
  put(gCc, 0x464, 1);
  if (!poll(gCc, 0x42c, 1u << 31, 1u << 31, 1000)) {IOLog("DragonVideo: PLL %x\n", gCc[0x42c / 4]); return false;}
  rmw(gCc, 0x438, 0, 7);
  rmw(gCc, 0x42c, 0, 1);
  rmw(gGcc, 0x28010, 0, 4); rmw(gCc, 0xc34, 0, 4);         // resets of the bus and the controller
  IODelay(400);
  rmw(gGcc, 0x28010, 4, 0); rmw(gCc, 0xc34, 4, 0);
  IODelay(400);
  rmw(gGcc, 0x28010, 0, 1);
  const bool clock = source(0x101);
  rmw(gCc, 0xc34, 0, 1);
  const bool control = poll(gCc, 0xc34, 1u << 31, 0, 500), core = powered(0xd18, true);
  rmw(gCc, 0xd34, 0, 1);
  if (!clock || !control || !core || !poll(gCc, 0xd34, 1u << 31, 0, 500)) {
    IOLog("DragonVideo: clocks %d %d %d, %x %x %x\n", clock, control, core, gCc[0xb94 / 4], gCc[0xc34 / 4], gCc[0xd34 / 4]);
    return false;
  }
  put(gRegs, 0xb0088, 0);
  rmw(gRegs, 0xb0010, 0xc, 0);                             // interrupts from the firmware and its watchdog
  return true;
}

// ---- firmware ----
bool load()
{
  static QcomMdtImage image;
  void *file = nullptr;
  uint64_t size = 0;
  if (const int error = sheng_fw_open("/private/var/ngpu/fw/vpu20_p4_gen2_s6.mbn", &file, &size)) {IOLog("DragonVideo: no firmware: %d\n", error); return false;}
  IOBufferMemoryDescriptor *meta = nullptr;
  int step = qcom_mdt_parse(&image, size, sheng_fw_read, file) ? 1 : 0;
  if (!step) {
    const uint64_t bytes = qcom_mdt_metadata_size(&image);
    meta = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, PAGE_SIZE);
    if (!meta || meta->prepare() != kIOReturnSuccess || qcom_mdt_metadata(&image, sheng_fw_read, file, static_cast<uint8_t *>(meta->getBytesNoCopy()), bytes)) step = 2;
    else {
      clean(meta->getBytesNoCopy(), bytes);
      if (dragon_scm(2, 1, 2 | 2 << 6, kPas, meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone), 0, 0)) step = 3;
      else if (image.relocatable && dragon_scm(2, 2, 3, kPas, kFirmware, qcom_mdt_span(&image), 0)) step = 4;
    }
  }
  if (!step) {
    IODeviceMemory *region = IODeviceMemory::withRange(kFirmware, kFirmwareBytes);
    IOMemoryMap *mapped = region ? region->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    OSSafeReleaseNULL(region);
    constexpr size_t kChunk = 65536;
    void *chunk = IOMallocData(kChunk);
    if (!mapped || !chunk) step = 5;
    for (unsigned i = 0; !step && i < image.count; ++i) {
      const QcomMdtSegment &s = image.segment[i];
      uint64_t at = 0;
      if (!s.load) continue;
      if (qcom_mdt_place(&image, i, kFirmware, kFirmwareBytes, &at)) {step = 6; break;}
      uint8_t *to = reinterpret_cast<uint8_t *>(mapped->getVirtualAddress()) + at;
      for (uint64_t done = 0, n; !step && done < s.file_size; done += n) {
        n = IOMin(s.file_size - done, uint64_t(kChunk));
        if (sheng_fw_read(file, s.file_offset + done, chunk, n)) step = 7;
        else memcpy(to + done, chunk, n);
      }
      if (s.memory_size > s.file_size) bzero(to + s.file_size, s.memory_size - s.file_size);
    }
    barrier();
    if (chunk) IOFreeData(chunk, kChunk);
    OSSafeReleaseNULL(mapped);
  }
  sheng_fw_close(file);
  if (!step && dragon_scm(2, 5, 1, kPas, 0, 0, 0)) step = 8;
  OSSafeReleaseNULL(meta);
  if (!step && dragon_scm(0xc, 8, 4, 0, 0x25800000, 0x1000000, 0x24800000)) step = 9;
  if (step) IOLog("DragonVideo: firmware not started, step %d\n", step);
  return !step;
}
struct Queue {uint32_t status, start; uint16_t type, header; uint32_t size, packet, dropped, rxMark, txMark, rxRequest, txRequest, rxIrq, txIrq, read, write;};
static_assert(sizeof(Queue) == 56, "queue header");
volatile Queue *queue(unsigned i) {return reinterpret_cast<volatile Queue *>(gShared + 288) + i;}
void resetQueues()
{
  bzero(gShared, kQueuesBytes);
  const uint32_t head[6] = {0, kTable, 288, 56, 3, 3};
  memcpy(gShared, head, sizeof head);
  strlcpy(reinterpret_cast<char *>(gShared) + 32, "iris-hfi-queues", 256);
  for (unsigned i = 0; i < 3; ++i) {
    volatile Queue &q = *queue(i);
    q.status = 1; q.start = kQueues + kTable + i * kQueue; q.header = 0x101; q.type = uint16_t(i); q.size = kQueue / 4;
    q.rxMark = 1; q.txMark = 1; q.rxRequest = i != 2;
  }
  *reinterpret_cast<volatile uint32_t *>(gShared + kErrors) = kPage;
  barrier();
}
bool send(const void *packet, uint32_t bytes)
{
  volatile Queue &q = *queue(0);
  const uint32_t write = q.write * 4, used = (write - q.read * 4) & (kQueue - 1);
  if (kQueue - used <= bytes) return false;
  uint8_t *ring = gShared + kTable;
  const uint32_t first = IOMin(bytes, kQueue - write);
  q.txRequest = 0;
  memcpy(ring + write, packet, first);
  memcpy(ring, static_cast<const uint8_t *>(packet) + first, bytes - first);
  barrier();
  q.write = ((write + bytes) & (kQueue - 1)) / 4;
  barrier();
  put(gRegs, 0xa0150, 1);
  clock_get_uptime(&gBusy);
  return true;
}
struct Message {uint32_t size, session, id, reserved[3], reserved2, packets; struct Packet {uint32_t size, type, flags, payload, port, id, reserved[2], value[1];} packet;};
// A message with one packet, of the system (session 0) or about a session.
bool command(uint32_t session, uint32_t type, uint32_t flags, const uint32_t *value, uint32_t port = 0)
{
  Message m = {};
  m.packet.size = value ? 36 : 32;
  m.size = 32 + m.packet.size;
  m.session = session; m.id = m.packet.id = gPacket++; m.packets = 1;
  m.packet.type = type; m.packet.flags = flags; m.packet.port = port; m.packet.payload = value ? 1 : 0;
  if (value) m.packet.value[0] = *value;
  return send(&m, m.size);
}
bool boot()
{
  put(gRegs, 0xa0064, kQueues);
  put(gRegs, 0xa0068, kQueuesBytes);
  put(gRegs, 0xa0054, kQueues);
  put(gRegs, 0xa0050, 1);
  put(gRegs, 0xa005c, kQueues + kErrors + 1);
  put(gRegs, 0xa0048, 1);
  put(gRegs, 0xa0058, 1);
  uint32_t status = 0;
  for (unsigned i = 0; !status && i < 100; ++i, IOSleep(1)) status = gRegs[0xa004c / 4];
  if (!status || (status & 0xfe) == 4) {IOLog("DragonVideo: firmware does not answer: %x\n", status); return false;}
  put(gRegs, 0xa0148, 1);
  put(gRegs, 0xa0168, 0);
  rmw(gCc, 0xd18, 0, 2);                                   // from now on the firmware switches the core
  mask(false);
  return true;
}
// Firmware keeps its state in memory, so that the decoder may lose power between videos and in system sleep.
bool suspend()
{
  if (gState != kOn) return true;
  const uint32_t status = gRegs[0xa004c / 4];
  if (!(status & 0x100)) {
    if (!(gRegs[0xc0010 / 4] & 1) || !(status & 1u << 30) || !command(0, kCollapse, 0, nullptr)) return false;
    if (!poll(gRegs, 0xa004c, 0x100, 0x100, 5000) || !poll(gRegs, 0xc0010, 1, 1, 5000)) return false;
  }
  if (dragon_scm(1, 0xa, 2, 0, 0, 0, 0)) return false;
  powerOff();
  gState = kAsleep;
  return true;
}
// After a failure, for good: a firmware loaded for the second time hangs the whole board, the reason was not found (docs/hardware.md).
// Until a restart macOS decodes in software.
void stop()
{
  gDead = true;
  if (gState == kOff) return;
  if (gState == kAsleep && powerOn()) gState = kOn;
  (void)dragon_scm(2, 6, 1, kPas, 0, 0, 0);
  if (gState == kOn) powerOff();
  gState = kOff;
}
void fail(const char *why)
{
  const uint32_t *text = reinterpret_cast<const uint32_t *>(gShared + kErrors);
  IOLog("DragonVideo: %s: %.200s\n", why, reinterpret_cast<const char *>(text + 1));
  gDead = true;
  for (Session &s : gSessions) {s.failed = s.used; IOLockWakeup(gLock, &s, false);}
}
bool resume()
{
  if (gDead || gSystemAsleep) return false;
  if (gState == kOn) return true;
  const bool cold = gState == kOff;
  const uint32_t yes = 1;
  if (!powerOn()) {powerOff(); return false;}
  gState = kOn;
  (void)flush();
  clock_get_uptime(&gBusy);
  if (cold) resetQueues();
  if (!(cold ? load() : !dragon_scm(1, 0xa, 2, 1, 0, 0, 0)) || !boot()) {stop(); return false;}
  if (cold) {
    // Layout of compressed frames in memory (qcom_ubwc_config): channels, access length, highest bank bit, swizzle of levels 1-3, spreading.
    static const uint32_t layout[] = {8, 64, 16, 0, 1, 1, 1};
    command(0, kInit, 7, &yes);
    for (unsigned i = 0; i < 7; ++i) command(0, 0x3000003 + i, 0, &layout[i]);
  }
  return command(0, kIntraCollapse, 0, &yes);
}

// ---- messages from the firmware ----
void take(const uint8_t *data, uint32_t bytes)
{
  const Message &m = *reinterpret_cast<const Message *>(data);
  Session *s = m.session >> 16 && m.session >> 16 <= 8 ? &gSessions[(m.session >> 16) - 1] : nullptr;
  for (uint32_t at = 32, i = 0; i < m.packets && at + 32 <= bytes; ++i) {
    const auto &p = *reinterpret_cast<const Message::Packet *>(data + at);
    if (p.flags & kSystemError || p.type >> 24 == 5) return fail("firmware failure");
    if (s && p.type == kOpen) s->open = true;
    if (s && p.type == kClose) s->closed = true;
    if (s && p.type == kStop) s->started &= ~(1u << (p.port & 7));
    if (p.size < 32) break;
    at += p.size;
  }
  if (!s || !s->used) return;
  if (s->head - s->tail + bytes > kRing) s->failed = true;
  else for (uint32_t i = 0; i < bytes; ++i) s->ring[s->head++ % kRing] = data[i];
  IOLockWakeup(gLock, s, false);
}
void receive()
{
  static uint8_t packet[1024] __attribute__((aligned(8)));
  const uint32_t status = gRegs[0xb000c / 4];
  put(gRegs, 0xa001c, 1);
  if (status & 8) return fail("watchdog");
  clock_get_uptime(&gBusy);
  for (unsigned n = 1; n < 3; ++n) {
    volatile Queue &q = *queue(n);
    const uint8_t *ring = gShared + kTable + n * kQueue;
    for (;;) {
      const uint32_t write = q.write * 4, read = q.read * 4;
      barrier();
      if (read == write || read >= kQueue) {q.rxRequest = n == 1; barrier(); if (q.write * 4 == read) break; continue;}
      uint32_t bytes = *reinterpret_cast<const volatile uint32_t *>(ring + read);
      if (bytes < 4 || bytes & 3 || bytes > ((write - read) & (kQueue - 1))) {q.read = q.write; barrier(); break;}
      if (n == 1 && bytes >= 64 && bytes <= sizeof packet) {
        for (uint32_t i = 0; i < bytes; i += 4) *reinterpret_cast<uint32_t *>(packet + i) = *reinterpret_cast<const volatile uint32_t *>(ring + ((read + i) & (kQueue - 1)));
        take(packet, bytes);
      }
      q.read = ((read + bytes) & (kQueue - 1)) / 4;
      barrier();
      if (gDead) return;
    }
  }
}
void interrupted(void *)
{
  mask(true);
  gPending = 1;
  thread_wakeup(event_t(&gPending));
}
void work(void *, wait_result_t)
{
  for (;;) {
    assert_wait_deadline(event_t(&gPending), THREAD_UNINT, ms(gState == kOn ? 500 : 60000));
    if (gPending) clear_wait(current_thread(), THREAD_AWAKENED);
    thread_block(THREAD_CONTINUE_NULL);
    IOLockLock(gLock);
    const bool pending = gPending;
    gPending = 0;
    if (gState == kOn && !gDead) {
      if (pending) {receive(); if (!gDead) mask(false);}
      uint64_t now, idle;
      clock_get_uptime(&now);
      absolutetime_to_nanoseconds(now - gBusy, &idle);
      if (!pending && idle > 1500000000) (void)suspend();
    }
    IOLockUnlock(gLock);
  }
}

// ---- sessions ----
IOReturn openSession(Session **out)
{
  IOReturn result = kIOReturnNoResources;
  IOLockLock(gLock);
  if (gDead) stop();
  for (Session &s : gSessions) {
    if (s.used) continue;
    uint8_t *ring = s.ring ? s.ring : static_cast<uint8_t *>(IOMallocData(kRing));
    s = {};
    s.ring = ring;
    const uint32_t id = idOf(s);
    if (!ring || !resume() || !command(0, kOpen, 3, &id)) {result = kIOReturnNotReady; break;}
    s.used = true;
    thread_wakeup(event_t(&gPending));                     // from now on the thread counts the idle time
    for (const uint64_t until = ms(1000); !s.open && !s.failed;) if (IOLockSleepDeadline(gLock, &s, until, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    if (!s.open || s.failed) {
      if (!gDead) fail("no answer");
      s.used = false; result = kIOReturnNotResponding; break;}
    *out = &s;
    result = kIOReturnSuccess;
    break;
  }
  IOLockUnlock(gLock);
  return result;
}
void closeSession(Session &s)
{
  IOLockLock(gLock);
  // The firmware dies if a session is closed while it works.
  const uint64_t until = ms(1000);
  for (uint32_t port = 1; port < 3; ++port) {
    if (!(s.started >> port & 1) || !resume() || !command(idOf(s), kStop, 7, nullptr, port)) continue;
    while (s.started >> port & 1 && !gDead && IOLockSleepDeadline(gLock, &s, until, THREAD_UNINT) != THREAD_TIMED_OUT) {}
  }
  if (resume() && command(idOf(s), kClose, 7, nullptr))
    while (!s.closed && !gDead && IOLockSleepDeadline(gLock, &s, until, THREAD_UNINT) != THREAD_TIMED_OUT) {}
  if (!s.closed && !gDead) fail("session does not close");
  if (gDead) stop();                                       // the decoder must not write into memory that is given back
  s.used = false;
  for (Mapping &m : s.maps) if (m.memory) unmap(m);
  IOLockUnlock(gLock);
}
// A session may only speak for itself and give away only its own memory.
bool allowed(Session &s, const uint8_t *data, uint32_t bytes)
{
  const Message &m = *reinterpret_cast<const Message *>(data);
  if (bytes < 64 || bytes > 1024 || bytes & 3 || m.size != bytes) return false;
  uint32_t at = 32;
  for (uint32_t i = 0; i < m.packets; ++i) {
    if (at + 32 > bytes) return false;
    const auto &p = *reinterpret_cast<const Message::Packet *>(data + at);
    if (p.size < 32 || p.size & 3 || p.size > bytes - at) return false;
    if (!((p.type >= kStart && p.type <= kSubscribe) || p.type == kPause || (p.type >= kProperties && p.type <= kPropertiesEnd))) return false;
    if (p.type == kStart) s.started |= 1u << (p.port & 7);
    if (p.type == kBuffer) {
      if (p.size < 32 + 64) return false;
      const uint32_t base = p.value[2], offset = p.value[4], size = p.value[5];
      bool own = false;
      for (const Mapping &map : s.maps) own = own || (map.memory && base >= map.iova && base - map.iova <= map.bytes &&
        uint64_t(base - map.iova) + offset + size <= map.bytes);
      if (!own || p.value[3] || uint64_t(p.value[6]) + p.value[7] > size) return false;
    }
    at += p.size;
  }
  return at == bytes;
}
}  // namespace

class DragonVideo : public IOService {
  OSDeclareDefaultStructors(DragonVideo)
public:
  void joinPower() {
    static IOPMPowerState states[2] = {{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0}};
    PMinit();
    getPMRootDomain()->addPowerChild(this);
    registerPowerDriver(this, states, 2);
  }
  IOReturn setPowerState(unsigned long state, IOService *) override {
    IOLockLock(gLock);
    if (!state) {
      bool done = suspend();
      for (unsigned i = 0; !done && i < 50; ++i) {IOLockUnlock(gLock); IOSleep(10); IOLockLock(gLock); done = suspend();}
      if (!done) {fail("does not go to sleep"); ::stop();}
    }
    gSystemAsleep = !state;
    IOLockUnlock(gLock);
    return kIOPMAckImplied;
  }
};
OSDefineMetaClassAndStructors(DragonVideo, IOService)

class DragonVideoClient : public IOUserClient {
  OSDeclareDefaultStructors(DragonVideoClient)
  Session *session = nullptr;
  task_t owner = nullptr;
public:
  bool initWithTask(task_t task, void *token, UInt32 type) override {
    owner = task;
    // The sandbox grant below compares 16 characters only: of the WebKit processes, this lets in the one that decodes, not the web pages.
    const char *name = proc_best_name(current_proc());
    if (!strncmp(name, "com.apple.WebKit", 16) && strcmp(name, "com.apple.WebKit.GPU")) return false;
    return IOUserClient::initWithTask(task, token, type);
  }
  bool start(IOService *provider) override {
    if (!OSDynamicCast(DragonVideo, provider) || !IOUserClient::start(provider)) return false;
    return openSession(&session) == kIOReturnSuccess;
  }
  IOReturn clientClose() override {terminate(); return kIOReturnSuccess;}
  void stop(IOService *provider) override {
    if (session) closeSession(*session);
    session = nullptr;
    IOUserClient::stop(provider);
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override {
    Session *s = session;
    if (!s) return kIOReturnNotOpen;
    IOReturn result = kIOReturnBadArgument;
    IOLockLock(gLock);
    if (selector == DragonVideoMap && a->scalarInputCount == 2 && a->scalarOutputCount == 1) result = mapUser(*s, owner, a->scalarInput[0], a->scalarInput[1], &a->scalarOutput[0]);
    else if (selector == DragonVideoUnmap && a->scalarInputCount == 1) {
      for (Mapping &m : s->maps) if (m.memory && m.iova == a->scalarInput[0]) {unmap(m); result = kIOReturnSuccess; break;}
    } else if (selector == DragonVideoSend && a->structureInput && a->structureInputSize <= 1024) {
      uint32_t packet[256];
      memcpy(packet, a->structureInput, a->structureInputSize);
      if (allowed(*s, reinterpret_cast<uint8_t *>(packet), a->structureInputSize)) {
        packet[1] = idOf(*s);
        result = s->failed ? kIOReturnNotResponding : resume() && send(packet, a->structureInputSize) ? kIOReturnSuccess : kIOReturnNotReady;
      }
    } else if (selector == DragonVideoReceive && a->scalarInputCount == 1 && a->structureOutput && a->structureOutputSize >= 1024) {
      const uint64_t until = ms(uint32_t(IOMin(a->scalarInput[0], 10000ull)));
      result = kIOReturnSuccess;
      while (result == kIOReturnSuccess && s->head == s->tail && !s->failed) {
        const int woken = IOLockSleepDeadline(gLock, s, until, THREAD_ABORTSAFE);
        if (woken == THREAD_TIMED_OUT) result = kIOReturnTimeout; else if (woken != THREAD_AWAKENED) result = kIOReturnAborted;
      }
      if (s->failed) result = kIOReturnNotResponding;
      else if (s->head != s->tail) {
        uint32_t bytes = 0;
        uint8_t *to = static_cast<uint8_t *>(a->structureOutput);
        for (unsigned i = 0; i < 4; ++i) bytes |= uint32_t(s->ring[(s->tail + i) % kRing]) << (8 * i);
        for (uint32_t i = 0; i < bytes; ++i) to[i] = s->ring[s->tail++ % kRing];
        a->structureOutputSize = bytes;
        result = kIOReturnSuccess;
      }
    }
    IOLockUnlock(gLock);
    return result;
  }
};
OSDefineMetaClassAndStructors(DragonVideoClient, IOUserClient)

static void startVideo(void *, wait_result_t)
{
  static const char *const names[] = {"mx.lvl", "mmcx.lvl", "MM1"};
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  dragon_video_init();
  bool ok = handle && OSMetaClass::postModLoad(handle) == kOSReturnSuccess && dragon_rpmh_find(names, gRails, 3);
  gRegs = map(0xaa00000, 0x100000); gCc = map(0xabf0000, 0x1000); gGcc = map(0x100000, 0x30000);
  gLevels = table(5 * kPage, &gLevelsPhysical);
  auto *shared = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut), kQueuesBytes, PAGE_SIZE);
  ok = ok && gRegs && gCc && gGcc && gLevels && shared && shared->prepare() == kIOReturnSuccess;
  if (ok) {
    for (unsigned i = 0; i < 4; ++i) gLevels[i] = (gLevelsPhysical + (i + 1) * kPage) | 3;
    clean(gLevels, 5 * kPage);
    gShared = static_cast<uint8_t *>(shared->getBytesNoCopy());
    bzero(gShared, kQueuesBytes);
    for (unsigned i = 0; ok && i < 2; ++i) {uint64_t *pages = nullptr; ok = fill(pages, kQueues + i * kBlock, shared, IOByteCount(i) * kBlock);}
    ok = ok && dragon_smmu_stream(0x04002a00, gLevelsPhysical) && dragon_smmu_stream(0x04002a07, gLevelsPhysical) &&
      armcpu_spi_attach(kIrq, false, interrupted, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    mask(true);
  }
  thread_t thread = nullptr;
  ok = ok && kernel_thread_start(work, nullptr, &thread) == KERN_SUCCESS;
  if (ok) thread_deallocate(thread);
  auto *service = ok ? OSTypeAlloc(DragonVideo) : nullptr;
  if (service && service->init() && service->attach(IOService::getPlatform()) && service->start(IOService::getPlatform())) {
    service->setProperty("IOUserClientClass", "DragonVideoClient");
    service->setProperty("NativeSandboxGrantProcess", "VTDecoderXPCService,VTEncoderXPCService,com.apple.WebKit.GPU");
    service->joinPower();
    service->registerService();
  }
  IOLog("DragonVideo: %s\n", ok ? "ready" : "not started");
  thread_terminate(current_thread());
}

extern "C" void dragon_video_probe(void)
{
  gLock = IOLockAlloc();
  thread_t thread = nullptr;
  if (gLock && kernel_thread_start(startVideo, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
