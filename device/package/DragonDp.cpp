// SPDX-License-Identifier: GPL-2.0-only
// Bringing up a DisplayPort link on USB-C without firmware: DISPCC clocks, QMP PHY (5 nm), AUX, link training and the stream.
// Sequence and PHY tables: Linux kernel 7.0 (phy-qcom-qmp-combo.c, sc8280xp_usb43dpphy_cfg; msm/dp), structure taken from
// ShengDp.cpp (UniXNU-sheng, 82b9ecf). PHY goes to DisplayPort entirely: with two lanes USB 3 does not come up next to it, USB 2 works.
#include "DragonDp.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>

namespace {
typedef volatile uint32_t *Regs;
// Ports: PHY, DP controller, GCC USB3, GPIOs of the SBU switch, DISPCC clocks (branches, sources, the PHY as a source).
const struct Connector {
  uint64_t phy, dp, gcc; unsigned select, enable;
  uint32_t auxClock, linkClock, linkInterface, pixelClock, auxSource, linkSource, linkDivider, pixelSource, linkParent, pixelParent;
} kConnectors[2] = {{0x88eb000, 0xae90000, 0x10f000, 164, 101, 0x206c, 0x205c, 0x2060, 0x2070, 0x2238, 0x21a4, 0x21bc, 0x21d8, 1, 2},
  {0x8903000, 0xae98000, 0x110000, 47, 48, 0x20a0, 0x2084, 0x2088, 0x2078, 0x22d0, 0x2268, 0x2280, 0x2250, 2, 4}}, *gAt = kConnectors;
Regs gClocks, gMaps[2][5], gPhy, gDp, gGcc, gSelect, gEnable;   // DISPCC, both ports, the selected port
unsigned gLanes, gCalibration;
uint32_t gRate;
uint8_t gCaps[16];

constexpr uint32_t kSerdes = 0x2000, kDpPhy = 0x2200, kTx[2] = {0x400, 0xa00};
constexpr uint32_t kAux = 0x200, kLink = 0x400, kStream = 0x1000;

struct Pair { uint16_t at; uint8_t value; };
const Pair kSerdesTable[] = {{0x184, 5}, {0x94, 0x3b}, {0x4c, 2}, {0x48, 0xc}, {0x50, 6}, {0x154, 0x30}, {0x58, 0xf}, {0x84, 0x36}, {0x88, 0x36},
  {0x7c, 0x16}, {0x80, 0x16}, {0x74, 6}, {0x78, 6}, {0x17c, 2}, {0xec, 0x3f}, {0xf0, 0}, {0x10c, 2}, {0xcc, 0}, {0xc, 0xa}, {0x168, 0xa}, {0x108, 0},
  {0x44, 0x17}, {0x174, 0x1f}};
const Pair kTxTable[] = {{0x80, 0x51}, {0x48, 0x1a}, {0xb0, 0x40}, {0x20, 0}, {0xe4, 0xff}, {8, 0xf}, {0x1c, 3}, {0xac, 0xf}, {0x54, 0}, {0x30, 0x11},
  {0x34, 0x11}, {0xd8, 1}};
const struct { uint32_t rate; uint8_t divider, values[7]; } kRates[] = {
  {162000, 1, {5, 0x69, 0x80, 7, 0x6f, 8, 4}}, {270000, 1, {3, 0x69, 0x80, 7, 0xf, 0xe, 8}},
  {540000, 2, {1, 0x8c, 0, 0xa, 0x1f, 0x1c, 8}}, {810000, 0, {0, 0x69, 0x80, 7, 0x2f, 0x2a, 8}}};
const uint16_t kRateRegs[7] = {0x158, 0xbc, 0xd0, 0xd4, 0xac, 0xb0, 0xa4};
const uint8_t kAuxTable[10] = {0, 0x13, 0xa4, 0, 0xa, 0x26, 0xa, 3, 0xb7, 3}, kAuxCalibration[] = {0x13, 0x23, 0x1d, 0x20};
const uint8_t kSwing[2][4][4] = {{{0x28, 0x2f, 0x36, 0x3f}, {0x31, 0x3e, 0x3f, 0xff}, {0x36, 0x3f, 0xff, 0xff}, {0x3f, 0xff, 0xff, 0xff}},
  {{0x22, 0x32, 0x36, 0x3a}, {0x29, 0x39, 0x3f, 0xff}, {0x30, 0x3f, 0xff, 0xff}, {0x3f, 0xff, 0xff, 0xff}}};
const uint8_t kEmphasis[2][4][4] = {{{0x20, 0x2d, 0x34, 0x3a}, {0x20, 0x2e, 0x35, 0xff}, {0x20, 0x2e, 0xff, 0xff}, {0x24, 0xff, 0xff, 0xff}},
  {{0x20, 0x2c, 0x35, 0x3b}, {0x22, 0x2e, 0x36, 0xff}, {0x22, 0x31, 0xff, 0xff}, {0x24, 0xff, 0xff, 0xff}}};

Regs map(uint64_t physical, uint32_t bytes)
{
  IODeviceMemory *range = IODeviceMemory::withRange(physical, bytes);
  IOMemoryMap *mapped = range ? range->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(range);
  return mapped ? reinterpret_cast<Regs>(mapped->getVirtualAddress()) : nullptr;
}
uint32_t get(Regs base, uint32_t at) { return base[at / 4]; }
void set(Regs base, uint32_t at, uint32_t value) { base[at / 4] = value; __asm__ volatile("dsb sy" ::: "memory"); }
bool wait(Regs base, uint32_t at, uint32_t mask, uint32_t want)   // up to 20 ms
{
  for (unsigned i = 0; i < 200; ++i, IODelay(100)) if ((get(base, at) & mask) == want) return true;
  return false;
}

bool running(uint32_t branch) { return (get(gClocks, branch) & 0x80000001) == 1; }
bool toggle(uint32_t branch, bool on)
{
  set(gClocks, branch, (get(gClocks, branch) & ~1u) | on);
  return wait(gClocks, branch, 0x80000000, on ? 0 : 0x80000000);
}
void source(uint32_t rcg, uint32_t config)
{
  set(gClocks, rcg + 4, config);
  set(gClocks, rcg, get(gClocks, rcg) | 1);
  wait(gClocks, rcg, 1, 0);
}

// ---- AUX ----
void auxReset()
{
  const uint32_t control = get(gDp, kAux + 0x30);
  set(gDp, kAux + 0x30, control | 2);
  IODelay(1000);
  set(gDp, kAux + 0x30, control & ~2u);
}
void auxStart()
{
  set(gDp, 0x20, 0);
  set(gDp, 0x24, 0);
  set(gDp, kAux + 0xc, 0);
  set(gDp, kAux + 0x3c, 0xffff);
  set(gDp, kAux + 0x40, 0xffff);
  auxReset();
  set(gDp, kAux + 0x30, get(gDp, kAux + 0x30) | 1);
}
// One transfer: length, 0 if refused, -1 on error. Controller interrupts are masked, the state is polled.
int transfer(bool native, bool reading, uint32_t address, uint8_t *data, unsigned size, bool more)
{
  constexpr uint32_t done = 1 << 3, defer = 1 << 12 | 1 << 21, nack = 1 << 18, failed = 1 << 6 | 1 << 9 | 1 << 15 | 1 << 27, all = done | defer | nack | failed;
  if (const uint32_t stale = get(gDp, 0x20) & all) set(gDp, 0x20, stale << 1);
  const uint8_t header[4] = {uint8_t((address >> 16 & 15) | (reading ? 16 : 0)), uint8_t(address >> 8), uint8_t(address), uint8_t(size - 1)};
  for (unsigned i = 0; i < 4 + (reading ? 0 : size); ++i) set(gDp, kAux + 0x34, uint32_t(i < 4 ? header[i] : data[i - 4]) << 8 | (i ? 0 : 0x80000000));
  set(gDp, kAux + 0x38, 0);
  (void)get(gPhy, kDpPhy + 0xd8);
  for (uint32_t clear : (const uint32_t[]){0x1f, 0x9f, 0}) set(gPhy, kDpPhy + 0x58, clear);
  set(gDp, kAux + 0x38, 0x200 | (native ? 0 : 0x100) | (more ? 0x800 : 0));
  uint32_t state = 0;
  for (unsigned i = 0; i < 1000 && !(state = get(gDp, 0x20) & all); ++i) IODelay(20);
  if (state) set(gDp, 0x20, state << 1);
  set(gDp, kAux + 0x38, get(gDp, kAux + 0x38) & ~0x200u);
  if (!state || state & failed) { auxReset(); return -1; }
  if (state & (defer | nack)) return 0;
  if (reading) {
    set(gDp, kAux + 0x34, 0x80000001);
    (void)get(gDp, kAux + 0x34);
    for (unsigned i = 0; i < size; ++i) data[i] = uint8_t(get(gDp, kAux + 0x34) >> 8);
  }
  return int(size);
}
bool talk(bool native, bool reading, uint32_t address, uint8_t *data, unsigned size, bool more = false)
{
  for (unsigned i = 1; i <= 10; ++i, IOSleep(1)) {
    const int result = transfer(native, reading, address, data, size, more);
    if (result == int(size)) return true;
    if (result < 0 && i % 3 == 0) set(gPhy, kDpPhy + 0x24, kAuxCalibration[++gCalibration % 4]);
  }
  return false;
}
bool dpcdRead(uint32_t at, uint8_t *data, unsigned size) { return talk(true, true, at, data, size); }
bool dpcdWrite(uint32_t at, uint8_t value) { return talk(true, false, at, &value, 1); }

bool describe(ShengDpEdidInfo *info, uint32_t *serial)
{
  static uint8_t edid[512];
  unsigned blocks = 1, block = 0;
  for (; block < blocks; ++block) {
    uint8_t *to = edid + block * 128;
    for (unsigned at = 0; at < 128; at += 16) {
      uint8_t segment = uint8_t(block / 2), offset = uint8_t(block * 128 + at);
      if ((segment && !talk(false, false, 0x30, &segment, 1, true)) || !talk(false, false, 0x50, &offset, 1, true) || !talk(false, true, 0x50, to + at, 16)) goto out;
    }
    if (!sheng_dp_edid_checksum_ok(to)) break;
    if (!block) blocks = 1 + IOMin(unsigned(edid[126]), 3u);
  }
out:
  if (!block || !sheng_dp_edid_parse(edid, block * 128, info)) return false;
  *serial = sheng_dp_le32(edid + 12);
  // The screen is driven as two halves, each of even width.
  unsigned kept = 0;
  for (unsigned i = 0; i < info->mode_count; ++i) {
    ShengDpDpuPlan plan;
    if (!(info->modes[i].h_active & 3) && info->modes[i].pixel_clock_khz <= 600000 && sheng_dp_dpu_plan_mode(&info->modes[i], &plan)) info->modes[kept++] = info->modes[i];
  }
  info->mode_count = uint8_t(kept);
  return true;
}

// ---- PHY ----
void phyMode(bool reverse)
{
  set(gPhy, 8, get(gPhy, 8) | 1);
  set(gPhy, 0x1c, get(gPhy, 0x1c) | 15);      // reset of both halves
  set(gPhy, 0x10, 2u | reverse);
  set(gPhy, 0, 2);                            // only DisplayPort
  set(gPhy, 0x1c, get(gPhy, 0x1c) & ~3u);
  set(gPhy, 0xc, get(gPhy, 0xc) & ~3u);
  set(gPhy, 4, get(gPhy, 4) & ~1u);
}
bool swing(uint8_t level, uint8_t emphasis)
{
  const unsigned fast = gRate > 270000;
  const uint8_t a = kSwing[fast][level][emphasis], b = kEmphasis[fast][level][emphasis];
  if (a == 0xff || b == 0xff) return false;
  for (uint32_t tx : kTx) { set(gPhy, tx + 0x14, a | 0x20); set(gPhy, tx + 0xc, b | 0x20); }
  return true;
}
bool phyPower(bool reverse)
{
  for (const Pair &p : kSerdesTable) set(gPhy, kSerdes + p.at, p.value);
  uint8_t divider = 0;
  for (const auto &r : kRates) if (r.rate == gRate) {
    divider = r.divider;
    for (unsigned i = 0; i < 7; ++i) set(gPhy, kSerdes + kRateRegs[i], r.values[i]);
  }
  for (uint32_t tx : kTx) for (const Pair &p : kTxTable) set(gPhy, tx + p.at, p.value);
  swing(0, 0);
  set(gPhy, kDpPhy + 0x14, 0xf);
  set(gPhy, kDpPhy + 0x18, 0x65 | (gLanes == 4 || reverse ? 8 : 0) | (gLanes == 4 || !reverse ? 16 : 0));
  set(gPhy, kDpPhy + 0x1c, reverse ? 0x4c : 0x5c);
  set(gPhy, kDpPhy + 0x28, 0xa4);
  set(gPhy, kDpPhy + 0x78, 5);
  set(gPhy, kDpPhy + 0x9c, 5);
  set(gPhy, kDpPhy + 0x70, divider);
  for (uint32_t step : (const uint32_t[]){1, 5, 1, 9}) set(gPhy, kDpPhy + 0x10, step);
  set(gPhy, kSerdes + 0x9c, 0x20);
  if (!wait(gPhy, kSerdes + 0x178, 1, 1) || !wait(gPhy, kSerdes + 0x140, 3, 3)) return false;
  set(gPhy, kDpPhy + 0x10, 0x19);
  if (!wait(gPhy, kDpPhy + 0xdc, 3, 3)) return false;
  // The transmitter lanes need a clock that is already running.
  source(gAt->linkSource, gAt->linkParent << 8);
  set(gClocks, gAt->linkDivider, 3);
  if (!toggle(gAt->linkClock, true) || !toggle(gAt->linkInterface, true)) return false;
  const uint32_t bias[2] = {gLanes > 2 || reverse ? 0x3fu : 0x15u, gLanes > 2 || !reverse ? 0x3fu : 0x15u};
  for (unsigned i = 0; i < 2; ++i) { set(gPhy, kTx[i] + 0x4c, 0x10); set(gPhy, kTx[i] + 0x48, bias[i]); }
  set(gPhy, kDpPhy + 0x10, 0x18);
  IODelay(2000);
  set(gPhy, kDpPhy + 0x10, 0x19);
  if (!wait(gPhy, kDpPhy + 0xdc, 2, 2)) return false;
  for (uint32_t tx : kTx) set(gPhy, tx + 0x50, 0xa);
  return true;
}

// The controller and PHY do not survive a PLL stop while its clocks are on, so the stream and branches go first.
void quiesce()
{
  const bool link = running(gAt->linkClock), pixel = running(gAt->pixelClock);
  if (pixel) set(gDp, kStream + 0x10, 0);
  if (link) {
    set(gDp, kLink + 4, 0x100);               // PUSH_IDLE
    IODelay(2000);
    set(gDp, kLink, get(gDp, kLink) & ~1u);
    set(gDp, kLink + 4, 0);
  }
  if (pixel) { toggle(gAt->pixelClock, false); source(gAt->pixelSource, 0); }
  if (link) { toggle(gAt->linkInterface, false); toggle(gAt->linkClock, false); source(gAt->linkSource, 0); }
  set(gPhy, kDpPhy + 0x10, 0);
  IODelay(100);
  set(gPhy, kDpPhy + 0x18, 0x67);             // AUX stays
}

void configure()
{
  set(gDp, kLink + 0x38, 0xe4);
  set(gDp, kLink + 8, 0x4107 | (gLanes - 1) << 4 | (gCaps[2] & 0x80 ? 0x40 : 0));
  set(gDp, kLink + 0x2c, 0x21);               // 8-bit RGB, common clock
}
bool levels(uint8_t level, uint8_t emphasis)
{
  swing(level, emphasis);
  const uint8_t value = level | emphasis << 3 | (level == 3 ? 4 : 0) | (emphasis == 3 ? 32 : 0);
  uint8_t all[4] = {value, value, value, value};
  return talk(true, false, 0x103, all, gLanes);
}
bool pattern(unsigned number, uint8_t code)
{
  set(gDp, kLink + 4, 0);
  if (number) { set(gDp, kLink + 4, 1 << (number - 1)); wait(gDp, kLink + 0x40, 1 << (number + 2), 1 << (number + 2)); }
  return dpcdWrite(0x102, code);
}
bool train(bool reverse)
{
  quiesce();
  dpcdWrite(0x600, 1);
  IOSleep(2);
  if (!phyPower(reverse)) { IOLog("DragonDp: PHY did not come up: %x %x %x\n", get(gPhy, kSerdes + 0x178), get(gPhy, kSerdes + 0x140), get(gPhy, kDpPhy + 0xdc)); return false; }
  configure();
  const uint32_t main = (get(gDp, kLink) & ~0x01800103u) | 1 << 25;
  for (uint32_t step : (const uint32_t[]){0, 2, 0, 1}) set(gDp, kLink, main | step);
  set(gDp, 0x10, 1);                          // without a reset under a running link clock it does not emit training patterns
  IODelay(1000);
  set(gDp, 0x10, 0);
  if (!(get(gDp, kLink) & 1)) { configure(); for (uint32_t step : (const uint32_t[]){0, 2, 0, 1}) set(gDp, kLink, main | step); }
  if (!(get(gDp, kAux + 0x30) & 1)) auxStart();
  uint8_t setup[2] = {sheng_dp_khz_to_bw_code(gRate), uint8_t(gLanes | (gCaps[2] & 0x80))}, state[6] = {}, level = 0, emphasis = 0;
  if (!talk(true, false, 0x100, setup, 2)) return false;
  dpcdWrite(0x107, 0);
  dpcdWrite(0x108, 1);
  bool clock = false, equal = false;
  pattern(1, 0x21);
  levels(0, 0);
  for (unsigned i = 0; i < 10 && !clock; ++i) {
    IODelay(1000);
    if (!dpcdRead(0x202, state, 6)) break;
    clock = sheng_dp_check_cr(state, uint8_t(gLanes));
    if (!clock) { sheng_dp_adjust_levels(state, uint8_t(gLanes), &level, &emphasis); levels(level, emphasis); }
  }
  if (clock) {
    if (gCaps[3] & 0x80) pattern(4, 7); else if (gCaps[2] & 0x40) pattern(3, 0x23); else pattern(2, 0x22);
    levels(level, emphasis);
    for (unsigned i = 0; i < 6 && !equal; ++i) {
      IOSleep(IOMax(4, (gCaps[14] & 0x7f) * 4));
      if (!dpcdRead(0x202, state, 6) || !sheng_dp_check_cr(state, uint8_t(gLanes))) break;
      equal = sheng_dp_check_eq(state, uint8_t(gLanes));
      if (!equal) { sheng_dp_adjust_levels(state, uint8_t(gLanes), &level, &emphasis); levels(level, emphasis); }
    }
  }
  pattern(0, 0);
  IOLog("DragonDp: %u x%u: %s, levels %u/%u, state %x %x %x\n", gRate, gLanes, equal ? "trained" : clock ? "no equalization" : "no clock", level, emphasis, state[0], state[1], state[2]);
  return equal;
}

bool stream(const ShengDpTiming &m)
{
  ShengDpTuParams unit;
  uint32_t top = 1, bottom = 1;
  if (!sheng_dp_calc_tu(&m, gRate, uint8_t(gLanes), &unit)) return false;
  sheng_dp_rational_approx(m.pixel_clock_khz / 2, gRate == 162000 ? 810000 : 1350000, 0xffff, 0xffff, &top, &bottom);   // two pixels per clock
  set(gClocks, gAt->pixelSource + 8, top);
  set(gClocks, gAt->pixelSource + 12, ~(bottom - top) & 0xffff);
  set(gClocks, gAt->pixelSource + 16, ~bottom & 0xffff);
  source(gAt->pixelSource, 2 << 12 | gAt->pixelParent << 8);
  if (!toggle(gAt->pixelClock, true)) return false;
  configure();
  const uint32_t across = m.h_active + m.h_blank, down = m.v_active + m.v_blank;
  const uint32_t values[][2] = {{0x10, unit.mvid}, {0x18, unit.nvid}, {0x1c, down << 16 | across}, {0x20, uint32_t(m.v_blank - m.v_front_porch) << 16 | uint32_t(m.h_blank - m.h_front_porch)},
    {0x24, uint32_t(m.v_sync_neg) << 31 | uint32_t(m.v_sync_width) << 16 | uint32_t(m.h_sync_neg) << 15 | m.h_sync_width}, {0x28, uint32_t(m.v_active) << 16 | m.h_active},
    {0x30, unit.valid_boundary}, {0x4c, unit.tu_size - 1}, {0x34, unit.valid_boundary2}};
  for (const auto &v : values) set(gDp, kLink + v[0], v[1]);
  set(gDp, kStream + 0x7c, 0);
  set(gDp, kStream + 0x14, get(gDp, kStream + 0x14) | 16);
  set(gDp, kStream + 0x60, 0);
  set(gDp, kStream, 0);
  return true;
}
}

bool dragon_dp_map(void)
{
  bool ok = (gClocks = map(0xaf00000, 0x10000));
  for (unsigned i = 0; i < 2; ++i) {
    const Connector &c = kConnectors[i];
    const uint64_t ranges[5][2] = {{c.phy, 0x4000}, {c.dp, 0x2000}, {c.gcc, 0x1000}, {0xf100000 + c.select * 0x1000, 0x1000}, {0xf100000 + c.enable * 0x1000, 0x1000}};
    for (unsigned n = 0; n < 5; ++n) ok = (gMaps[i][n] = map(ranges[n][0], uint32_t(ranges[n][1]))) && ok;
  }
  dragon_dp_select(0);
  return ok;
}
void dragon_dp_select(unsigned connector)
{
  gAt = kConnectors + connector;
  gPhy = gMaps[connector][0]; gDp = gMaps[connector][1]; gGcc = gMaps[connector][2]; gSelect = gMaps[connector][3]; gEnable = gMaps[connector][4];
}
bool dragon_dp_live(void)
{
  if (!running(gAt->auxClock) || !running(gAt->linkClock) || !running(gAt->pixelClock) || !(get(gDp, kLink) & 1)) return false;
  gLanes = (get(gDp, kLink + 8) >> 4 & 3) + 1;
  gCaps[2] = get(gDp, kLink + 8) & 0x40 ? 0x80 : 0;
  return true;
}
bool dragon_dp_describe(ShengDpEdidInfo *info, uint32_t *serial) { return describe(info, serial); }

bool dragon_dp_connect(bool reverse, unsigned lanes, ShengDpEdidInfo *info, uint32_t *serial, ShengDpTiming *mode)
{
  if (get(gGcc, 0x58) >> 31 || !(get(gClocks, 0x3000) >> 31)) { IOLog("DragonDp: PHY without clocks: %x %x\n", get(gGcc, 0x58), get(gClocks, 0x3000)); return false; }
  if (running(gAt->linkClock) || running(gAt->pixelClock)) quiesce();
  set(gSelect, 0, 0x3c0); set(gSelect, 4, reverse ? 2 : 0);
  set(gEnable, 0, 0x3c0); set(gEnable, 4, 0);
  source(gAt->auxSource, 0);
  if (!toggle(gAt->auxClock, true)) return false;
  phyMode(reverse);
  set(gDp, 0x14, 5);
  IODelay(1000);
  set(gDp, 0x14, 0);
  set(gPhy, kDpPhy + 0x18, 0x67);
  set(gPhy, kSerdes + 0x44, 0x17);
  for (unsigned i = 0; i < 10; ++i) set(gPhy, kDpPhy + 0x20 + i * 4, kAuxTable[i]);
  gCalibration = 0;
  set(gPhy, kDpPhy + 0x54, 0x1f);
  auxStart();
  IOSleep(20);
  ShengDpDpcdCaps caps;
  if (!dpcdRead(0, gCaps, sizeof gCaps) || !sheng_dp_dpcd_parse(gCaps, &caps)) { IOLog("DragonDp: the monitor does not answer on AUX\n"); return false; }
  if (!describe(info, serial) || !info->mode_count) { IOLog("DragonDp: EDID not read\n"); return false; }
  gLanes = IOMin(lanes, unsigned(caps.max_lanes));
  sheng_dp_pick_best_mode(info, uint8_t(gLanes), caps.max_link_rate_khz, mode);
  const uint32_t first = sheng_dp_choose_link_rate(mode, uint8_t(gLanes), caps.max_link_rate_khz);
  bool ready = false;
  for (unsigned i = 0; i < 5 && !ready; ++i) {   // the required rate, then the others from the top down
    gRate = i ? kRates[4 - i].rate : first;
    if (gRate <= caps.max_link_rate_khz && (!i || gRate != first)) ready = train(reverse);
  }
  if (!ready) return false;
  sheng_dp_pick_best_mode(info, uint8_t(gLanes), gRate, mode);
  return stream(*mode);
}
bool dragon_dp_video(void)
{
  set(gDp, kLink + 4, 0x80);
  const bool ready = wait(gDp, kLink + 0x40, 1, 1);
  IOLog("DragonDp: stream %s: %x %x, DPU clock %x\n", ready ? "running" : "did not start", get(gDp, kLink), get(gDp, kLink + 0x40), get(gClocks, 0x20f8));
  return ready;
}
bool dragon_dp_good(void)
{
  uint8_t state[6];
  return running(gAt->auxClock) && dpcdRead(0x202, state, 6) && sheng_dp_check_cr(state, uint8_t(gLanes)) && sheng_dp_check_eq(state, uint8_t(gLanes));
}
void dragon_dp_down(bool unplugged)
{
  if (!running(gAt->auxClock)) return;
  quiesce();
  if (!unplugged) return;
  set(gPhy, kDpPhy + 0x18, 2);
  set(gEnable, 4, 2);
  toggle(gAt->auxClock, false);
}
