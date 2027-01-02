// SPDX-License-Identifier: GPL-2.0-only
// Bluetooth daemon for MT7922 and NFA765. The USB loaders follow Linux btmtk.c and btusb.c.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/kern_control.h>
#include <sys/socket.h>
#include <sys/sys_domain.h>
#include <unistd.h>

#define FAIL(...) (fprintf(stderr, __VA_ARGS__), fputc('\n', stderr), exit(1))
struct ready { uint8_t address[6]; char firmware[58]; };   // same as in DragonBluetooth.cpp

static IOUSBInterfaceInterface650 **interface, **voice;   // events and data, voice (SCO)
static int control = -1;
static uint8_t pipes[3];                 // interrupt (events), bulk in, bulk out
static uint16_t packetSize[3];
enum { MT7922 = 0xe0d8, NFA765 = 0xe0e3 };
static int product;
enum { kEvent, kIn, kOut };

static IOReturn request(uint8_t type, uint8_t code, uint32_t reg, void *data, uint16_t length, uint32_t *done)
{
  IOUSBDevRequestTO r = {type, code, reg >> 16, reg & 0xffff, length, data, 0, 2000, 2000};
  const IOReturn error = (*interface)->ControlRequestTO(interface, 0, &r);
  if (done) *done = r.wLenDone;
  return error;
}
static uint32_t readRegister(uint32_t reg)
{
  uint8_t v[4] = {0};
  if (request(0xc0, 0x63, reg, v, 4, NULL)) FAIL("cannot read register %x", reg);
  return v[0] | v[1] << 8 | v[2] << 16 | (uint32_t)v[3] << 24;
}
static void command(uint16_t opcode, const void *data, uint8_t length)
{
  uint8_t packet[258] = {opcode & 0xff, opcode >> 8, length};
  if (length) memcpy(packet + 3, data, length);
  const IOReturn error = request(0x20, 0, 0, packet, 3 + length, NULL);
  if (error) FAIL("command %04x: %x", opcode, error);
}
// Command for the module's boot loader. The reply is fetched over the control pipe. Returns the flag from the reply.
static uint8_t wmt(uint8_t op, uint8_t flag, const void *data, uint8_t length)
{
  uint8_t body[255] = {1, op, length + 1, 0, flag}, event[64];
  memcpy(body + 5, data, length);
  command(0xfc6f, body, 5 + length);
  for (int i = 0; i < 4000; ++i) {
    uint32_t bytes = 0;
    if (!request(0xc0, 1, 48 << 16, event, sizeof event, &bytes) && bytes >= 7) {
      if (event[3] != op) FAIL("WMT: reply %02x instead of %02x", event[3], op);
      return event[6];
    }
    usleep(500);
  }
  FAIL("WMT: no reply to %02x", op);
}

static void loadFirmware(struct ready *ready)
{
  char path[256];
  const uint32_t chip = readRegister(0x70010200), version = readRegister(0x80021004);
  if (chip != 0x7922) FAIL("unknown module %x", chip);
  snprintf(path, sizeof path, "/private/var/ngpu/fw/BT_RAM_CODE_MT7922_1_%x_hdr.bin", (version & 0xff) + 1);
  FILE *file = fopen(path, "r");
  if (!file) FAIL("missing %s", path);
  fseek(file, 0, SEEK_END);
  const size_t size = ftell(file);
  uint8_t *image = malloc(size);
  rewind(file);
  if (size < 96 || fread(image, 1, size, file) != size) FAIL("%s cannot be read", path);
  fclose(file);
  uint32_t sections;
  memcpy(&sections, image + 44, 4);
  for (uint32_t i = 0; i < sections && 96 + 64 * (i + 1) <= size; ++i) {
    const uint8_t *map = image + 96 + 64 * i;
    uint32_t offset, left;
    memcpy(&offset, map + 4, 4);
    memcpy(&left, map + 16, 4);
    if (!left) continue;
    if (offset > size || left > size - offset) FAIL("%s is damaged", path);
    uint8_t head[53] = {0}, state;
    memcpy(head + 1, map + 12, 52);
    for (int retry = 0; (state = wmt(1, 0, head, sizeof head)) == 1; usleep(100000)) if (++retry > 20) FAIL("firmware download did not start");
    if (state == 2) continue;                   // already loaded
    for (const uint8_t *from = image + offset; left;) {
      const uint8_t bytes = left < 250 ? left : 250;
      wmt(1, from == image + offset ? 1 : left == bytes ? 3 : 2, from, bytes);
      from += bytes; left -= bytes;
    }
  }
  usleep(120000);
  uint8_t option[4] = {1, 0, 1, 0};
  request(0x5e, 2, 0x74011890, option, 4, NULL);
  wmt(6, 0, (uint8_t[]){1}, 1);
  snprintf(ready->firmware, sizeof ready->firmware, "MT7922 %.14s", image);
  free(image);
}

static void qcaControl(uint8_t type, uint8_t code, void *buf, uint16_t size)
{
  uint32_t done = 0;
  IOReturn error = request(type, code, 0, buf, size, &done);
  if (error || done != size) FAIL("QCA request %x: %x, %u of %u bytes", code, error, done, size);
}

static void qcaDownload(const char *path, size_t size, uint16_t header)
{
  FILE *file = fopen(path, "rb");
  if (!file) FAIL("missing %s", path);
  uint8_t *image = malloc(size);
  if (!image || fread(image, 1, size, file) != size || fgetc(file) != EOF || ferror(file)) FAIL("invalid %s", path);
  fclose(file);
  qcaControl(0x40, 1, image, header);
  usleep(20000);   // Endpoint 2 changes from ACL to firmware download.
  for (size_t off = header; off < size;) {
    uint32_t bytes = size - off > 4096 ? 4096 : (uint32_t)(size - off);
    IOReturn error = (*interface)->WritePipeTO(interface, pipes[kOut], image + off, bytes, 3000, 3000);
    if (error) FAIL("%s at %zu: %x", path, off, error);
    off += bytes;
  }
  free(image);
}

static void loadQualcomm(struct ready *ready)
{
  struct version { uint32_t rom, patch, ram; uint8_t chip, platform; uint16_t flags; uint32_t reserved; } v;
  uint8_t status;
  qcaControl(0xc0, 9, &v, sizeof v);
  if (v.rom != 0x00130201) FAIL("unsupported QCA ROM %x", v.rom);
  qcaControl(0xc0, 5, &status, 1);
  if (!(status & 0x80)) {
    if (v.patch >= 0x81b9) FAIL("unexpected QCA patch %x", v.patch);
    qcaDownload("/private/var/ngpu/fw/q8b11/rampatch_usb_00130201.bin", 162300, 40);
    qcaControl(0xc0, 9, &v, sizeof v);
    if (v.patch != 0x81b9) FAIL("QCA patch did not load: %x", v.patch);
  }
  // Only the GF variant without a board-specific NVM has been identified on this module.
  if (v.ram != 0x400c1211 || ((v.flags >> 8) == 0x80 && (v.chip || v.platform)))
    FAIL("unsupported QCA RAM %x, board %02x%02x", v.ram, v.chip, v.platform);
  if (!(status & 0x40)) {
    qcaDownload("/private/var/ngpu/fw/q8b11/nvm_usb_00130201_gf.bin", 6523, 4);
    usleep(100000);   // WCN6855 resets after applying the NVM.
  }
  qcaControl(0xc0, 5, &status, 1);
  if ((status & 0xc0) != 0xc0) FAIL("QCA not ready: %02x", status);
  snprintf(ready->firmware, sizeof ready->firmware, "WCN6855 2.1 %04x", v.patch);
}

static io_service_t findUSB(int id, int number)
{
  CFMutableDictionaryRef match = IOServiceMatching(number < 0 ? "IOUSBHostDevice" : "IOUSBHostInterface");
  const int values[] = {0x0489, id, number, 1};
  const CFStringRef keys[] = {CFSTR("idVendor"), CFSTR("idProduct"), CFSTR("bInterfaceNumber"), CFSTR("bConfigurationValue")};
  for (int k = 0; k < (number < 0 ? 2 : 4); ++k) {
    CFNumberRef value = CFNumberCreate(NULL, kCFNumberIntType, &values[k]);
    CFDictionarySetValue(match, keys[k], value);
    CFRelease(value);
  }
  return IOServiceGetMatchingService(kIOMainPortDefault, match);
}

// The WCN6855 enumerates as a wireless controller without interface children on 26C91.
static void configureQualcomm(io_service_t service)
{
  IOCFPlugInInterface **plugin = NULL;
  IOUSBDeviceInterface **device = NULL;
  SInt32 score;
  IOReturn error = IOCreatePlugInInterfaceForService(service, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plugin, &score);
  IOObjectRelease(service);
  if (error || !plugin) FAIL("QCA USB device access: %x", error);
  (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID), (void **)&device);
  (*plugin)->Release(plugin);
  if (!device) FAIL("QCA USB device interface missing");
  error = (*device)->USBDeviceOpen(device);
  if (!error) {
    UInt8 config = 0;
    error = (*device)->GetConfiguration(device, &config);
    if (!error && !config) error = (*device)->SetConfiguration(device, 1);
    (*device)->USBDeviceClose(device);
  }
  (*device)->Release(device);
  if (error) fprintf(stderr, "QCA USB configuration: %x\n", error);
}

static IOUSBInterfaceInterface650 **openInterface(int number)
{
  IOUSBInterfaceInterface650 **interface = NULL;
  io_service_t service = 0;
  for (int i = 0; !service; ++i) {
    if (product) service = findUSB(product, number);
    else if ((service = findUSB(MT7922, number))) product = MT7922;
    else if ((service = findUSB(NFA765, number))) product = NFA765;
    else {
      io_service_t device = findUSB(NFA765, -1);
      if (device) configureQualcomm(device);
    }
    if (!service) sleep(i < 10 ? 1 : 10);        // there may be no module at all
  }
  IOCFPlugInInterface **plugin;
  SInt32 score;
  if (IOCreatePlugInInterfaceForService(service, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plugin, &score) || !plugin) FAIL("USB: no access to the interface");
  (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID650), (void **)&interface);
  (*plugin)->Release(plugin);
  IOObjectRelease(service);
  const IOReturn error = interface ? (*interface)->USBInterfaceOpen(interface) : kIOReturnError;
  if (error) FAIL("USB: interface %d did not open: %x", number, error);
  return interface;
}
static void openDevice(void)
{
  interface = openInterface(0);
  voice = openInterface(1);
  uint8_t count = 0;
  (*interface)->GetNumEndpoints(interface, &count);
  for (uint8_t i = 1; i <= count; ++i) {
    uint8_t direction, number, type, interval;
    uint16_t size;
    if ((*interface)->GetPipeProperties(interface, i, &direction, &number, &type, &size, &interval)) continue;
    if (!size || (type != kUSBBulk && !(type == kUSBInterrupt && direction == kUSBIn))) continue;
    int slot = type == kUSBInterrupt ? kEvent : direction == kUSBIn ? kIn : kOut;
    if (!pipes[slot]) { pipes[slot] = i; packetSize[slot] = size; }
  }
  if (!pipes[kEvent] || !pipes[kIn] || !pipes[kOut]) FAIL("USB: pipes missing");
}

// Fills b (its first byte is reserved for the H4 type) up to a whole packet and returns its length. A USB transfer ends only with a short
// packet, so reads must be endpoint-sized and the excess is left for the next packet.
static uint32_t readPacket(int pipe, uint8_t *b, uint32_t *have, uint32_t used, uint32_t room)
{
  if (used) memmove(b + 1, b + used, *have -= used - 1);
  for (;;) {
    const uint32_t head = pipe == kEvent ? 2 : 4, size = *have < head ? UINT32_MAX : head + (pipe == kEvent ? b[2] : b[3] | b[4] << 8);
    if (*have >= size) { b[0] = pipe == kEvent ? 4 : 2; return 1 + size; }
    uint32_t bytes = packetSize[pipe];
    if (1 + *have + bytes > room) FAIL("USB: packet longer than allowed");
    const IOReturn error = (*interface)->ReadPipe(interface, pipes[pipe], b + 1 + *have, &bytes);
    if (error) FAIL("USB: input %d: %x", pipe, error);
    *have += bytes;
  }
}

// ---- Voice: SCO packets travel over the isochronous pipes of interface 1, one portion per millisecond ----
enum { kFrames = 8, kBatches = 4 };
struct batch { IOUSBIsocFrame frames[kFrames]; uint8_t data[kFrames * 64]; };
static struct batch input[kBatches], output[kBatches];
static CFRunLoopRef voiceLoop;
static uint8_t voiceIn, voiceOut, inbound[1 + 3 + 255], outbound[3 + 255];
static uint16_t voiceSize, voiceHandle;                       // portion size; connection
static uint32_t voiceBlock, inboundBytes, outboundBytes, outboundSent;   // audio bytes in a packet
static uint64_t nextIn, nextOut;                              // frame numbers of USB
static int voiceBusy;                                         // transfers in flight
static bool voiceOn;
static uint8_t sound[4096];                                   // from bluetoothd to the headset
static uint32_t soundHead, soundBytes;
static pthread_mutex_t soundLock = PTHREAD_MUTEX_INITIALIZER;

static void receiveVoice(const uint8_t *from, uint32_t bytes)
{
  if (!inboundBytes && bytes >= 2 && ((from[0] | from[1] << 8) & 0xfff) != voiceHandle) return;   // middle of a packet: wait for a start
  while (bytes--) {
    inbound[1 + inboundBytes++] = *from++;
    if (inboundBytes < 3 || inboundBytes < 3u + inbound[3]) continue;
    inbound[0] = 3;
    if (write(control, inbound, 1 + inboundBytes) < 0) exit(1);
    inboundBytes = 0;
  }
}
static uint32_t sendVoice(uint8_t *to)
{
  if (outboundSent == outboundBytes) {
    outbound[0] = voiceHandle & 0xff; outbound[1] = voiceHandle >> 8; outbound[2] = voiceBlock;
    memset(outbound + 3, 0, voiceBlock);                      // USB does not accept empty transfers: without audio, send silence
    pthread_mutex_lock(&soundLock);
    if (soundBytes >= voiceBlock) {
      for (uint32_t i = 0; i < voiceBlock; ++i) outbound[3 + i] = sound[(soundHead + i) % sizeof sound];
      soundHead = (soundHead + voiceBlock) % sizeof sound; soundBytes -= voiceBlock;
    }
    pthread_mutex_unlock(&soundLock);
    outboundBytes = 3 + voiceBlock; outboundSent = 0;
  }
  const uint32_t left = outboundBytes - outboundSent, bytes = left < voiceSize ? left : voiceSize;
  memcpy(to, outbound + outboundSent, bytes);
  outboundSent += bytes;
  return bytes;
}
static void voiceDone(void *which, IOReturn result, void *unused);
static void submit(struct batch *b)
{
  const bool in = b < input + kBatches && b >= input;
  uint64_t *next = in ? &nextIn : &nextOut, now = 0;
  AbsoluteTime time;
  (*voice)->GetBusFrameNumber(voice, &now, &time);
  if (*next < now + 2) *next = now + 4;                       // start or late
  uint32_t at = 0;
  for (int i = 0; i < kFrames; ++i) {
    const uint32_t bytes = in ? voiceSize : sendVoice(b->data + at);
    b->frames[i] = (IOUSBIsocFrame){0, bytes, 0};
    at += bytes;
  }
  const IOReturn error = in ? (*voice)->ReadIsochPipeAsync(voice, voiceIn, b->data, *next, kFrames, b->frames, voiceDone, b)
                            : (*voice)->WriteIsochPipeAsync(voice, voiceOut, b->data, *next, kFrames, b->frames, voiceDone, b);
  *next += kFrames;
  if (error) { fprintf(stderr, "voice: transfer: %x\n", error); voiceOn = false; } else ++voiceBusy;
}
static void voiceDone(void *which, IOReturn result, void *unused)
{
  struct batch *b = which;
  (void)result; (void)unused;
  --voiceBusy;
  if (voiceOn && b >= input && b < input + kBatches)
    for (int i = 0, at = 0; i < kFrames; at += b->frames[i++].frReqCount) receiveVoice(b->data + at, b->frames[i].frActCount);
  if (voiceOn) submit(b);
}
// Interface settings as in btusb.c: CVSD - 2 (17 bytes per millisecond), transparent mSBC data - 6 (63 bytes) or 1 (9 bytes).
static void startVoice(uint16_t handle, bool transparent)
{
  int setting = transparent ? 6 : 2;
  IOReturn error = (*voice)->SetAlternateInterface(voice, setting);
  if (error && transparent) error = (*voice)->SetAlternateInterface(voice, setting = 1);
  uint8_t count = 0;
  (*voice)->GetNumEndpoints(voice, &count);
  voiceIn = voiceOut = 0;
  for (uint8_t i = 1; i <= count; ++i) {
    uint8_t direction, number, type, interval;
    uint16_t size;
    if ((*voice)->GetPipeProperties(voice, i, &direction, &number, &type, &size, &interval) || type != kUSBIsoc) continue;
    if (direction == kUSBIn) voiceIn = i; else voiceOut = i;
    voiceSize = size;
  }
  fprintf(stderr, "voice: connection %x, setting %d, portion %u, %x\n", handle, setting, voiceSize, error);
  if (error || !voiceIn || !voiceOut || !voiceSize || voiceSize > 64) return;
  voiceHandle = handle;
  voiceBlock = voiceSize * 3 - 3 > 60 ? 60 : voiceSize * 3 - 3;
  inboundBytes = outboundBytes = outboundSent = 0;
  nextIn = nextOut = 0;
  pthread_mutex_lock(&soundLock);
  soundBytes = 0;
  pthread_mutex_unlock(&soundLock);
  voiceOn = true;
  for (int i = 0; i < kBatches; ++i) { submit(input + i); submit(output + i); }
}
static void stopVoice(void)
{
  if (!voiceHandle) return;
  voiceOn = false;
  voiceHandle = 0;
  while (voiceBusy > 0 && CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true) == kCFRunLoopRunHandledSource) {}
  (*voice)->SetAlternateInterface(voice, 0);
}
static void *voiceThread(void *unused)
{
  CFRunLoopSourceRef source = NULL;
  if ((*voice)->CreateInterfaceAsyncEventSource(voice, &source)) FAIL("USB: no voice events");
  CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);
  voiceLoop = CFRunLoopGetCurrent();
  for (;;) CFRunLoopRun();
  return unused;
}
static void voiceEvent(const uint8_t *e)                      // e: code, length, parameters
{
  if (!voiceLoop || e[2]) return;
  const uint16_t handle = (e[3] | e[4] << 8) & 0xfff;
  const bool transparent = e[18] == 3;
  if (e[0] == 0x2c) CFRunLoopPerformBlock(voiceLoop, kCFRunLoopDefaultMode, ^{ stopVoice(); startVoice(handle, transparent); });
  else if (e[0] == 5) CFRunLoopPerformBlock(voiceLoop, kCFRunLoopDefaultMode, ^{ if (handle == voiceHandle) stopVoice(); });
  else return;
  CFRunLoopWakeUp(voiceLoop);
}

static uint8_t event[1024];
static uint32_t eventBytes;
static void *events(void *unused)
{
  for (uint32_t n = 0;;) {
    n = readPacket(kEvent, event, &eventBytes, n, sizeof event);
    if (event[1] == 0xe4) continue;                           // boot loader replies
    voiceEvent(event + 1);
    // After an LE connection Apple's radio negotiates packet length and 2M speed by itself, and bluetoothd waits for both events.
    // MT7922 needs commands; bluetoothd does not expect replies to them.
    static int length, phy;
    const uint8_t *e = event + 1;
    if (e[0] == 0x3e && e[2] == 4 && !e[3]) {                 // features of the other side
      if (e[6] & 0x20) { ++length; command(0x2022, (uint8_t[]){e[4], e[5], 251, 0, 2120 & 255, 2120 >> 8}, 6); }
      if (e[7] & 1) { ++phy; command(0x2032, (uint8_t[]){e[4], e[5], 0, 2, 2, 0, 0}, 7); }
    }
    if (length && e[0] == 0x0e && e[3] == 0x22 && e[4] == 0x20) { --length; continue; }
    if (phy && e[0] == 0x0f && e[4] == 0x32 && e[5] == 0x20) { --phy; continue; }
    if (write(control, event, n) < 0) exit(1);
  }
  return unused;
}
static void *data(void *unused)
{
  static uint8_t b[4096];
  for (uint32_t have = 0, n = 0;;) {
    n = readPacket(kIn, b, &have, n, sizeof b);
    if (write(control, b, n) < 0) exit(1);
  }
  return unused;
}

int main(void)
{
  struct ready ready = {0};
  static uint8_t b[8192];
  setlinebuf(stderr);
  openDevice();
  if (product == NFA765) loadQualcomm(&ready);
  else loadFirmware(&ready);
  command(0x1009, NULL, 0);                      // the module's own address
  uint32_t used = 0;
  do used = readPacket(kEvent, event, &eventBytes, used, sizeof event); while (event[1] != 0x0e || event[4] != 0x09 || event[5] != 0x10);
  for (int i = 0; i < 6; ++i) ready.address[i] = event[12 - i];
  eventBytes = 0;
  fprintf(stderr, "%s, address %02x:%02x:%02x:%02x:%02x:%02x\n", ready.firmware, ready.address[0], ready.address[1], ready.address[2], ready.address[3], ready.address[4], ready.address[5]);

  struct ctl_info info = {0, "dev.q8b.bluetooth"};
  control = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
  if (control < 0 || ioctl(control, CTLIOCGINFO, &info)) FAIL("the kernel has no bridge");
  struct sockaddr_ctl address = {sizeof address, AF_SYSTEM, AF_SYS_CONTROL, info.ctl_id, 0, {0}};
  if (connect(control, (struct sockaddr *)&address, sizeof address)) FAIL("the bridge is busy");
  if (setsockopt(control, SYSPROTO_CONTROL, 1, &ready, sizeof ready)) FAIL("the bridge refused");
  pthread_t thread;
  pthread_create(&thread, NULL, voiceThread, NULL);
  pthread_create(&thread, NULL, events, NULL);
  pthread_create(&thread, NULL, data, NULL);
  // bluetoothd sends an H4 stream: split it into packets.
  for (size_t have = 0;;) {
    const ssize_t bytes = read(control, b + have, sizeof b - have);
    if (bytes <= 0) FAIL("the bridge is closed");
    have += bytes;
    for (size_t at = 0;; ) {
      const uint8_t *p = b + at;
      const size_t left = have - at, head = left && p[0] == 2 ? 5 : 4;
      const size_t total = left < head ? SIZE_MAX : p[0] == 2 ? 5u + (p[3] | p[4] << 8) : 4u + p[3];
      if (left && (p[0] < 1 || p[0] > 3)) FAIL("bluetoothd sent a packet of type %02x", p[0]);
      if (total > left) { memmove(b, p, left); have = left; if (left == sizeof b) FAIL("packet too long"); break; }
      // Scan without the filter of duplicates: MediaTek reports a neighbour once, and macOS takes it for gone in 30 s, AirDrop with it.
      if (product == MT7922 && p[0] == 1 && p[3] >= 2 && p[2] == 0x20 && (p[1] == 0x0c || p[1] == 0x42)) b[at + 5] = 0;
      if (p[0] == 1) command(p[1] | p[2] << 8, p + 4, p[3]);
      else if (p[0] == 2) { const IOReturn error = (*interface)->WritePipe(interface, pipes[kOut], (void *)(p + 1), (uint32_t)total - 1); if (error) FAIL("USB: output: %x", error); }
      else {
        pthread_mutex_lock(&soundLock);
        for (uint32_t i = 0; i < p[3] && soundBytes < sizeof sound; ++i) sound[(soundHead + soundBytes++) % sizeof sound] = p[4 + i];
        pthread_mutex_unlock(&soundLock);
      }
      at += total;
    }
  }
}
