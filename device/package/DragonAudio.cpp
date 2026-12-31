// SPDX-License-Identifier: GPL-2.0-only
// Audio over HDMI, DisplayPort (USB-C) and 3.5 mm, both ways: an AudioReach graph in the ADSP and the display controller's DP port or the codec. Messages and their order come from the exchange of Linux
// (q6apm, sc8280xp) with this same board. The ring is in shared memory: the CoreAudio plug-in (audio/) writes it, the reader is DSP.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "DragonAudioAbi.h"
#include "ShengAdsp.h"

class DragonAudio;
extern kmod_info_t g_kernel_kmod_info;
extern "C" void dragon_audio_init(void) __asm__("__GLOBAL__sub_I_DragonAudio.cpp");
extern "C" bool dragon_smmu_stream(uint32_t stream, uint64_t table);
extern "C" bool dragon_codec_start(IOReturn (*command)(const uint32_t *words, uint32_t count));
extern "C" unsigned dragon_codec_jack(void);
extern "C" unsigned dragon_codec_button(void);
extern "C" unsigned dragon_dp_speed(unsigned connector);
extern "C" volatile uint32_t dragon_monitors;

namespace {
constexpr uint32_t kDone = 0x2001005, kMapped = 0x2001001, kWrite = 0x400100a, kWritten = 0x5001004, kRead = 0x400100b, kFilled = 0x5001005, kState = 0x1001021, kStateReply = 0x2001007, kSet = 0x2001002;
constexpr uint32_t kPort = 0x10000050, kStep = 0x200;      // reply port; graph number offset of the next output
constexpr uint32_t kBytes = DRAGON_AUDIO_PERIOD * 4;
enum Kind { kAny, kDisplay, kAnalog };
struct Message { uint32_t op, source, target, words[134]; Kind kind = kAny; };
const Message kOpen[] = {
  // Stream: shared memory, unpacking, volume, mixer
  {0x1001000, 0x1, 0x1, {0, 0, 0, 0x1f0, 1, 0x8001001, 0x30, 0, 1, 0x4004, 3, 0x800100e, 4, 2, 0x800100f, 4, 2, 0x8001010, 4, 1, 1, 0x8001000, 0x40, 0, 1, 0x4004, 4, 0x8001011, 8, 1, 2, 0x8001012, 4, 1, 0x8001013, 4, 0x2000, 0x8001014, 4, 2, 1, 0x8001002, 0x40, 0, 1, 0x4004, 0x4004, 6, 0x7001000, 0x6030, 0x7001005, 0x6031, 0x7001003, 0x6032, 0x7001015, 0x6034, 0x700101a, 0x6035, 0x700101b, 0x6033, 1, 0x8001003, 0x98, 0, 6, 0x6030, 1, 0x8001015, 8, 0, 1, 0x6031, 1, 0x8001015, 8, 1, 1, 0x6032, 1, 0x8001015, 8, 1, 1, 0x6034, 1, 0x8001015, 8, 1, 1, 0x6035, 1, 0x8001015, 8, 1, 1, 0x6033, 1, 0x8001015, 8, 1, 1, 0, 1, 0x8001004, 0x58, 0, 5, 0x6030, 1, 0x6031, 2, 0x6031, 1, 0x6032, 2, 0x6032, 1, 0x6033, 2, 0x6034, 1, 0x6035, 2, 0x6033, 1, 0x6034, 2, 0}},
  // Output: DisplayPort (0x7001069)
  {0x1001000, 0x1, 0x1, {0, 0, 0, 0x140, 1, 0x8001001, 0x30, 0, 1, 0x4014, 3, 0x800100e, 4, 2, 0x800100f, 4, 1, 0x8001010, 4, 1, 1, 0x8001000, 0x40, 0, 1, 0x4014, 4, 0x8001011, 8, 1, 3, 0x8001012, 4, 1, 0x8001013, 4, 0x2000, 0x8001014, 4, 2, 1, 0x8001002, 0x20, 0, 1, 0x4014, 0x4014, 2, 0x700101a, 0x6140, 0x7001069, 0x6141, 1, 0x8001003, 0x38, 0, 2, 0x6140, 1, 0x8001015, 8, 1, 1, 0x6141, 1, 0x8001015, 8, 1, 0, 0, 1, 0x8001004, 0x28, 0, 2, 0x6035, 1, 0x6140, 2, 0x6140, 1, 0x6141, 2, 0}, kDisplay},
  // Output: LPASS codec port (0x7001023) behind a format converter
  {0x1001000, 0x1, 0x1, {0, 0, 0, 0x170, 1, 0x8001001, 0x30, 0, 1, 0x4014, 3, 0x800100e, 4, 2, 0x800100f, 4, 1, 0x8001010, 4, 1, 1, 0x8001000, 0x40, 0, 1, 0x4014, 4, 0x8001011, 8, 1, 3, 0x8001012, 4, 1, 0x8001013, 4, 0x2000, 0x8001014, 4, 2, 1, 0x8001002, 0x28, 0, 1, 0x4014, 0x4014, 3, 0x700101a, 0x6140, 0x7001015, 0x6141, 0x7001023, 0x6142, 1, 0x8001003, 0x50, 0, 3, 0x6140, 1, 0x8001015, 8, 1, 1, 0x6141, 1, 0x8001015, 8, 1, 1, 0x6142, 1, 0x8001015, 8, 1, 0, 0, 1, 0x8001004, 0x38, 0, 3, 0x6035, 1, 0x6140, 2, 0x6140, 1, 0x6141, 2, 0x6141, 1, 0x6142, 2, 0}, kAnalog},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x14, 0x6140, 0x8001026, 4, 0, 1}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x1c, 0x6140, 0x8001031, 0xc, 0, 0x19ab, 1, 0}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x58, 0x6141, 0x8001017, 0x10, 0, 0xbb80, 0x20010, 1, 0, 0x6141, 0x8001018, 8, 0, 1, 0, 0x6141, 0x8001154, 0x10, 0, 0, 0, 2, 0}, kDisplay},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x1c, 0x6141, 0x8001024, 0xc, 0, 0xbb80, 0x20010, 0x20001}, kAnalog},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x70, 0x6142, 0x8001017, 0x10, 0, 0xbb80, 0x20010, 1, 0, 0x6142, 0x8001018, 8, 0, 1, 0, 0x6142, 0x8001063, 0x10, 0, 1, 1, 3, 0, 0x6142, 0x8001176, 8, 0, 0, 0}, kAnalog},
  {0x1001001, 0x1, 0x1, {0, 0, 0, 0x18, 1, 0x8001005, 8, 0, 1, 0x4014}},
  {0x1001006, 0x10000050, 0x6030, {0, 0, 0, 0x30, 0x6030, 0x800100c, 0x20, 0, 1, 0x9001000, 0x24, 0xbb80, 0x10010, 0xf0010, 0x20001, 0x201}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x30, 0x6031, 0x8001008, 0x20, 0, 1, 0x9001000, 0x14, 0x10010, 0xf0010, 0x10001, 0x20000, 0x201}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x30, 0x6032, 0x8001008, 0x20, 0, 1, 0x9001000, 0x14, 0x10010, 0xf0010, 0x30001, 0x20000, 0x201}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x1c, 0x6034, 0x8001024, 0xc, 0, 0xbb80, 0x20010, 0x20001}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x14, 0x6035, 0x8001026, 4, 0, 1}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x1c, 0x6035, 0x8001031, 0xc, 0, 0x19af, 1, 0}},
  {0x100100c, 0x10000050, 0x1, {0x10003, 0, 0, 1, 0}},   // ring map: address and size are filled in
  {0x1001001, 0x1, 0x1, {0, 0, 0, 0x18, 1, 0x8001005, 8, 0, 1, 0x4004}},
  {0x1001002, 0x1, 0x1, {0, 0, 0, 0x18, 1, 0x8001005, 8, 0, 1, 0x4004}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x14, 0x6033, 0x8001035, 4, 0, 0x2000}},
};
const Message kRecord[] = {
  // LPASS codec port (0x7001024)
  {0x1001000, 0x1, 0x1, {0, 0, 0, 0x130, 1, 0x8001001, 0x30, 0, 1, 0x4016, 3, 0x800100e, 4, 2, 0x800100f, 4, 1, 0x8001010, 4, 2, 1, 0x8001000, 0x40, 0, 1, 0x4016, 4, 0x8001011, 8, 1, 3, 0x8001012, 4, 4, 0x8001013, 4, 0x2000, 0x8001014, 4, 2, 1, 0x8001002, 0x20, 0, 1, 0x4016, 0x4016, 2, 0x7001024, 0x6160, 0x700101a, 0x6161, 1, 0x8001003, 0x38, 0, 2, 0x6160, 1, 0x8001015, 8, 0, 1, 0x6161, 1, 0x8001015, 8, 1, 1, 0, 1, 0x8001004, 0x18, 0, 1, 0x6160, 1, 0x6161, 2, 0}},
  // Stream: format converter, packing, shared memory
  {0x1001000, 0x1, 0x1, {0, 0, 0, 0x1d0, 1, 0x8001001, 0x30, 0, 1, 0x4005, 3, 0x800100e, 4, 2, 0x800100f, 4, 1, 0x8001010, 4, 2, 1, 0x8001000, 0x40, 0, 1, 0x4005, 4, 0x8001011, 8, 1, 2, 0x8001012, 4, 4, 0x8001013, 4, 0x2000, 0x8001014, 4, 2, 1, 0x8001002, 0x38, 0, 1, 0x4005, 0x4005, 5, 0x700101a, 0x6040, 0x7001015, 0x6041, 0x7001003, 0x6042, 0x7001004, 0x6043, 0x7001001, 0x6044, 1, 0x8001003, 0x80, 0, 5, 0x6040, 1, 0x8001015, 8, 1, 1, 0x6041, 1, 0x8001015, 8, 1, 1, 0x6042, 1, 0x8001015, 8, 1, 1, 0x6043, 1, 0x8001015, 8, 1, 1, 0x6044, 1, 0x8001015, 8, 1, 0, 0, 1, 0x8001004, 0x58, 0, 5, 0x6161, 1, 0x6040, 2, 0x6040, 1, 0x6041, 2, 0x6041, 1, 0x6042, 2, 0x6042, 1, 0x6043, 2, 0x6043, 1, 0x6044, 2, 0}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x70, 0x6160, 0x8001017, 0x10, 0, 0xbb80, 0x20010, 1, 0, 0x6160, 0x8001018, 8, 0, 1, 0, 0x6160, 0x8001063, 0x10, 0, 1, 4, 3, 0, 0x6160, 0x8001176, 8, 0, 0, 0}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x14, 0x6161, 0x8001026, 4, 0, 1}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x1c, 0x6161, 0x8001031, 0xc, 0, 0x19ab, 1, 0}},
  {0x1001001, 0x1, 0x1, {0, 0, 0, 0x18, 1, 0x8001005, 8, 0, 1, 0x4016}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x14, 0x6040, 0x8001026, 4, 0, 1}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x1c, 0x6040, 0x8001031, 0xc, 0, 0x19af, 1, 0}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x1c, 0x6041, 0x8001024, 0xc, 0, 0xbb80, 0x20010, 0x20001}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x30, 0x6042, 0x8001008, 0x20, 0, 1, 0x9001000, 0x14, 0x10010, 0xf0010, 0x10001, 0x20000, 0x201}},
  {0x1001006, 0x1, 0x1, {0, 0, 0, 0x30, 0x6043, 0x8001008, 0x20, 0, 1, 0x9001000, 0x14, 0x10010, 0xf0010, 0x10001, 0x20000, 0x201}},
  {0x100100c, 0x10000050, 0x1, {0x10003, 0, 0, 1, 0}},
  {0x1001001, 0x1, 0x1, {0, 0, 0, 0x18, 1, 0x8001005, 8, 0, 1, 0x4005}},
  {0x1001002, 0x1, 0x1, {0, 0, 0, 0x18, 1, 0x8001005, 8, 0, 1, 0x4005}},
};

struct Output {
  const char *name;
  uint64_t registers;
  uint32_t index;                                          // DP TX number as known by DSP
  uint32_t clock;                                          // disp0_cc_mdss_dptxN_link_clk
  IOBufferMemoryDescriptor *memory = nullptr;
  DragonAudioShared *shared = nullptr;
  uint8_t *ring = nullptr;
  volatile uint32_t *dp = nullptr;
  uint32_t address = 0, handle = 0, users = 0;
  DragonAudio *service = nullptr;
  uint32_t stream = 0x4004, port = 0x4014;                 // the graph on the side of memory and of the connector
  uint32_t submitted = 0, completed = 0, away = 0;
  uint64_t due = 0, rate = 0;                                      // expected time of the next completion and period length, 24.8 ticks
} gOutputs[] = {{"HDMI", 0xae9a000, 2, 0x90}, {"DisplayPort", 0xae90000, 0, 0x5c}, {"Headphones", 0, 0, 0}, {"Headset Microphone", 0, 0, 0}};
bool input(const Output &o) { return &o == gOutputs + DRAGON_AUDIO_MICROPHONE; }

IOLock *gLock, *gCommand;                                  // DSP replies; one command at a time
ShengAdspChannel *gChannel;
volatile bool gUp, gCodec;
volatile unsigned gJack;                                   // 1 headphones, 2 a headset
uint32_t gWaiting, gStatus, gValue;
uint64_t *gTable;
volatile uint32_t *gClocks;

volatile uint32_t *map(uint64_t physical)
{
  IODeviceMemory *range = IODeviceMemory::withRange(physical, 0x1000);
  IOMemoryMap *mapped = range ? range->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(range);
  return mapped ? reinterpret_cast<volatile uint32_t *>(mapped->getVirtualAddress()) : nullptr;
}

// Without the link clock (no monitor connected) touching DP registers crashes the kernel.
bool live(const Output &o) { return !o.registers ? gJack > input(o) : (gClocks[o.clock / 4] & 0x80000001) == 1; }
// DisplayPort: move to the other USB-C port if the monitor is not on this one. Under gCommand.
void follow(Output &o)
{
  if (o.registers != 0xae90000) return;
  static volatile uint32_t *other;
  if (!other) other = map(0xae98000);
  if (!other || live(o)) return;
  volatile uint32_t *const was = o.dp;
  o.dp = other; other = was;
  o.index = !o.index; o.clock = o.index ? 0x84 : 0x5c;
}

int post(uint32_t op, uint32_t source, uint32_t target, uint32_t token, const uint32_t *words, uint32_t count)
{
  uint32_t packet[6 + 134] = {(24 + count * 4) << 8 | 0x60, 0x302, source, target, token, op};
  memcpy(packet + 6, words, count * 4);
  return sheng_adsp_send(gChannel, packet, 24 + count * 4);
}

// A command and its reply, up to a second.
IOReturn command(uint32_t op, uint32_t source, uint32_t target, const uint32_t *words, uint32_t count)
{
  uint64_t deadline;
  clock_interval_to_deadline(1, kSecondScale, &deadline);
  IOLockLock(gLock);
  gWaiting = op; gStatus = ~0u;
  int wait = THREAD_AWAKENED;
  if (post(op, source, target, 0, words, count)) gWaiting = 0;
  while (gWaiting && wait != THREAD_TIMED_OUT) wait = IOLockSleepDeadline(gLock, &gWaiting, deadline, THREAD_UNINT);
  gWaiting = 0;
  const uint32_t status = gStatus;
  IOLockUnlock(gLock);
  if (status) IOLog("DragonAudio: command %x: %x\n", op, status);
  return status ? kIOReturnIOError : kIOReturnSuccess;
}

uint32_t renumber(const Output &o, uint32_t word) { return (word & 0xfffffe00) == 0x4000 || (word & 0xfffffe00) == 0x6000 ? word + (&o - gOutputs) * kStep : word; }

IOReturn graph(const Output &o, uint32_t op, uint32_t subgraph)
{
  const uint32_t words[] = {0, 0, 0, 0x18, 1, 0x8001005, 8, 0, 1, renumber(o, subgraph)};
  return command(op, 1, 1, words, 10);
}

void submit(Output &o)
{
  const uint32_t slot = o.submitted % (DRAGON_AUDIO_FRAMES / DRAGON_AUDIO_PERIOD);
  const uint32_t words[11] = {o.address + slot * kBytes, 1, o.handle, kBytes, 0, 0, 0xff00};
  const uint32_t token = uint32_t(&o - gOutputs) << 16 | slot, space[8] = {words[0], 1, o.handle, kBytes};
  if (!(input(o) ? post(kRead, kPort, renumber(o, 0x6044), token, space, 8) : post(kWrite, kPort, renumber(o, 0x6030), token, words, 11))) ++o.submitted;
}

// A period has been played or recorded: clear the played one, hand over the next one and steer the timestamp to the clock of DSP.
void written(Output &o)
{
  const uint64_t now = mach_absolute_time() << 8;
  const uint32_t periods = DRAGON_AUDIO_FRAMES / DRAGON_AUDIO_PERIOD;
  if (!input(o)) bzero(o.ring + o.completed % periods * kBytes, kBytes);
  ++o.completed;
  submit(o);
  const int64_t error = int64_t(now - o.due);
  o.rate += error / 2048;
  const uint64_t reached = o.due + error / 32;
  o.due = reached + o.rate;
  if (o.completed % periods) return;
  o.shared->sequence = o.shared->sequence + 1;
  __asm__ volatile("dmb sy" ::: "memory");
  o.shared->sample = uint64_t(o.completed) * DRAGON_AUDIO_PERIOD;
  o.shared->host = reached >> 8;
  __asm__ volatile("dmb sy" ::: "memory");
  o.shared->sequence = o.shared->sequence + 1;
}

void received(void *, const uint8_t *data, uint32_t length)
{
  uint32_t w[14] = {};
  memcpy(w, data, length < sizeof w ? length : sizeof w);
  IOLockLock(gLock);
  if (w[5] == kWritten || w[5] == kFilled) {
    const uint32_t index = w[4] >> 16;
    if (index < sizeof gOutputs / sizeof *gOutputs && gOutputs[index].shared && gOutputs[index].shared->running) written(gOutputs[index]);
  } else if ((w[5] == kDone && w[6] == gWaiting) || (w[5] == kSet && gWaiting == 0x100100f) || (w[5] == kMapped && gWaiting == 0x100100c) || (w[5] == kStateReply && gWaiting == kState)) {
    gStatus = w[5] == kDone || w[5] == kSet ? w[7] : 0;
    gValue = w[6];
    gWaiting = 0;
    IOLockWakeup(gLock, &gWaiting, false);
  } else if (w[5] == kDone) IOLog("DragonAudio: reply %x: %x\n", w[6], w[7]);
  IOLockUnlock(gLock);
}

void state(void *, int up) { gUp = up; }

// Audio packets in the DP frame and the stream itself (msm_dp_audio_prepare).
uint32_t recovery(const Output &o) { return 0x80004100 | dragon_dp_speed(o.index) << 4; }   // the sample clock is made from the link clock
void port(Output &o, bool on)
{
  if (!o.dp || !live(o)) return;
  static const uint32_t setup[][2] = {{0x628, 0x00100066}, {0x62c, 0x1b800004}, {0x630, 0x67010000}, {0x634, 0x33443517}, {0x640, 0xce020000},
    {0x644, 0x67010000}, {0x678, 0xd8050000}, {0x67c, 0x00004b0f}, {0x690, 0x71060000}, {0x694, 0x00004b0f}, {0x6a8, 0x84840000}, {0x6ac, 0x3344d71b}};
  if (on) for (const auto &r : setup) o.dp[r[0] / 4] = r[1];
  if (on) o.dp[0x610 / 4] = recovery(o);
  o.dp[0x600 / 4] = (o.dp[0x600 / 4] & ~1u) | on;
  __asm__ volatile("dsb sy" ::: "memory");
}

void closeGraph(Output &o)
{
  graph(o, 0x1001003, o.port);
  graph(o, 0x1001004, o.port);
  graph(o, 0x1001003, o.stream);
  if (o.handle) command(0x100100d, kPort, 1, &o.handle, 1);
  o.handle = 0;
  graph(o, 0x1001004, o.stream);
  port(o, false);
}

IOReturn openGraph(Output &o)
{
  follow(o);
  if (!gUp || !live(o)) return kIOReturnNotReady;
  bzero(o.ring, 65536);
  port(o, true);
  const Message *const messages = input(o) ? kRecord : kOpen;
  for (uint32_t n = 0; n < (input(o) ? sizeof kRecord : sizeof kOpen) / sizeof(Message); ++n) {
    const Message &m = messages[n];
    if (m.kind != kAny && m.kind != (o.registers ? kDisplay : kAnalog)) continue;
    uint32_t words[134], count = m.op == 0x100100c ? 5 : 4 + m.words[3] / 4;
    for (uint32_t i = 0; i < count; ++i) words[i] = renumber(o, m.words[i]);
    if (m.op == 0x100100c) { words[2] = o.address; words[4] = 65536; }
    for (uint32_t i = 0; i + 5 < count; ++i) if (words[i] == 0x8001154) words[i + 5] = o.index;
    const IOReturn result = command(m.op, m.source, renumber(o, m.target), words, count);
    if (result != kIOReturnSuccess) { closeGraph(o); return result; }
    if (m.op == 0x100100c) o.handle = gValue;
  }
  IOLockLock(gLock);
  o.submitted = o.completed = 0;
  o.shared->sequence = 0; o.shared->sample = 0;
  o.shared->running = 1;
  for (uint32_t i = 0; i < DRAGON_AUDIO_QUEUED; ++i) submit(o);
  IOLockUnlock(gLock);
  const IOReturn result = graph(o, 0x1001002, o.port);
  IOLockLock(gLock);
  if (!o.completed) {
    o.rate = 240000 << 8;                                  // 480 frames with a 24 MHz timer
    o.shared->host = mach_absolute_time();
    o.due = (o.shared->host << 8) + o.rate;
  }
  IOLockUnlock(gLock);
  if (result != kIOReturnSuccess) { o.shared->running = 0; closeGraph(o); }
  return result;
}

IOReturn users(Output &o, int change)
{
  IOReturn result = kIOReturnSuccess;
  IOLockLock(gCommand);
  if (change > 0 && !o.users) result = openGraph(o);
  if (result == kIOReturnSuccess) o.users += change;
  if (change < 0 && !o.users) {
    IOLockLock(gLock);
    o.shared->running = 0;
    IOLockUnlock(gLock);
    closeGraph(o);
  }
  IOLockUnlock(gCommand);
  if (change > 0) IOLog("DragonAudio: %s: start %x\n", o.name, result);
  return result;
}

bool prepare(Output &o)
{
  o.memory = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) | IOOptionBits(kIOMemoryKernelUserShared)
    | IOOptionBits(kIOMapWriteCombineCache), DRAGON_AUDIO_BYTES, PAGE_SIZE);
  if (o.registers) o.dp = map(o.registers);
  if (!o.memory || (o.registers && !o.dp) || o.memory->prepare() != kIOReturnSuccess) return false;
  o.shared = static_cast<DragonAudioShared *>(o.memory->getBytesNoCopy());
  o.ring = reinterpret_cast<uint8_t *>(o.shared) + DRAGON_AUDIO_RING;
  bzero(o.shared, DRAGON_AUDIO_BYTES);
  // DSP sees 32 address bits: one gigabyte of the table per stream, as a block mapping the whole gigabyte with the ring.
  const uint64_t physical = o.memory->getPhysicalSegment(DRAGON_AUDIO_RING, nullptr, kIOMemoryMapperNone);
  const uint32_t slot = uint32_t(&o - gOutputs + 1) % 4;
  o.address = slot << 30 | uint32_t(physical & 0x3fffffff);
  gTable[slot] = (physical & ~0x3fffffffull) | 1ull << 10 | 3ull << 8 | 1ull << 6 | 1;
  return true;
}
}

class DragonAudio : public IOService {
  OSDeclareDefaultStructors(DragonAudio)
public:
  Output *output = nullptr;
};
OSDefineMetaClassAndStructors(DragonAudio, IOService)

class DragonAudioClient : public IOUserClient {
  OSDeclareDefaultStructors(DragonAudioClient)
  Output *output = nullptr;
  bool running = false;
  IOReturn run(bool on) {
    if (!output || on == running) return kIOReturnSuccess;
    const IOReturn result = users(*output, on ? 1 : -1);
    if (result == kIOReturnSuccess) running = on;
    return result;
  }
public:
  bool start(IOService *provider) override {
    auto *audio = OSDynamicCast(DragonAudio, provider);
    if (!audio || !IOUserClient::start(provider)) return false;
    output = audio->output;
    return true;
  }
  IOReturn clientClose() override { run(false); terminate(); return kIOReturnSuccess; }
  IOReturn clientMemoryForType(UInt32, IOOptionBits *options, IOMemoryDescriptor **memory) override {
    output->memory->retain();
    *options = kIOMapWriteCombineCache;
    *memory = output->memory;
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override {
    return selector <= DragonAudioStop ? run(selector == DragonAudioStart) : kIOReturnBadArgument;
  }
};
OSDefineMetaClassAndStructors(DragonAudioClient, IOUserClient)

static void startAudio(void *, wait_result_t)
{
  // The audio part of the DSP is ready seconds after its start.
  for (unsigned i = 0; !gUp && i < 1200; ++i) IOSleep(500);
  gValue = 0;
  for (unsigned i = 0; gUp && gValue != 1 && i < 60; ++i) if (command(kState, 1, 1, nullptr, 0) != kIOReturnSuccess || gValue != 1) IOSleep(500);
  void *handle = gValue == 1 ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
  if (!handle) IOLog("DragonAudio: DSP not ready: channel %d, state %x\n", gUp, gValue);
  else {
    dragon_audio_init();
    IOBufferMemoryDescriptor *table = IOBufferMemoryDescriptor::withOptions(IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), 4096, 4096);
    if (OSMetaClass::postModLoad(handle) == kOSReturnSuccess && table && table->prepare() == kIOReturnSuccess) {
      gTable = static_cast<uint64_t *>(table->getBytesNoCopy());
      bzero(gTable, 4096);
      gClocks = map(0xaf02000);
      bool ready = gClocks;
      for (Output &o : gOutputs) ready = prepare(o) && ready;
      __asm__ volatile("dc civac, %0\n dsb sy" :: "r"(gTable) : "memory");
      if (!ready || !dragon_smmu_stream(0xc01, table->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone))) IOLog("DragonAudio: memory or SMMU not ready\n");
      else {
        gCodec = dragon_codec_start([](const uint32_t *words, uint32_t count) { return command(0x100100f, 2, 2, words, count); });
        gOutputs[DRAGON_AUDIO_MICROPHONE].stream = 0x4005; gOutputs[DRAGON_AUDIO_MICROPHONE].port = 0x4016;
        for (;;) { for (unsigned n = 0; n < 20; ++n, IOSleep(50)) if (gJack == 2) if (const unsigned button = dragon_codec_button()) {
          IOService::getPlatform()->messageClients(iokit_vendor_specific_msg(DRAGON_BUTTON + button));
        }
        for (Output &o : gOutputs) {
        if (gCodec && &o == gOutputs) gJack = dragon_codec_jack();
        IOLockLock(gCommand);
        follow(o);
        if (o.registers && o.users && live(o) && (!(o.dp[0x600 / 4] & 1) || o.dp[0x610 / 4] != recovery(o))) { closeGraph(o); openGraph(o); }   // the monitor was reconnected during playback
        IOLockUnlock(gCommand);
        // A monitor leaves the list a few seconds after it is unplugged: it also goes away for a moment when it wakes up or changes the mode.
        const bool here = o.registers ? dragon_monitors >> (&o - gOutputs) & 1 : live(o);
        o.away = here ? 0 : o.away + 1;
        const uint32_t present = here || (o.registers && o.away < 5);
        if (o.service && o.shared->present != present) { o.shared->present = present; o.service->messageClients(iokit_vendor_specific_msg(1)); }
        if (o.service || !here || !live(o)) continue;
        auto *service = OSTypeAlloc(DragonAudio);
        if (!service || !service->init()) continue;
        service->output = &o;
        o.service = service;
        o.shared->present = 1;
        service->setProperty("name", o.name);
        service->setProperty("index", uint64_t(&o - gOutputs), 32);
        service->setProperty("IOUserClientClass", "DragonAudioClient");
        service->setProperty("NativeSandboxGrantProcess", "*");
        if (service->attach(IOService::getPlatform()) && service->start(IOService::getPlatform())) service->registerService();
        IOLog("DragonAudio: %s ready\n", o.name);
        } }
      }
    }
  }
  thread_terminate(current_thread());
}

extern "C" void dragon_audio_probe(void)
{
  static const ShengAdspClient client = {state, received};
  gLock = IOLockAlloc();
  gCommand = IOLockAlloc();
  gChannel = sheng_adsp_channel("adsp_apps", 512, 20, 0, &client, nullptr);
  thread_t thread = nullptr;
  if (gChannel && kernel_thread_start(startAudio, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
