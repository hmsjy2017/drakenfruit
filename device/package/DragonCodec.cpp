// SPDX-License-Identifier: GPL-2.0-only
// 3.5 mm jack: WCD9385 codec. Audio leaves the ADSP through the RX block (LPASS) and the first SoundWire bus, codec registers are reached through the second.
// The order and values of the steps were captured in Linux on this same board. The path is enabled once and stays enabled.
#include "DragonPcie.h"

namespace {
enum Block : uint8_t { kRx, kTx, kVa, kCodec };
struct Step { Block block; uint16_t at; uint8_t value; uint16_t wait = 0; };   // wait: pause before the write, hundreds of us

// Codec after reset: reference voltages, clocking, interrupts, jack detection.
const Step kCodecInit[] = {
  {kCodec, 0x3103, 0x1e}, {kCodec, 0x3103, 0x9e}, {kCodec, 0x3103, 0xde, 11}, {kCodec, 0x312a, 0x00, 11}, {kCodec, 0x3029, 0x85},
  {kCodec, 0x3001, 0x80}, {kCodec, 0x3001, 0xc0}, {kCodec, 0x3001, 0x80, 101}, {kCodec, 0x3132, 0x00}, {kCodec, 0x3140, 0x95}, {kCodec, 0x3141, 0x95},
  {kCodec, 0x30dd, 0xa8}, {kCodec, 0x345b, 0x06}, {kCodec, 0x31e1, 0x14}, {kCodec, 0x31df, 0x08}, {kCodec, 0x34d0, 0x55}, {kCodec, 0x34d1, 0x44},
  {kCodec, 0x34d2, 0x11}, {kCodec, 0x34d3, 0x00}, {kCodec, 0x34d4, 0x00}, {kCodec, 0x306b, 0xfa}, {kCodec, 0x306e, 0xfa}, {kCodec, 0x3071, 0xfa},
  {kCodec, 0x3074, 0xfa}, {kCodec, 0x308f, 0xfa, 6}, {kCodec, 0x30e2, 0xd9}, {kCodec, 0x3474, 0x00}, {kCodec, 0x3475, 0x00}, {kCodec, 0x3476, 0x00},
  {kCodec, 0x346c, 0xbf}, {kCodec, 0x346c, 0x9f}, {kCodec, 0x346c, 0x1f}, {kCodec, 0x346c, 0x5f}, {kCodec, 0x346c, 0x7f}, {kCodec, 0x346c, 0xff},
  {kCodec, 0x346b, 0xef}, {kCodec, 0x346b, 0xee}, {kCodec, 0x346b, 0xec}, {kCodec, 0x346b, 0xe4}, {kCodec, 0x346b, 0xec}, {kCodec, 0x346b, 0xe8, 6},
  {kCodec, 0x346b, 0xec}, {kCodec, 0x346b, 0x6c}, {kCodec, 0x346b, 0x4c}, {kCodec, 0x31b1, 0x08, 8}, {kCodec, 0x3014, 0x29}, {kCodec, 0x3014, 0x2d},
  {kCodec, 0x3014, 0xad}, {kCodec, 0x3122, 0xe6}, {kCodec, 0x3015, 0x09}, {kCodec, 0x3120, 0x82}, {kCodec, 0x3121, 0x06}, {kCodec, 0x301a, 0x18},
  {kCodec, 0x301b, 0x30}, {kCodec, 0x301c, 0x48}, {kCodec, 0x301d, 0xa0}, {kCodec, 0x301e, 0xa0}, {kCodec, 0x301f, 0xa0}, {kCodec, 0x3020, 0xa0},
  {kCodec, 0x3021, 0xa0}, {kCodec, 0x30d3, 0x96, 259}, {kCodec, 0x30d6, 0x96}, {kCodec, 0x300f, 0x0a}};
// RX block: mixers, filters and volume.
const Step kReceiver[] = {
  {kRx, 0x180, 0x05}, {kRx, 0x188, 0x06}, {kRx, 0x404, 0x08}, {kRx, 0x408, 0x65}, {kRx, 0x410, 0x02}, {kRx, 0x434, 0x02}, {kRx, 0x480, 0x04},
  {kRx, 0x484, 0x08}, {kRx, 0x488, 0x65}, {kRx, 0x48c, 0x8f}, {kRx, 0x490, 0x02}, {kRx, 0x494, 0x00}, {kRx, 0x498, 0x04}, {kRx, 0x49c, 0x7e},
  {kRx, 0x4a0, 0x00}, {kRx, 0x4a4, 0x08}, {kRx, 0x4a8, 0x00}, {kRx, 0x4ac, 0x00}, {kRx, 0x4b0, 0x00}, {kRx, 0x4b4, 0x02}, {kRx, 0x4b8, 0x08},
  {kRx, 0x4bc, 0x00}, {kRx, 0x4c0, 0x08}, {kRx, 0x4c4, 0x00}, {kRx, 0x4c8, 0x00}, {kRx, 0x4cc, 0x00}, {kRx, 0x4d0, 0x55}, {kRx, 0x4d4, 0x55},
  {kRx, 0x4d8, 0x55}, {kRx, 0x500, 0x04}, {kRx, 0x504, 0x00}, {kRx, 0x508, 0x64}, {kRx, 0x50c, 0x8f}, {kRx, 0x510, 0x02}, {kRx, 0x514, 0x00},
  {kRx, 0x518, 0x04}, {kRx, 0x51c, 0x7e}, {kRx, 0x520, 0x00}, {kRx, 0x524, 0x04}, {kRx, 0x528, 0x08}, {kRx, 0x52c, 0x00}, {kRx, 0x530, 0x00},
  {kRx, 0x534, 0x00}, {kRx, 0x538, 0x00}, {kRx, 0x53c, 0x00}, {kRx, 0x540, 0x02}, {kRx, 0x544, 0x08}, {kRx, 0x548, 0x00}, {kRx, 0x54c, 0x00},
  {kRx, 0xa2c, 0x63}, {kRx, 0xaac, 0x63}, {kRx, 0xd40, 0x00}, {kRx, 0xd44, 0x00}, {kRx, 0xd48, 0x00}, {kRx, 0xd4c, 0xa8}, {kRx, 0xd80, 0x00},
  {kRx, 0xd84, 0x00}, {kRx, 0xd88, 0x00}, {kRx, 0xd8c, 0xa8}, {kRx, 0xf00, 0x00}, {kRx, 0xf04, 0x00}, {kRx, 0xf08, 0x62}, {kRx, 0xf0c, 0x96},
  {kRx, 0xf80, 0x00}, {kRx, 0xf84, 0x00}, {kRx, 0xf88, 0x62}, {kRx, 0xf8c, 0x96}};
// Enable: clocks, RX path, charge pump, DAC, amplifier, unmute.
const Step kHeadphones[] = {
  {kCodec, 0x3408, 0x01}, {kCodec, 0x3008, 0x01}, {kCodec, 0x340d, 0xbc}, {kCodec, 0x340e, 0xbc}, {kCodec, 0x340f, 0xbc}, {kCodec, 0x3408, 0x03},
  {kCodec, 0x3128, 0x10}, {kRx, 0x400, 0x14}, {kRx, 0x440, 0x09}, {kRx, 0x42c, 0x14}, {kRx, 0x404, 0x0c}, {kRx, 0x28, 0x80}, {kRx, 0x81c, 0x08},
  {kRx, 0x410, 0x03}, {kRx, 0x200, 0x01}, {kRx, 0x220, 0xc0}, {kRx, 0x21c, 0x00}, {kRx, 0x208, 0x00}, {kRx, 0x404, 0x4c}, {kRx, 0x480, 0x14},
  {kRx, 0x4c0, 0x09}, {kRx, 0x4ac, 0x14}, {kRx, 0x484, 0x0c}, {kRx, 0x3c, 0x80}, {kRx, 0x85c, 0x08}, {kRx, 0x490, 0x03}, {kRx, 0x220, 0xc0},
  {kRx, 0x484, 0x4c}, {kRx, 0x414, 0x00}, {kRx, 0x494, 0x00}, {kCodec, 0x3409, 0xf1}, {kCodec, 0x344e, 0x04}, {kCodec, 0x30d9, 0x19},
  {kCodec, 0x3409, 0xf3}, {kCodec, 0x344e, 0x0c}, {kCodec, 0x3133, 0x82}, {kCodec, 0x30d3, 0xb6}, {kCodec, 0x3136, 0x82}, {kCodec, 0x30d6, 0xb6},
  {kCodec, 0x3008, 0x05}, {kCodec, 0x30a8, 0x8f}, {kCodec, 0x30af, 0xb0}, {kCodec, 0x3099, 0x02}, {kCodec, 0x3098, 0x1c}, {kCodec, 0x30a5, 0xeb},
  {kCodec, 0x3008, 0x45, 6}, {kCodec, 0x30af, 0xf0}, {kCodec, 0x3008, 0x4d, 7}, {kCodec, 0x3008, 0xcd}, {kCodec, 0x3098, 0x3a, 6},
  {kCodec, 0x3009, 0x08, 6}, {kCodec, 0x3009, 0x28}, {kCodec, 0x3465, 0x03}, {kCodec, 0x30af, 0xb0}, {kCodec, 0x3098, 0x1c}, {kCodec, 0x3009, 0x38},
  {kCodec, 0x3466, 0x03}, {kCodec, 0x3009, 0xf8}, {kCodec, 0x3008, 0xcf, 213}, {kCodec, 0x346c, 0xdf}, {kCodec, 0x346c, 0x9f}, {kRx, 0x400, 0x24, 8},
  {kRx, 0x480, 0x24}};
// Headset microphone: bias 1.8 V, ADC2, TX decimator 0 at 48 kHz with the gain of the ALSA profile of the board.
const Step kMicrophone[] = {
  {kCodec, 0x3417, 0x1f}, {kCodec, 0x3024, 0x90}, {kCodec, 0x3023, 0x50}, {kTx, 0x100, 0x02}, {kTx, 0x104, 0x01}, {kTx, 0x400, 0x14}, {kTx, 0x400, 0x34},
  {kTx, 0x404, 0x50}, {kTx, 0x418, 0x02}, {kTx, 0x418, 0x01}, {kTx, 0x40c, 0x1a, 61}, {kCodec, 0x3457, 0x03}, {kCodec, 0x3457, 0x02}, {kCodec, 0x300f, 0x34},
  {kCodec, 0x3410, 0x30}, {kCodec, 0x300f, 0x14}, {kCodec, 0x3408, 0x1b}, {kTx, 0x400, 0x24, 500}};

Mmio gBlocks[3];

// SoundWire 1.6 bus: 9.6 MHz, 48 rows by 16 columns.
struct Wire {
  Mmio io;
  uint32_t device = 0, sequence = 0;

  bool start(uint64_t base) {
    if (!io.map(base, 0x2000)) return false;
    io.w(0x101c, 0xf);
    io.w(0x500, 1);                                        // the controller assigns device numbers by itself
    io.w(0x204, 0x1ffff);
    io.update(0x1048, 0x1f << 17, 0x1f << 17);
    io.w(0x1044, 2);
    io.w(0x314, 0x80000007);
    io.w(0x04, 1); io.w(0x04, 2);
    io.w(0x208, ~0u);
    io.w(0x04, 3);
    for (unsigned i = 0; i < 100; ++i, IOSleep(1)) {
      const uint32_t status = io.r(0x1090);
      for (uint32_t n = 1; n < 12; ++n) if ((status >> 2 * n & 3) == 1) { device = n; return io.r(0x14) & 1; }
    }
    IOLog("DragonCodec: nothing on bus %llx: %x %x\n", base, io.r(0x14), io.r(0x1090));
    return false;
  }
  void idle(uint32_t shift) { for (unsigned i = 0; i < 1000 && (io.r(0x30c) >> shift & 0x1f); ++i) IODelay(10); }
  void write(uint32_t reg, uint8_t value) { idle(8); sequence = (sequence + 1) % 15; io.w(0x300, uint32_t(value) << 24 | device << 20 | sequence << 16 | reg); }
  int read(uint32_t reg) {
    idle(8);
    sequence = (sequence + 1) % 15;
    io.w(0x304, 1u << 24 | device << 20 | sequence << 16 | reg);
    for (unsigned i = 0; i < 1000; ++i, IODelay(10)) if (io.r(0x30c) >> 16 & 0x1f) {
      const uint32_t data = io.r(0x318);
      if ((data >> 8 & 0xf) == sequence) return data & 0xff;
    }
    return -1;
  }
  // A bus port and the matching codec port in the inactive bank 1.
  void port(uint32_t n, uint32_t interval, uint32_t bits, uint32_t lane, uint32_t window, uint32_t channels, uint32_t offset = 0) {
    const uint32_t at = 0x1024 + 0x100 * n;
    io.w(at + 0x08, bits - 1);
    io.w(at + 0x44, lane);
    io.w(at + 0x50, window);
    io.w(at + 0x40, channels << 24 | offset << 8 | interval);
    const uint32_t base = 0x100 * n;
    write(base + 0x02, 0); write(base + 0x03, uint8_t(bits - 1)); write(base + 0x32, uint8_t(interval)); write(base + 0x34, uint8_t(offset));
    write(base + 0x38, uint8_t(lane)); write(base + 0x30, uint8_t(channels));
  }
  void swap() {                                            // all devices switch banks at once, on a frame boundary
    write(0xf0, 1);
    io.w(0x105c, 0xf);
    idle(8);
    io.w(0x300, 0xfu << 24 | 0xf << 20 | 0xf << 16 | 0x70);
    IOSleep(10);
  }
} gAudio, gControl;

void apply(const Step &s)
{
  if (s.wait > 20) IOSleep(s.wait / 10 + 1); else if (s.wait) IODelay(s.wait * 100);
  if (s.block == kCodec) gControl.write(s.at, s.value); else gBlocks[s.block].w(s.at, s.value);
}

void resetWire(const Mmio &clocks, uint32_t at) { clocks.w(at, 3); IODelay(10); clocks.w(at, 1); }
}

// command: set parameters of the clock service ADSP.
extern "C" bool dragon_codec_start(IOReturn (*command)(const uint32_t *words, uint32_t count))
{
  for (uint32_t block = 1; block < 3; ++block) {           // power for LPASS macros and codecs
    const uint32_t words[] = {0, 0, 0, 0x14, 2, 0x8001032, 4, 0, block};
    if (command(words, 9) != kIOReturnSuccess) return false;
  }
  for (uint32_t clock : (const uint32_t[]){0x30c, 0x30d, 0x312, 0x313}) {   // TX and RX at 19.2 MHz
    const uint32_t words[] = {0, 0, 0, 0x24, 2, 0x800102c, 0x14, 0, 1, clock, 19200000, 1, 0};
    if (command(words, 13) != kIOReturnSuccess) return false;
  }
  Mmio pins, slew, audio, control, reset;
  if (!gBlocks[kRx].map(0x3200000, 0x1000) || !gBlocks[kTx].map(0x3220000, 0x1000) || !gBlocks[kVa].map(0x3370000, 0x1000) || !pins.map(0x33c0000, 0x6000)
    || !slew.map(0x355a000, 0x1000) || !audio.map(0x32a9000, 0x1000) || !control.map(0x33ec000, 0x1000) || !reset.map(0xf100000 + 106 * 0x1000, 0x1000)) return false;
  for (uint32_t pin = 0; pin < 6; ++pin) pins.w(pin * 0x1000, pin % 3 ? 0xc06 : 0xc04);
  slew.update(0, 0x3f3f, 0x1515);
  reset.w(4, 0); reset.w(0, 0x3c0);
  IODelay(30);
  reset.w(4, 2);
  IODelay(30);
  for (const Step &s : (const Step[]){{kVa, 0xd0, 0xcc}, {kVa, 0xd4, 0xcc}, {kVa, 0xd8, 0xcc}, {kVa, 0, 1}, {kVa, 4, 3}, {kVa, 4, 1}, {kVa, 0x80, 2}, {kVa, 8, 3}, {kVa, 8, 1},
    {kTx, 0x90, 1}, {kTx, 0, 1}, {kTx, 4, 1}, {kTx, 0x42c, 0xa}, {kTx, 8, 3}, {kTx, 8, 1},
    {kRx, 0x100, 3}, {kRx, 0x104, 2}, {kRx, 0x104, 0}, {kRx, 0x104, 1}}) apply(s);
  for (const Step &s : kReceiver) apply(s);
  for (uint8_t value : (const uint8_t[]){3, 1}) apply({kRx, 0x108, value});
  resetWire(audio, 0xa0);
  resetWire(control, 0x10);
  if (!gControl.start(0x3330000) || !gAudio.start(0x3210000)) return false;
  const int chip = gControl.read(0x34b0);
  if (chip < 0) { IOLog("DragonCodec: codec does not respond\n"); return false; }
  for (const Step &s : kCodecInit) apply(s);
  gAudio.port(1, 3, 2, 1, 0xf0, 3);                        // two channels of a delta-sigma stream
  gAudio.port(2, 0x1f, 8, 0, 0x63, 1);                     // amplifier power control (class H)
  gAudio.swap();
  for (const Step &s : kHeadphones) apply(s);
  gControl.port(1, 1, 1, 0, 0, 2, 1);                      // ADC2 is the second channel of the port
  gControl.swap();
  for (const Step &s : kMicrophone) apply(s);
  gControl.idle(8);
  IOLog("DragonCodec: codec %x, amplifier %x, state %x/%x, bus %x\n", chip, gControl.read(0x3009), gControl.read(0x3008), gControl.read(0x3014), gAudio.io.r(0x200));
  return true;
}

// What is in the jack: 0 nothing, 1 headphones, 2 a headset. Called once a second.
// The codec latches SW_DET when the contact gets to the state that bit 0x20 of 0x3014 waits for: 1 insertion, 0 removal.
extern "C" unsigned dragon_codec_jack(void)
{
  static unsigned plug, tries;
  static bool inserted;
  if (gControl.read(0x346e) & 0x10) {
    inserted = !inserted;
    gControl.write(0x3014, inserted ? 0x8d : 0xad);
    gControl.write(0x3471, 0x10);
    plug = 0; tries = inserted ? 3 : 0;
  }
  if (!tries || plug == 2) return plug;
  // The voltage of the microphone line under bias; a plug going in slowly gets more tries.
  --tries;
  gControl.write(0x3120, 0x92); gControl.write(0x3015, 0x09); gControl.write(0x3121, 0x16); gControl.write(0x3015, 0x89); gControl.write(0x3120, 0x9a);
  IOSleep(10);
  const int millivolts = gControl.read(0x3126) * 25 / 2;
  plug = millivolts > 75 && millivolts < 1700 ? 2 : 1;
  gControl.write(0x3120, plug == 2 ? 0x86 : 0x82);         // DETECTION_DONE: buttons are reported only after it
  gControl.write(0x3471, 3);                               // the plug going in looked like a button
  IOLog("DragonCodec: jack %u, %d mV\n", plug, millivolts);
  return plug;
}

// A button of the headset pressed and released since the last call, by the resistance it adds to the microphone line: 1 play, 2 voice, 3 and 4 volume
// up and down; 0 nothing. The end of the press is reported, because a plug going out also begins like one.
extern "C" unsigned dragon_codec_button(void)
{
  static unsigned button;
  const int events = gControl.read(0x346e);
  if (events <= 0 || !(events & 3)) return 0;
  if (events & 1) button = (gControl.read(0x3019) & 7) + 1;
  gControl.write(0x3471, uint8_t(events & 3));
  if (!(events & 2) && !(events & 16)) return 0;
  const unsigned done = events & 16 || button > 4 ? 0 : button;
  button = 0;
  return done;
}
