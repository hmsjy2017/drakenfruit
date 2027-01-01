// SPDX-License-Identifier: GPL-2.0-only
// What the decoder and the encoder share: a connection to the kernel driver, HFI messages (values from drm/iris of Linux 7.0) and memory for the video core.
#pragma once
#include <CoreMedia/CoreMedia.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <VideoToolbox/VideoToolbox.h>
#include <os/log.h>
#include <ptrauth.h>
#include <pthread.h>
#include <sys/mman.h>
#include "DragonVideoAbi.h"

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
// The services of VideoToolbox are arm64e: they check the signature of every pointer in the class tables. The numbers are those of their calls.
#if __has_feature(ptrauth_calls)
#define CODE(n) __ptrauth(ptrauth_key_asia, 1, n)
#define DATA(n) __ptrauth(ptrauth_key_asda, 1, n)
#else
#define CODE(n)
#define DATA(n)
#endif
typedef struct {
  size_t version, size;
  Boolean (*CODE(0x201c) equal)(CMBaseObjectRef, CMBaseObjectRef); OSStatus (*CODE(0x3af8) invalidate)(CMBaseObjectRef); void (*CODE(0x5680) finalize)(CMBaseObjectRef); CFStringRef (*CODE(0xf18e) describe)(CMBaseObjectRef);
  OSStatus (*CODE(0x9725) copy)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *); OSStatus (*CODE(0x2724) set)(CMBaseObjectRef, CFStringRef, CFTypeRef); void *more[2];
} BaseClass;
OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *, const void *, CMBaseObjectRef *);
void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);

#define LOG(...) os_log_error(OS_LOG_DEFAULT, "DragonVideo: " __VA_ARGS__)
#define UPTO(x, a) (((x) + (a) - 1) / (a) * (a))
#define UP(x, a) (((x) + (a) - 1) / (a))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))

enum {kStart = 0x1000005, kStop, kDrain, kResume, kBuffer, kSubscribe = 0x100000b, kChange};
enum {kCodec = 0x3000100, kFormat, kResolution = 0x3000103, kStride, kCrop, kProfile = 0x3000107, kLevel, kTier, kStage, kPipe, kDepth = 0x300010f,
  kCodedFrames = 0x3000120, kHostCount = 0x3000123, kMinCount, kOrderCount = 0x3000128, kColors = 0x3000155, kDecodeOrder = 0x300015b, kPicture = 0x3000162,
  kDefaultHeader = 0x3000168, kFromRap, kNoOutput, kComvCount = 0x3000193, kCorrupt = 0x6000002, kOverflow = 0x6000004};
enum {kInput = 1, kOutput, kDpb = 6, kBin, kLine, kComv = 0xa, kNonComv, kPersist};
enum {kNonSecure = 0x200, kRelease = 1};

typedef struct {uint32_t type, index; void *memory; uint32_t bytes, iova; bool busy;} Memory;
typedef struct {                                           // the first member of a session
  io_connect_t port;
  pthread_t thread;
  pthread_mutex_t lock;
  pthread_cond_t changed;
  uint32_t packet;
  bool closing, failed;
} Link;

static void fail(void *link)
{
  Link *d = link;
  d->failed = true;
  pthread_cond_broadcast(&d->changed);
}
static void message(void *link, uint32_t type, uint32_t flags, uint32_t port, uint32_t kind, const uint32_t *value, uint32_t count)
{
  Link *d = link;
  uint32_t m[48] = {64 + count * 4, 0, d->packet, 0, 0, 0, 0, 1, 32 + count * 4, type, flags, kind, port, d->packet};
  ++d->packet;
  memcpy(m + 16, value, count * 4);
  const kern_return_t status = d->failed ? 0 : IOConnectCallStructMethod(d->port, DragonVideoSend, m, m[0], NULL, NULL);
  if (status) {LOG("message %x not sent: %x", type, status); fail(d);}
}
static void property(void *link, uint32_t type, uint32_t port, uint32_t kind, uint32_t value) {message(link, type, 0, port, kind, &value, 1);}
static void buffer(void *link, uint32_t port, uint32_t type, uint32_t index, uint32_t address, uint32_t bytes, uint32_t data, uint64_t time, uint32_t flags)
{
  Link *d = link;
  const uint32_t b[16] = {type, index, address, 0, 0, bytes, 0, data, (uint32_t)time, (uint32_t)(time >> 32), flags | kNonSecure};
  message(d, kBuffer, flags & kRelease ? 3 : 1, port, 5, b, 16);
}
static uint32_t map(void *link, void *memory, uint64_t bytes)
{
  Link *d = link;
  const uint64_t in[2] = {(uint64_t)memory, bytes};
  uint64_t out = 0;
  uint32_t count = 1;
  const kern_return_t status = IOConnectCallScalarMethod(d->port, DragonVideoMap, in, 2, &out, &count);
  if (status) {LOG("%llu bytes not mapped: %x", bytes, status); fail(d);}
  return (uint32_t)out;
}
static void unmap(void *link, uint32_t iova)
{
  Link *d = link;
  const uint64_t in = iova;
  if (iova) IOConnectCallScalarMethod(d->port, DragonVideoUnmap, &in, 1, NULL, NULL);
}
static bool allocate(void *link, Memory *m, uint32_t bytes)
{
  Link *d = link;
  bytes = UPTO(bytes, 16384);
  void *memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  if (memory == MAP_FAILED) {fail(d); return false;}
  m->memory = memory; m->bytes = bytes;
  m->iova = map(d, memory, bytes);
  return m->iova != 0;
}
static bool answer(void *link, unsigned milliseconds)
{
  Link *d = link;
  const struct timespec t = {milliseconds / 1000, milliseconds % 1000 * 1000000};
  return !pthread_cond_timedwait_relative_np(&d->changed, &d->lock, &t);
}
static size_t planeOffset(IOSurfaceRef s, unsigned plane) {return (size_t)((uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, plane) - (uint8_t *)IOSurfaceGetBaseAddress(s));}
static void number(CFMutableDictionaryRef to, CFStringRef key, int32_t value)
{
  CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);
  CFDictionarySetValue(to, key, n);
  CFRelease(n);
}
