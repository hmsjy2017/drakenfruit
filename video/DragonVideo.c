// SPDX-License-Identifier: GPL-2.0-only
// VideoToolbox plug-in of the hardware decoder: H.264, HEVC and VP9. One instance is one session of the decoder: it writes the HFI messages
// (order and values come from drm/iris of Linux 7.0 on this same board), gives the decoder its working memory and lets it write frames straight into
// the IOSurface of the caller. The kernel driver (device/package/DragonVideo.cpp) passes the messages on.
#include <CoreMedia/CoreMedia.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <VideoToolbox/VideoToolbox.h>
#include <os/log.h>
#include <ptrauth.h>
#include <pthread.h>
#include <sys/mman.h>
#include "DragonVideoAbi.h"

// ---- interface of VideoToolbox decoders, as in WebKit's VTVideoDecoder (CoreMediaSPI.h) ----
typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;
// VTDecoderXPCService is arm64e: it checks the signature of every pointer in the class tables. The numbers are those of its calls.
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
typedef struct {
  size_t version;
  OSStatus (*CODE(0x7be9) start)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
  OSStatus (*CODE(0xaf83) decode)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
  OSStatus (*CODE(0x50eb) properties)(VTVideoDecoderRef, CFDictionaryRef *);
  void *more1[2];
  Boolean (*CODE(0x3f3c) accepts)(VTVideoDecoderRef, CMVideoFormatDescriptionRef);
  OSStatus (*CODE(0xbfc3) finish)(VTVideoDecoderRef);
  void *more[3];
} DecoderClass;
typedef struct {const void *reserved, *DATA(0xb911) base, *DATA(0x2356) decoder;} Class;
const void *VTVideoDecoderGetClassID(void);
OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *, const void *, CMBaseObjectRef *);
void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession, CFDictionaryRef);
CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession);
OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);

#define LOG(...) os_log_error(OS_LOG_DEFAULT, "DragonVideo: " __VA_ARGS__)
#define UPTO(x, a) (((x) + (a) - 1) / (a) * (a))
#define UP(x, a) (((x) + (a) - 1) / (a))
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))

enum {kStart = 0x1000005, kStop, kDrain, kResume, kBuffer, kSubscribe = 0x100000b, kChange,
  kCodec = 0x3000100, kFormat, kResolution = 0x3000103, kStride, kCrop, kProfile = 0x3000107, kLevel, kTier, kStage, kPipe, kDepth = 0x300010f,
  kCodedFrames = 0x3000120, kHostCount = 0x3000123, kMinCount, kOrderCount = 0x3000128, kColors = 0x3000155, kDecodeOrder = 0x300015b, kPicture = 0x3000162,
  kDefaultHeader = 0x3000168, kFromRap, kNoOutput, kComvCount = 0x3000193, kCorrupt = 0x6000002, kOverflow = 0x6000004};
enum {kInput = 1, kOutput, kDpb = 6, kBin, kLine, kComv = 0xa, kNonComv, kPersist};
enum {kAvc = 1, kHevc = 3, kVp9 = 5};
enum {kInputs = 6, kOutputs = 32, kSurfaces = 40, kWorking = 48, kFrames = 64};
enum {kNonSecure = 0x200, kRelease = 1, kLast = 0x10000000, kChangeLast = 0x20000000};

typedef struct {uint32_t type, index; void *memory; uint32_t bytes, iova; bool busy;} Memory;
typedef struct {IOSurfaceRef surface; uint32_t iova; uint64_t used;} Surface;
typedef struct {CVPixelBufferRef buffer; uint32_t address, bytes; bool busy;} Output;
typedef struct {VTVideoDecoderFrame frame; uint64_t time; bool hidden, used;} Frame;
typedef struct {
  VTVideoDecoderSession session;
  CMVideoFormatDescriptionRef format;
  io_connect_t port;
  pthread_t thread;
  pthread_mutex_t lock;
  pthread_cond_t changed;
  dispatch_queue_t queue;
  bool running, closing, failed, outputs, stopping, waiting;     // waiting: the last frame of the old format is still to come
  uint32_t codec, width, height, depth, codedWidth, codedHeight, minimum, packet;
  uint32_t settings[10], stride, scanline;
  Memory inputs[kInputs], working[kWorking];
  Surface surfaces[kSurfaces];
  Output output[kOutputs];
  Frame frames[kFrames];
  uint64_t time, uses;
  uint8_t *headers; size_t headersBytes; uint32_t prefix; bool sendHeaders;
} Decoder;

// ---- sizes of the working memory (iris_vpu_buffer.c), for four pipes ----
static uint32_t lineOutput(uint32_t w, uint32_t h)
{
  const uint32_t top = MAX2(UPTO(UPTO(w, 32) / 32 * 256, 256) + 31 * 256, 32 * UPTO(h, 8)), left = UPTO(UPTO(h, 8) / 2 * 64, 32);
  return 2 * top + 2 * left;
}
static uint32_t sizeOf(const Decoder *d, uint32_t type)
{
  uint32_t w = d->codedWidth, h = d->codedHeight;
  if (d->codec == kHevc) {w = UPTO(w, 32); h = UPTO(h, 32);}
  const uint32_t mbw = UP(w, 16), mbh = UP(h, 16), lcuw = UP(w, 64), lcuh = UP(h, 64), qp = UPTO(lcuw * lcuh * 128, 256);
  const uint32_t yuv = MAX2(1280u * 736, mbw * mbh * 256) * 3 / 2;
  if (type == kBin) return d->codec == kAvc ? UPTO(yuv / 4, 256) * 4 + UPTO(yuv * 3 / 4, 256) * 4 : d->codec == kHevc ? 2 * (UPTO(yuv * 2 / 4, 256) * 4) :
    (UPTO(yuv / 2 * 2 / 4, 256) + UPTO(yuv * 3 / 2 * 2 / 4, 256)) * 4;
  if (type == kPersist) {
    if (d->codec == kAvc) return UPTO(512 * 288 + 3328 * 66 + 32 * 4096, 256);
    if (d->codec == kHevc) return UPTO(1024 * 100 + 48 * 3072 + 4097 * 4 + 32 * 4096, 256);
    return UPTO(36 * 3840, 256) + UPTO(128 * 68 * 1024, 256) + 256 + UPTO(384, 256) + UPTO(32 * 512, 256) + UPTO(32 * 6144, 256) + 4096;
  }
  if (type == kComv) {
    if (d->codec == kVp9) return 0;
    if (d->codec == kHevc) return UPTO(mbw * mbh * 256, 512) * d->minimum + 512;
    const uint32_t rows = (mbh + 1) / 2, zero = UPTO(UPTO(UPTO(mbw * 4, 16) * rows, 64) * 2, 512), motion = UPTO(UPTO(mbw * 128 * rows, 64) * 2, 512);
    return (motion + zero + 512) * d->minimum + 512;
  }
  if (type == kNonComv) {
    if (d->codec == kVp9) return 0;
    if (d->codec == kAvc) {
      const uint32_t slices = MIN2(UPTO(h, 32) / 16 * 48, 1800);
      return UPTO(slices * 128, 256) + UPTO(MIN2(slices * 512, 1u << 20), 256) + 32 * 2048;
    }
    const uint32_t blocks = lcuw * 4 * lcuh * 4, slices = MIN2(UPTO(blocks * 32, 256), 3601);
    return UPTO(UPTO(2 * slices * 64, 256) + UPTO(MIN2(2 * UPTO(slices, 4) * 256, 1u << 20), 256) + UPTO(32 * 20 * 22 * 4, 256) + UPTO(4 * blocks, 256) + 32 * 2048 + 4096, 256);
  }
  if (type == kLine) {
    uint32_t size;
    if (d->codec == kAvc)
      size = UPTO(640 * mbw * 16 * 3, 256) + UPTO(64 * mbw, 256) + UPTO(64 * mbh, 256) * 4 + UPTO(16 * mbw, 256) + UPTO(16 * mbh, 256) * 4 + UPTO(384 * mbw, 256) +
        UPTO(mbw * 128, 256) + UPTO(mbh * 16 * 32, 256) * 2 + qp;
    else if (d->codec == kHevc)
      size = UPTO(640 * (lcuw * 64 + 8) * 2, 256) + UPTO(64 * lcuw * 4, 256) + UPTO(64 * lcuh * 4, 256) * 4 + UPTO((h + 63) / 8 * 16, 256) * 4 + UPTO(128 * mbw, 256) +
        UPTO(384 * mbw, 256) + UPTO(lcuw * 128, 256) + UPTO(lcuh * 128, 256) * 4 + UPTO(mbh * 16 * 32, 256) * 4 + qp;
    else
      size = UPTO(mbh * 64, 256) * 4 + UPTO(mbh * 16, 256) * 4 + UPTO(lcuw * 512 + 256, 256) + UPTO((lcuw * 64 + 8) * 20, 256) + 2 * UPTO(UPTO(h, 8) / 2 * 64, 256) + UPTO(mbw * 64, 256) +
        UPTO(lcuw * 176, 256) + UPTO((lcuw * 64 + 8) * 20, 256) + qp;
    return d->codec == kVp9 ? size + lineOutput(w, h) + 4096 : UPTO(size + lineOutput(w, h), 256);
  }
  // Reference frames, compressed.
  w = d->codedWidth; h = UPTO(d->codedHeight, 32);
  if (d->depth == 8) {
    w = UPTO(w, 128);
    const uint32_t meta = UPTO(UPTO(UP(w, 32), 64) * UPTO(UP(h, 8), 16), 4096) + UPTO(UPTO(UP(w / 2, 16), 64) * UPTO(UP(h / 2, 8), 16), 4096);
    return UPTO(meta + UPTO(w * h, 4096) + UPTO(w * UPTO(h / 2, 32), 4096) + MAX2(16384, w * 48), 4096);
  }
  const uint32_t stride = UPTO(UPTO(w, 192) * 4 / 3, 256);
  return UPTO(UPTO(UP(w, 48), 64) * UPTO(UP(h, 4), 16), 4096) + UPTO(stride * h, 4096) + UPTO(UPTO(UP(w / 2, 24), 64) * UPTO(UP(h / 2, 4), 16), 4096) + UPTO(stride * h / 2, 4096);
}

// ---- messages ----
static void fail(Decoder *d)
{
  d->failed = true;
  pthread_cond_broadcast(&d->changed);
}
static void message(Decoder *d, uint32_t type, uint32_t flags, uint32_t port, uint32_t kind, const uint32_t *value, uint32_t count)
{
  uint32_t m[48] = {64 + count * 4, 0, d->packet, 0, 0, 0, 0, 1, 32 + count * 4, type, flags, kind, port, d->packet};
  ++d->packet;
  memcpy(m + 16, value, count * 4);
  const kern_return_t status = d->failed ? 0 : IOConnectCallStructMethod(d->port, DragonVideoSend, m, m[0], NULL, NULL);
  if (status) {LOG("message %x not sent: %x", type, status); fail(d);}
}
static void property(Decoder *d, uint32_t type, uint32_t port, uint32_t kind, uint32_t value) {message(d, type, 0, port, kind, &value, 1);}
static void buffer(Decoder *d, uint32_t port, uint32_t type, uint32_t index, uint32_t address, uint32_t bytes, uint32_t data, uint64_t time, uint32_t flags)
{
  const uint32_t b[16] = {type, index, address, 0, 0, bytes, 0, data, (uint32_t)time, (uint32_t)(time >> 32), flags | kNonSecure};
  message(d, kBuffer, flags & kRelease ? 3 : 1, port, 5, b, 16);
}
static uint32_t map(Decoder *d, void *memory, uint64_t bytes)
{
  const uint64_t in[2] = {(uint64_t)memory, bytes};
  uint64_t out = 0;
  uint32_t count = 1;
  const kern_return_t status = IOConnectCallScalarMethod(d->port, DragonVideoMap, in, 2, &out, &count);
  if (status) {LOG("%llu bytes not mapped: %x", bytes, status); fail(d);}
  return (uint32_t)out;
}
static void unmap(Decoder *d, uint32_t iova)
{
  const uint64_t in = iova;
  if (iova) IOConnectCallScalarMethod(d->port, DragonVideoUnmap, &in, 1, NULL, NULL);
}
static void drop(Decoder *d, Memory *m)
{
  unmap(d, m->iova);
  if (m->memory) munmap(m->memory, m->bytes);
  *m = (Memory){0};
}
static bool allocate(Decoder *d, Memory *m, uint32_t bytes)
{
  bytes = UPTO(bytes, 16384);
  void *memory = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  if (memory == MAP_FAILED) {fail(d); return false;}
  m->memory = memory; m->bytes = bytes;
  m->iova = map(d, memory, bytes);
  return m->iova != 0;
}
static void work(Decoder *d, uint32_t type, uint32_t index)
{
  const uint32_t bytes = sizeOf(d, type);
  Memory *m = d->working;
  while (m < d->working + kWorking && m->memory) ++m;
  if (!bytes) return;
  if (m == d->working + kWorking) return fail(d);
  if (!allocate(d, m, bytes)) return;
  m->type = type; m->index = index; m->busy = true;
  buffer(d, type == kPersist ? 0 : type == kDpb ? 2 : 1, type, index, m->iova, m->bytes, 0, 0, 0);
}
static void works(Decoder *d)
{
  work(d, kBin, 0);
  work(d, kComv, 0);
  work(d, kNonComv, 0);
  work(d, kLine, 0);
}
static void subscribe(Decoder *d, uint32_t port)
{
  static const uint32_t avc[] = {1, kDecodeOrder, kResolution, kCrop, kDepth, kCodedFrames, kMinCount, kOrderCount, kProfile, kLevel, kColors},
    hevc[] = {1, kDecodeOrder, kResolution, kCrop, kDepth, kMinCount, kProfile, kLevel, kTier, kColors}, vp9[] = {1, kDecodeOrder, kResolution, kCrop, kDepth, kMinCount, kProfile, kLevel};
  const uint32_t *list = d->codec == kAvc ? avc : d->codec == kHevc ? hevc : vp9, count = d->codec == kAvc ? 11 : d->codec == kHevc ? 10 : 8;
  message(d, kSubscribe, 3, port, 0xb, list, count);
  if (port == 2) for (uint32_t i = 2; i < count; ++i) {
    const uint32_t *s = d->settings, value[2] = {list[i] == kResolution ? s[0] : list[i] == kCrop ? s[1] : list[i] == kDepth ? s[3] : list[i] == kCodedFrames ? 1 : list[i] == kMinCount ? d->minimum :
      list[i] == kOrderCount ? s[4] : list[i] == kProfile ? s[5] : list[i] == kLevel ? s[6] : list[i] == kTier ? s[7] : s[8], s[2]};
    message(d, list[i], 0, port, list[i] == kCrop ? 0xd : 1, value, list[i] == kCrop ? 2 : 1);
  }
  const uint32_t each[2] = {2, port == 1 ? kNoOutput : kPicture};
  message(d, kSubscribe, 3, port, 0xb, each, 2);
  message(d, kStart, 3, port, 0, NULL, 0);
}

// ---- frames ----
static CVPixelBufferRef newFrame(Decoder *d)
{
  CVPixelBufferRef frame = NULL;
  CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(d->session);
  if (pool) CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &frame);
  if (!frame) {LOG("no memory for a frame"); fail(d);}
  return frame;
}
// Address of the frame for the decoder; surfaces of the pool return, so their mappings are kept.
static uint32_t addressOf(Decoder *d, IOSurfaceRef surface)
{
  Surface *s = NULL;
  for (unsigned i = 0; i < kSurfaces; ++i) {
    Surface *each = &d->surfaces[i];
    if (each->surface == surface) {each->used = ++d->uses; return each->iova;}
    bool busy = false;
    for (unsigned k = 0; k < kOutputs; ++k) busy |= d->output[k].busy && each->surface && CVPixelBufferGetIOSurface(d->output[k].buffer) == each->surface;
    if (!busy && (!s || each->used < s->used)) s = each;
  }
  if (!s) return 0;
  if (s->surface) {unmap(d, s->iova); CFRelease(s->surface);}
  *s = (Surface){(IOSurfaceRef)CFRetain(surface), map(d, IOSurfaceGetBaseAddress(surface), UPTO(IOSurfaceGetAllocSize(surface), 16384)), ++d->uses};
  return s->iova;
}
static size_t planeOffset(IOSurfaceRef s, unsigned plane) {return (size_t)((uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, plane) - (uint8_t *)IOSurfaceGetBaseAddress(s));}
static void feed(Decoder *d)                               // one free frame for every frame in the decoder
{
  if (!d->outputs || d->failed) return;
  unsigned want = 0, have = 0;
  for (unsigned i = 0; i < kFrames; ++i) want += d->frames[i].used;
  for (unsigned i = 0; i < kOutputs; ++i) have += d->output[i].busy;
  for (unsigned i = 0; i < kOutputs && have < want && !d->failed; ++i) {
    Output *o = &d->output[i];
    if (o->busy) continue;
    if (!o->buffer && !(o->buffer = newFrame(d))) return;
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(o->buffer);
    const uint32_t base = addressOf(d, surface);
    if (!base) return fail(d);
    o->address = base + (uint32_t)planeOffset(surface, 0);
    o->bytes = d->stride * d->scanline * 3 / 2;
    o->busy = true;
    ++have;
    buffer(d, 2, kOutput, i, o->address, o->bytes, 0, 0, 0);
  }
}
static void emit(Decoder *d, Frame *f, OSStatus status, CVPixelBufferRef picture)
{
  const VTVideoDecoderFrame frame = f->frame;
  const VTVideoDecoderSession session = d->session;
  const bool dropped = !picture || f->hidden;
  f->used = false;
  dispatch_async(d->queue, ^{
    VTDecoderSessionEmitDecodedFrame(session, frame, status, dropped && !status ? kVTDecodeInfo_FrameDropped : 0, dropped ? NULL : picture);
    if (picture) CFRelease(picture);
  });
}
static void picture(Decoder *d, const uint32_t *b, uint32_t type, bool corrupt)
{
  Output *o = b[1] < kOutputs && d->output[b[1]].busy ? &d->output[b[1]] : NULL;
  if (!o) return;
  o->busy = false;
  if (!b[7] || type & 0x40) return;                        // nothing to show; the frame is reused
  const uint64_t time = b[8] | (uint64_t)b[9] << 32;
  for (unsigned i = 0; i < kFrames; ++i) {                 // earlier ones gave no picture of their own
    Frame *f = &d->frames[i];
    if (f->used && f->time < time) emit(d, f, 0, NULL);
  }
  for (unsigned i = 0; i < kFrames; ++i) if (d->frames[i].used && d->frames[i].time == time) {
    emit(d, &d->frames[i], corrupt ? kVTVideoDecoderBadDataErr : 0, o->buffer);
    o->buffer = NULL;
    return;
  }
}

// The decoder has read the headers: now the size of everything is known.
static void configure(Decoder *d)
{
  d->waiting = false;
  if (d->outputs) {
    d->outputs = false; d->stopping = true;
    return message(d, kStop, 7, 2, 0, NULL, 0);            // goes on when this is answered
  }
  d->stopping = false;
  const uint32_t bytes = d->depth == 8 ? 1 : 2;
  CVPixelBufferRef frame = newFrame(d);
  if (!frame) return;
  IOSurfaceRef surface = CVPixelBufferGetIOSurface(frame);
  const size_t gap = planeOffset(surface, 1) - planeOffset(surface, 0);
  d->stride = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surface, 0);
  d->scanline = (uint32_t)(gap / d->stride);
  const bool fits = !(d->stride % (128 * bytes)) && !(gap % d->stride) && !(d->scanline % 32) && IOSurfaceGetBytesPerRowOfPlane(surface, 1) == d->stride &&
    d->stride >= d->codedWidth * bytes && d->scanline >= d->codedHeight && planeOffset(surface, 0) + gap * 3 / 2 <= IOSurfaceGetAllocSize(surface);
  if (!fits) LOG("layout of frames: stride %u, %zu between planes, %zu bytes for %ux%u", d->stride, gap, IOSurfaceGetAllocSize(surface), d->codedWidth, d->codedHeight);
  CFRelease(frame);
  if (!fits) return fail(d);
  property(d, kFormat, 2, 9, bytes == 1 ? 1 : 3);
  const uint32_t layout[2] = {d->stride / bytes << 16 | d->scanline, d->stride / bytes << 16 | d->scanline / 2};
  message(d, kStride, 0, 2, 0xd, layout, 2);
  for (Memory *m = d->working; m < d->working + kWorking; ++m) if (m->busy && m->type != kPersist) {
    m->busy = false;                                       // freed when the decoder gives it back
    buffer(d, m->type == kDpb ? 2 : 1, m->type, m->index, m->iova, m->bytes, 0, 0, kRelease);
  }
  works(d);
  property(d, kStage, 0, 1, 2);
  property(d, kPipe, 0, 1, 4);
  const uint32_t cause = kChange;
  message(d, kResume, 3, 1, 1, &cause, 1);
  subscribe(d, 2);
  for (uint32_t i = 0; i < d->minimum; ++i) work(d, kDpb, i);
  d->outputs = true;
  feed(d);
}
static void handle(Decoder *d, const uint32_t *m, uint32_t words)
{
  uint32_t at = 8, type = 0;
  bool corrupt = false, change = false;
  const uint32_t *ready = NULL;
  for (uint32_t i = 0; i < m[7] && at + 8 <= words; ++i) {
    const uint32_t *p = m + at, *v = p + 8, count = p[0] / 4 - 8;
    if (p[0] < 32 || p[0] / 4 > words - at) break;
    at += p[0] / 4;
    if (p[2] & 4 || p[1] >> 24 == 4) {LOG("error of the decoder: %x", p[1]); return fail(d);}
    if (p[1] == kCorrupt || p[1] == kOverflow) corrupt = true;
    if (p[1] == kPicture && count) type = v[0];
    if (p[1] == kChange) change = true;
    if (change && count) {
      uint32_t *s = d->settings;
      if (p[1] == kResolution) s[0] = v[0];
      if (p[1] == kCrop && count > 1) {s[1] = v[0]; s[2] = v[1];}
      if (p[1] == kDepth) s[3] = v[0];
      if (p[1] == kOrderCount) s[4] = v[0];
      if (p[1] == kProfile) s[5] = v[0];
      if (p[1] == kLevel) s[6] = v[0];
      if (p[1] == kTier) s[7] = v[0];
      if (p[1] == kColors) s[8] = v[0];
      if (p[1] == kMinCount) d->minimum = MIN2(v[0], 20);
      if (p[1] == kCodedFrames && !(v[0] & 1)) {LOG("interlaced video"); return fail(d);}
    }
    if (p[1] == kStop && p[4] == 2 && d->stopping) configure(d);
    if (p[1] != kBuffer || count < 16) continue;
    if (v[0] == kInput) {
      if (v[1] < kInputs) d->inputs[v[1]].busy = false;
    } else if (v[0] == kOutput) ready = v;
    else for (Memory *w = d->working; w < d->working + kWorking; ++w) if (w->memory && w->iova == v[2] && v[10] & kRelease) {
      w->busy = false;
      drop(d, w);
    }
  }
  if (ready) {
    picture(d, ready, type, corrupt);
    if (ready[10] & kChangeLast && d->waiting) configure(d);
  }
  if (change) {
    const uint32_t *s = d->settings, w = s[0] >> 16, h = s[0] & 0xffff;
    if (s[1] || (s[3] & 0xffff) != d->depth || w - (s[2] >> 16) != d->width || h - (s[2] & 0xffff) != d->height) {
      LOG("another format inside the video: %ux%u, crop %x %x, depth %x", w, h, s[1], s[2], s[3]);
      return fail(d);
    }
    d->codedWidth = w; d->codedHeight = h;
    if (d->outputs) d->waiting = true; else configure(d);
  }
  feed(d);
  pthread_cond_broadcast(&d->changed);
}
static void *receive(void *context)
{
  Decoder *d = context;
  pthread_setname_np("DragonVideo");
  for (bool more = true; more;) {
    uint32_t m[256];
    size_t bytes = sizeof m;
    const uint64_t wait = 200;
    const kern_return_t status = IOConnectCallMethod(d->port, DragonVideoReceive, &wait, 1, NULL, 0, NULL, NULL, m, &bytes);
    pthread_mutex_lock(&d->lock);
    if (!status && bytes >= 32) handle(d, m, (uint32_t)(bytes / 4));
    else if (status != kIOReturnTimeout && status != kIOReturnAborted && !d->closing) {LOG("the decoder stopped: %x", status); fail(d);}
    if (d->failed) for (unsigned i = 0; i < kFrames; ++i) if (d->frames[i].used) emit(d, &d->frames[i], kVTVideoDecoderMalfunctionErr, NULL);
    if (d->failed) pthread_cond_broadcast(&d->changed);
    more = !d->failed && !d->closing;
    pthread_mutex_unlock(&d->lock);
  }
  return NULL;
}

// ---- what the video is ----
typedef struct {const uint8_t *data; size_t bits, at;} Bits;
static uint32_t bits(Bits *b, unsigned n)
{
  uint32_t v = 0;
  for (; n--; ++b->at) v = v << 1 | (b->at < b->bits ? b->data[b->at / 8] >> (7 - b->at % 8) & 1 : 0);
  return v;
}
static uint32_t golomb(Bits *b)
{
  unsigned zeros = 0;
  while (zeros < 32 && b->at < b->bits && !bits(b, 1)) ++zeros;
  return zeros ? (1u << (zeros & 31)) - 1 + bits(b, zeros) : 0;
}
// Progressive 4:2:0 with 8 bits, and no cropping at the top and left: the rest is left to the system's own decoder.
static bool plainAvc(const uint8_t *nal, size_t bytes)
{
  uint8_t plain[256];
  size_t n = 0;
  for (size_t i = 1, zeros = 0; i < bytes && n < sizeof plain; ++i) {
    if (zeros >= 2 && nal[i] == 3) {zeros = 0; continue;}
    zeros = nal[i] ? 0 : zeros + 1;
    plain[n++] = nal[i];
  }
  Bits b = {plain, n * 8, 0};
  const uint32_t profile = bits(&b, 8);
  bits(&b, 16); golomb(&b);
  if (profile != 66 && profile != 77 && profile != 88 && profile != 100) return false;
  if (profile == 100) {
    if (golomb(&b) != 1 || golomb(&b) || golomb(&b)) return false;
    bits(&b, 1);
    if (bits(&b, 1)) for (unsigned i = 0; i < 8; ++i) if (bits(&b, 1)) for (int k = 0, last = 8, next = 8; k < (i < 6 ? 16 : 64) && next; ++k) {
      const uint32_t code = golomb(&b);
      next = (last + (code & 1 ? (int)(code + 1) / 2 : -(int)(code / 2)) + 256) & 255;
      if (next) last = next;
    }
  }
  golomb(&b);
  const uint32_t order = golomb(&b);
  if (!order) golomb(&b);
  else if (order == 1) {bits(&b, 1); golomb(&b); golomb(&b); for (uint32_t i = golomb(&b); i && b.at < b.bits; --i) golomb(&b);}
  golomb(&b); bits(&b, 1); golomb(&b); golomb(&b);
  if (!bits(&b, 1)) return false;
  bits(&b, 1);
  if (bits(&b, 1)) {
    if (golomb(&b)) return false;
    golomb(&b);
    if (golomb(&b)) return false;
  }
  return b.at <= b.bits;
}
static bool describe(Decoder *d, CMVideoFormatDescriptionRef format)
{
  const FourCharCode code = CMFormatDescriptionGetMediaSubType(format);
  const CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format);
  CFDictionaryRef atoms = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
  d->codec = code == 'avc1' || code == 'avc3' ? kAvc : code == 'hvc1' || code == 'hev1' ? kHevc : code == 'vp09' ? kVp9 : 0;
  CFTypeRef box = atoms && CFGetTypeID(atoms) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(atoms, d->codec == kAvc ? CFSTR("avcC") : d->codec == kHevc ? CFSTR("hvcC") : CFSTR("vpcC")) : NULL;
  if (box && CFGetTypeID(box) == CFArrayGetTypeID() && CFArrayGetCount(box)) box = CFArrayGetValueAtIndex(box, 0);
  if (!d->codec || !box || CFGetTypeID(box) != CFDataGetTypeID() || size.width < 96 || size.height < 96 || size.width > 8192 || size.height > 8192 || size.width * (int64_t)size.height > 8192 * 4352) return false;
  const uint8_t *c = CFDataGetBytePtr(box);
  const CFIndex bytes = CFDataGetLength(box);
  d->width = size.width; d->height = size.height; d->depth = 8;
  free(d->headers);
  d->headers = NULL; d->headersBytes = 0; d->sendHeaders = true;
  if (d->codec == kVp9) {
    if (bytes < 7) return false;
    d->depth = c[6] >> 4;
    return (c[4] == 0 || c[4] == 2) && (c[6] >> 1 & 7) < 2 && (d->depth == 8 || d->depth == 10);
  }
  if (d->codec == kHevc) {
    if (bytes < 23 || (c[16] & 3) != 1 || (c[17] & 7) != (c[18] & 7) || ((c[1] & 31) != 1 && (c[1] & 31) != 2 && (c[1] & 31) != 3)) return false;
    d->depth = 8 + (c[17] & 7);
    if (d->depth != 8 && d->depth != 10) return false;
  }
  size_t count = 0;
  int prefix = 0;
  for (size_t i = 0; i == 0 || i < count; ++i) {
    const uint8_t *set = NULL;
    size_t length = 0;
    const OSStatus status = d->codec == kAvc ? CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &set, &length, &count, &prefix) :
      CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, i, &set, &length, &count, &prefix);
    if (status || !set) {if (count) return false; break;}
    if (d->codec == kAvc && (set[0] & 31) == 7 && !plainAvc(set, length)) return false;
    d->headers = reallocf(d->headers, d->headersBytes + length + 4);
    if (!d->headers) return false;
    memcpy(d->headers + d->headersBytes, "\0\0\0\1", 4);
    memcpy(d->headers + d->headersBytes + 4, set, length);
    d->headersBytes += length + 4;
  }
  d->prefix = prefix ? prefix : 4;
  return true;
}

// ---- methods ----
static Decoder *of(VTVideoDecoderRef decoder) {return CMBaseObjectGetDerivedStorage((CMBaseObjectRef)decoder);}
static void number(CFMutableDictionaryRef to, CFStringRef key, int32_t value)
{
  CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);
  CFDictionarySetValue(to, key, n);
  CFRelease(n);
}
static OSStatus start(VTVideoDecoderRef decoder, VTVideoDecoderSession session, CMVideoFormatDescriptionRef format)
{
  Decoder *d = of(decoder);
  if (d->running) return kVTVideoDecoderMalfunctionErr;
  if (!describe(d, format)) return kVTVideoDecoderUnsupportedDataFormatErr;
  d->session = session;
  d->format = (CMVideoFormatDescriptionRef)CFRetain(format);
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("DragonVideo"));
  const kern_return_t status = service ? IOServiceOpen(service, mach_task_self(), 0, &d->port) : kIOReturnNoDevice;
  if (service) IOObjectRelease(service);
  if (status) {LOG("not available: %x", status); return kVTVideoDecoderNotAvailableNowErr;}

  const uint32_t block = d->codec == kHevc ? 32 : 16;
  d->codedWidth = UPTO(d->width, block); d->codedHeight = UPTO(d->height, block);
  CFMutableDictionaryRef attributes = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  const bool full = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_FullRangeVideo) == kCFBooleanTrue;
  number(attributes, kCVPixelBufferPixelFormatTypeKey, d->depth == 8 ? (full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) :
    full ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
  number(attributes, kCVPixelBufferWidthKey, d->width);
  number(attributes, kCVPixelBufferHeightKey, d->height);
  number(attributes, kCVPixelBufferExtendedPixelsRightKey, UPTO(d->codedWidth, 128) - d->width);
  number(attributes, kCVPixelBufferExtendedPixelsBottomKey, UPTO(d->codedHeight, 32) - d->height);
  number(attributes, kCVPixelBufferBytesPerRowAlignmentKey, d->depth == 8 ? 128 : 256);
  CFDictionarySetValue(attributes, kCVPixelBufferIOSurfacePropertiesKey, empty);
  CFDictionarySetValue(attributes, kCVPixelBufferMetalCompatibilityKey, kCFBooleanTrue);
  const OSStatus set = VTDecoderSessionSetPixelBufferAttributes(session, attributes);
  CFRelease(attributes); CFRelease(empty);
  if (set) return set;

  pthread_mutex_init(&d->lock, NULL);
  pthread_cond_init(&d->changed, NULL);
  d->queue = dispatch_queue_create("dev.q8b.video", DISPATCH_QUEUE_SERIAL);
  d->running = true;
  d->minimum = 4;
  const uint32_t crop[2] = {0, (d->codedWidth - d->width) << 16 | (d->codedHeight - d->height)};
  property(d, kCodec, 0, 9, d->codec);
  property(d, kDefaultHeader, 1, 1, 0);
  property(d, kResolution, 1, 1, d->codedWidth << 16 | d->codedHeight);
  message(d, kCrop, 0, 1, 0xd, crop, 2);
  property(d, kDepth, 1, 1, d->depth << 16 | d->depth);
  property(d, kMinCount, 1, 1, d->minimum);
  if (d->codec == kAvc) {property(d, kCodedFrames, 1, 1, 1); property(d, kOrderCount, 1, 1, 0);}
  property(d, kDecodeOrder, 2, 1, 1);
  property(d, kHostCount, 1, 1, 64);
  property(d, kStage, 0, 1, 2);
  property(d, kPipe, 0, 1, 4);
  property(d, kFromRap, 1, 1, 1);
  work(d, kPersist, 0);
  works(d);
  subscribe(d, 1);
  if (d->failed || pthread_create(&d->thread, NULL, receive, d)) return kVTVideoDecoderMalfunctionErr;
  return noErr;
}
static bool store(Decoder *d, Memory *input, CMSampleBufferRef sample, uint32_t *bytes)
{
  CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
  const size_t length = block ? CMBlockBufferGetDataLength(block) : 0;
  const size_t need = length * 2 + d->headersBytes + 4096;
  if (!length || need > 64u << 20) return false;
  if (input->bytes < need) {
    drop(d, input);
    if (!allocate(d, input, (uint32_t)MAX2(need, MAX2(1u << 20, d->codedWidth * d->codedHeight / 2)))) return false;
  }
  uint8_t *to = input->memory;
  size_t n = 0;
  if (d->codec == kVp9) {n = length; if (CMBlockBufferCopyDataBytes(block, 0, length, to)) return false;}
  else {
    if (d->sendHeaders) {memcpy(to, d->headers, d->headersBytes); n = d->headersBytes; d->sendHeaders = false;}
    for (size_t at = 0; at + d->prefix < length;) {
      uint8_t size[4] = {0};
      if (CMBlockBufferCopyDataBytes(block, at, d->prefix, size + 4 - d->prefix)) return false;
      const size_t nal = (size_t)size[0] << 24 | size[1] << 16 | size[2] << 8 | size[3];
      at += d->prefix;
      if (nal > length - at || n + nal + 4 > input->bytes) return false;
      memcpy(to + n, "\0\0\0\1", 4);
      if (nal && CMBlockBufferCopyDataBytes(block, at, nal, to + n + 4)) return false;
      n += nal + 4; at += nal;
    }
  }
  *bytes = (uint32_t)n;
  return n != 0;
}
static bool answer(Decoder *d, unsigned milliseconds)
{
  const struct timespec t = {milliseconds / 1000, milliseconds % 1000 * 1000000};
  return !pthread_cond_timedwait_relative_np(&d->changed, &d->lock, &t);
}
static OSStatus decode(VTVideoDecoderRef decoder, VTVideoDecoderFrame frame, CMSampleBufferRef sample, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info)
{
  Decoder *d = of(decoder);
  if (!d->running) return kVTVideoDecoderMalfunctionErr;
  pthread_mutex_lock(&d->lock);
  CMVideoFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
  if (format && format != d->format && !CFEqual(format, d->format)) {
    (void)describe(d, format);                             // accepted before: only the headers differ
    CFRelease(d->format);
    d->format = (CMVideoFormatDescriptionRef)CFRetain(format);
  }
  CFArrayRef list = CMSampleBufferGetSampleAttachmentsArray(sample, false);
  CFDictionaryRef first = list && CFArrayGetCount(list) ? CFArrayGetValueAtIndex(list, 0) : NULL;
  if (!first || CFDictionaryGetValue(first, kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue) d->sendHeaders = true;
  Memory *input = NULL;
  Frame *f = NULL;
  OSStatus result = noErr;
  while (!d->failed) {
    for (unsigned i = 0; i < kInputs && !input; ++i) if (!d->inputs[i].busy) input = &d->inputs[i];
    unsigned used = 0;
    for (unsigned i = 0; i < kFrames; ++i) if (!d->frames[i].used) f = &d->frames[i]; else ++used;
    if (input && used < kOutputs - 4) break;
    input = NULL;
    if (!answer(d, 2000)) {LOG("the decoder does not answer"); fail(d);}
  }
  uint32_t bytes = 0;
  if (d->failed) result = kVTVideoDecoderMalfunctionErr;
  else if (!store(d, input, sample, &bytes)) result = kVTVideoDecoderBadDataErr;
  else {
    *f = (Frame){frame, ++d->time, flags & kVTDecodeFrame_DoNotOutputFrame, true};
    const uint64_t time = f->time;
    input->busy = true;
    buffer(d, 1, kInput, (uint32_t)(input - d->inputs), input->iova, input->bytes, bytes, time, 0);
    feed(d);
    if (flags & kVTDecodeFrame_EnableAsynchronousDecompression) {
      if (info) *info |= kVTDecodeInfo_Asynchronous;
    } else {
      while (f->used && f->time == time && !d->failed) if (!answer(d, 1000)) break;
      pthread_mutex_unlock(&d->lock);
      dispatch_sync(d->queue, ^{});
      return noErr;
    }
  }
  pthread_mutex_unlock(&d->lock);
  return result;
}
static OSStatus finish(VTVideoDecoderRef decoder)
{
  Decoder *d = of(decoder);
  if (!d->running) return noErr;
  pthread_mutex_lock(&d->lock);
  for (;;) {
    bool busy = false, inputs = false;
    for (unsigned i = 0; i < kFrames; ++i) busy |= d->frames[i].used;
    for (unsigned i = 0; i < kInputs; ++i) inputs |= d->inputs[i].busy;
    if (!busy || d->failed) break;
    if (!answer(d, inputs ? 2000 : 100)) {                   // read, but no picture: nothing more will come
      for (unsigned i = 0; i < kFrames; ++i) if (d->frames[i].used) emit(d, &d->frames[i], 0, NULL);
      break;
    }
  }
  pthread_mutex_unlock(&d->lock);
  dispatch_sync(d->queue, ^{});
  return noErr;
}
static Boolean accepts(VTVideoDecoderRef decoder, CMVideoFormatDescriptionRef format)
{
  Decoder *d = of(decoder), other = {0};
  const bool same = describe(&other, format) && other.codec == d->codec && other.width == d->width && other.height == d->height && other.depth == d->depth &&
    CMFormatDescriptionGetMediaSubType(format) == CMFormatDescriptionGetMediaSubType(d->format);
  free(other.headers);
  return same;
}
static OSStatus invalidate(CMBaseObjectRef object)
{
  Decoder *d = CMBaseObjectGetDerivedStorage(object);
  if (d->thread) {
    pthread_mutex_lock(&d->lock);
    d->closing = true;
    pthread_mutex_unlock(&d->lock);
    pthread_join(d->thread, NULL);
    d->thread = NULL;
  }
  if (d->port) IOServiceClose(d->port);                    // the decoder forgets the session, then the memory may go
  d->port = 0;
  if (d->queue) {
    for (unsigned i = 0; i < kFrames; ++i) if (d->frames[i].used) emit(d, &d->frames[i], kVTInvalidSessionErr, NULL);
    dispatch_sync(d->queue, ^{});
    dispatch_release(d->queue);
    d->queue = NULL;
  }
  d->running = false;
  for (unsigned i = 0; i < kInputs; ++i) if (d->inputs[i].memory) munmap(d->inputs[i].memory, d->inputs[i].bytes);
  for (unsigned i = 0; i < kWorking; ++i) if (d->working[i].memory) munmap(d->working[i].memory, d->working[i].bytes);
  for (unsigned i = 0; i < kOutputs; ++i) if (d->output[i].buffer) CFRelease(d->output[i].buffer);
  for (unsigned i = 0; i < kSurfaces; ++i) if (d->surfaces[i].surface) CFRelease(d->surfaces[i].surface);
  memset(d->inputs, 0, sizeof d->inputs); memset(d->working, 0, sizeof d->working); memset(d->output, 0, sizeof d->output); memset(d->surfaces, 0, sizeof d->surfaces);
  if (d->format) CFRelease(d->format);
  d->format = NULL;
  free(d->headers);
  d->headers = NULL;
  return noErr;
}
static void finalize(CMBaseObjectRef object) {(void)invalidate(object);}
static CFStringRef copyDescription(CMBaseObjectRef object) {(void)object; return CFStringCreateCopy(NULL, CFSTR("Iris hardware decoder"));}
static OSStatus copyProperty(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *value)
{
  (void)object; (void)allocator;
  if (!CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) return kVTPropertyNotSupportedErr;
  *(CFTypeRef *)value = CFRetain(kCFBooleanTrue);
  return noErr;
}
static OSStatus setProperty(CMBaseObjectRef object, CFStringRef key, CFTypeRef value)
{
  (void)object; (void)key; (void)value;
  return kVTPropertyNotSupportedErr;
}

static OSStatus copyProperties(VTVideoDecoderRef decoder, CFDictionaryRef *out)
{
  (void)decoder;
  const void *status = kVTPropertyReadWriteStatusKey, *readOnly = kVTPropertyReadWriteStatus_ReadOnly, *key = kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;
  const void *info = CFDictionaryCreate(NULL, &status, &readOnly, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  *out = CFDictionaryCreate(NULL, &key, &info, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFRelease(info);
  return noErr;
}

static const BaseClass kBase = {.version = 1, .size = sizeof(Decoder), .invalidate = invalidate, .finalize = finalize, .describe = copyDescription, .copy = copyProperty, .set = setProperty};
static const DecoderClass kDecoder = {.version = 1, .start = start, .decode = decode, .properties = copyProperties, .accepts = accepts, .finish = finish};
static const Class kClass = {NULL, &kBase, &kDecoder};

__attribute__((visibility("default"))) OSStatus DragonVideoDecoderCreate(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out)
{
  (void)codec;
  return CMDerivedObjectCreate(allocator, &kClass, VTVideoDecoderGetClassID(), (CMBaseObjectRef *)out);
}
