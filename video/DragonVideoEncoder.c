// SPDX-License-Identifier: GPL-2.0-only
// VideoToolbox plug-in of the hardware encoder: H.264 and HEVC. The messages and their order come from drm/iris of Linux 7.0 on this same board. The encoder reads
// frames straight from the IOSurface of the caller if its layout fits, else from a copy. No B-frames.
#include "Link.h"

// ---- interface of VideoToolbox encoders, read from the calls of macOS 27 ----
typedef struct OpaqueVTVideoEncoder *VTVideoEncoderRef;
typedef struct OpaqueVTVideoEncoderSession *VTVideoEncoderSession;
typedef struct OpaqueVTVideoEncoderFrame *VTVideoEncoderFrame;
typedef struct {
  size_t version;
  OSStatus (*CODE(0x6411) start)(VTVideoEncoderRef, VTVideoEncoderSession, CMVideoDimensions, CFAllocatorRef);
  OSStatus (*CODE(0x89f7) encode)(VTVideoEncoderRef, VTVideoEncoderFrame, CVPixelBufferRef, const CMTime *, const CMTime *, CFDictionaryRef, VTEncodeInfoFlags *);
  OSStatus (*CODE(0x434e) complete)(VTVideoEncoderRef, const CMTime *);
  OSStatus (*CODE(0x78fe) properties)(VTVideoEncoderRef, CFDictionaryRef *);
  void *more1[2];                                          // all properties at once
  OSStatus (*CODE(0x3929) prepare)(VTVideoEncoderRef);     // from version 2 on
  void *more[14];                                          // passes, tiles, several images in a frame
} EncoderClass;
typedef struct {const void *reserved, *DATA(0xb911) base, *DATA(0x76b) encoder;} Class;
const void *VTVideoEncoderGetClassID(void);
OSStatus VTEncoderSessionSetPixelBufferAttributes(VTVideoEncoderSession, CFDictionaryRef);
OSStatus VTEncoderSessionEmitEncodedFrame(VTVideoEncoderSession, VTVideoEncoderFrame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);

enum {kAvc = 2, kHevc = 4};
enum {kStream = 1, kRaw, kArp = 9};
enum {kFrameRate = 0x300010c, kCabac = 0x3000121, kDeblocking = 0x3000129, kRateControl, kTimeRateControl, kQp = 0x300012e, kBitRate = 0x300013b, kSync = 0x3000145, kGop, kBFrames,
  kHeaderMode = 0x3000149, kRawSize = 0x3000178};
enum {kVbr, kCbr, kFixedQp = 3};
enum {kFrames = 8, kStreams = 6, kSurfaces = 24, kWorking = 6};

typedef struct {IOSurfaceRef surface; uint32_t iova, users; uint64_t used;} Surface;
typedef struct {VTVideoEncoderFrame frame; CVPixelBufferRef buffer; Surface *surface; Memory copy; CMTime pts, duration; uint64_t time; bool reading, used;} Frame;
typedef struct {
  Link;
  VTVideoEncoderSession session;
  dispatch_queue_t queue;
  CFMutableDictionaryRef properties;
  bool running, started, fullRange;
  uint32_t codec, width, height, depth, codedWidth, codedHeight, control, rate, frameBits;
  Memory working[kWorking], streams[kStreams];
  Surface surfaces[kSurfaces];
  Frame frames[kFrames];
  uint64_t time, uses;
  CMTime base, lastSync;                                   // of the first and of the last key frame
  uint8_t headers[1024]; size_t headersBytes;              // parameter sets of the format below
  CMVideoFormatDescriptionRef format;
} Encoder;

// ---- properties ----
static double numberOf(const Encoder *d, CFStringRef key, double otherwise)
{
  CFTypeRef v = CFDictionaryGetValue(d->properties, key);
  double n = otherwise;
  if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberDoubleType, &n);
  return n;
}
static bool isTrue(const Encoder *d, CFStringRef key) {return CFDictionaryGetValue(d->properties, key) == kCFBooleanTrue;}
static bool profileHas(const Encoder *d, const char *text)
{
  CFStringRef p = CFDictionaryGetValue(d->properties, kVTCompressionPropertyKey_ProfileLevel);
  char name[80] = "";
  return p && CFGetTypeID(p) == CFStringGetTypeID() && CFStringGetCString(p, name, sizeof name, kCFStringEncodingASCII) && strstr(name, text);
}
static double bitRate(const Encoder *d)                    // 0: constant quality
{
  double rate = MAX2(numberOf(d, kVTCompressionPropertyKey_AverageBitRate, 0), numberOf(d, kVTCompressionPropertyKey_ConstantBitRate, 0));
  CFArrayRef limits = CFDictionaryGetValue(d->properties, kVTCompressionPropertyKey_DataRateLimits);
  for (CFIndex i = 0; limits && i + 1 < CFArrayGetCount(limits); i += 2) {
    double bytes = 0, seconds = 0;
    CFNumberGetValue(CFArrayGetValueAtIndex(limits, i), kCFNumberDoubleType, &bytes);
    CFNumberGetValue(CFArrayGetValueAtIndex(limits, i + 1), kCFNumberDoubleType, &seconds);
    if (bytes > 0 && seconds > 0 && (!rate || bytes * 8 / seconds < rate)) rate = bytes * 8 / seconds;
  }
  return MIN2(rate, 245e6);
}
static uint32_t wanted(const Encoder *d, double rate) {return (uint32_t)(d->control == kVbr ? rate * 0.8 : rate);}  // in this mode the firmware gives a quarter more, in Linux too
static double frameRate(const Encoder *d) {const double r = numberOf(d, kVTCompressionPropertyKey_ExpectedFrameRate, 0); return r >= 1 ? MIN2(r, 240) : 30;}
static uint32_t fixedQp(const Encoder *d) {return (uint32_t)(48 - 36 * MAX2(0, MIN2(1, numberOf(d, kVTCompressionPropertyKey_Quality, 0.55))));}
static uint32_t levelOf(const Encoder *d)                  // numbers of V4L2
{
  // luma samples a second / 256, samples of a frame / 256, kbit/s
  static const uint32_t avc[][3] = {{1485, 99, 64}, {1485, 99, 128}, {3000, 396, 192}, {6000, 396, 384}, {11880, 396, 768}, {11880, 396, 2000}, {19800, 792, 4000}, {20250, 1620, 4000},
    {40500, 1620, 10000}, {108000, 3600, 14000}, {216000, 5120, 20000}, {245760, 8192, 20000}, {245760, 8192, 50000}, {522240, 8704, 50000}, {589824, 22080, 135000}, {983040, 36864, 240000},
    {2073600, 36864, 240000}},
    hevc[][3] = {{2160, 144, 128}, {14400, 480, 1500}, {28800, 960, 3000}, {64800, 2160, 6000}, {129600, 3840, 10000}, {261120, 8704, 12000}, {522240, 8704, 20000}, {1044480, 34816, 25000},
    {2088960, 34816, 40000}, {4177920, 34816, 60000}};
  const bool h264 = d->codec == kAvc;
  const uint32_t (*list)[3] = h264 ? avc : hevc, count = h264 ? 17 : 10, size = d->codedWidth * d->codedHeight / 256;
  static const char *const names[] = {"_1_", "", "_1_1", "_1_2", "_1_3", "_2_0", "_2_1", "_2_2", "_3_0", "_3_1", "_3_2", "_4_0", "_4_1", "_4_2", "_5_0", "_5_1", "_5_2"};
  if (h264 && !profileHas(d, "Auto")) for (uint32_t i = 2; i < count; ++i) if (profileHas(d, names[i])) return i;
  for (uint32_t i = 0; i < count; ++i) if (size <= list[i][1] && size * frameRate(d) <= list[i][0] && bitRate(d) <= list[i][2] * 1000.0) return i;
  return count - 1;
}
static void attributes(Encoder *d)                         // the frames VideoToolbox should bring
{
  const bool eight = d->codec == kAvc || profileHas(d, "HEVC_Main_"), ten = profileHas(d, "Main10");
  const int32_t formats[] = {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
    kCVPixelFormatType_420YpCbCr10BiPlanarFullRange};
  CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
  for (unsigned i = ten ? 2 : 0; i < (eight ? 2 : 4); ++i) {
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[i]);
    CFArrayAppendValue(list, n);
    CFRelease(n);
  }
  CFMutableDictionaryRef a = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(a, kCVPixelBufferPixelFormatTypeKey, list);
  number(a, kCVPixelBufferWidthKey, d->width);
  number(a, kCVPixelBufferHeightKey, d->height);
  number(a, kCVPixelBufferExtendedPixelsRightKey, UPTO(d->width, 128) - d->width);
  number(a, kCVPixelBufferExtendedPixelsBottomKey, UPTO(d->height, 32) - d->height);
  number(a, kCVPixelBufferBytesPerRowAlignmentKey, 128);
  CFDictionarySetValue(a, kCVPixelBufferIOSurfacePropertiesKey, empty);
  CFDictionarySetValue(a, kCVPixelBufferMetalCompatibilityKey, kCFBooleanTrue);
  const OSStatus set = VTEncoderSessionSetPixelBufferAttributes(d->session, a);
  if (set) LOG("format of frames not taken: %d", (int)set);
  CFRelease(list); CFRelease(a); CFRelease(empty);
}

// ---- sizes of the working memory (iris_vpu_buffer.c), for four pipes ----
static uint32_t sizeOf(const Encoder *d, uint32_t type)
{
  const bool hevc = d->codec == kHevc, ten = d->depth == 10;
  const uint32_t w = d->codedWidth, h = d->codedHeight, block = hevc ? 32 : 16, bw = UP(w, block), bh = UP(h, block), blocks = bw * bh, cw = bw * block, ch = bh * block;
  const uint32_t mbs = UPTO(w, 32) / 16 * (UPTO(h, 32) / 16);
  if (type == kArp) return 204800;
  if (type == kStream) return UPTO((UPTO(w, 32) * UPTO(h, 32) * 3) >> (UPTO(w, 32) * UPTO(h, 32) > 1280 * 720 ? 2 : 0) << (d->control == kFixedQp && mbs > 3600), 4096);
  if (type == kBin) {
    uint32_t size = w * h * 3;
    size = mbs < 3680 ? size * 2 : mbs <= 36864 ? size / 4 : size / 8;
    if (d->control == kFixedQp) size *= 2;
    size = UPTO((uint32_t)((uint64_t)UPTO(size / 4 * 5, 4096) * 17 / 10), 256);
    return UPTO(64 * (((w + 32) * (h + 32)) >> 10) + 384 + UPTO(size / 2, 256), 256) * 4 * 3 + 512;
  }
  if (type == kComv) return UPTO(hevc ? 16 * (blocks * 4 + 32) : 48 * (blocks + 32), 256) * 2 + UPTO((UP(w, 16) + 7) / 8 * 32 * UP(h, 16), 256) * 6;
  if (type == kNonComv) {
    const uint32_t control = UPTO(UPTO((256 + 16 * (14 + ((ch / block + 7) >> 3))) * 11, 256) * 4, 512) * 6;
    return UPTO(256 + blocks * 16, 256) + 20480 + 6144 + control + UPTO(256 + 4 * blocks, 256) + UPTO(256 + blocks / 8, 256) + 98304 + 2816 + UPTO(16 * ((bh * (bw + 8) + 7) >> 3), 256) * 2 +
      UPTO(((blocks * 2 + 7) & ~7u) * 3, 256) + (hevc ? 256 : 0);
  }
  if (type == kLine) {
    const uint32_t data = (ten ? 10 : 8) * cw + 1024, left = hevc ? (ch + 32) / 32 * 64 : (ch + 15) / 16 * 80, unit = ten ? 4 : 8, longer = MAX2(cw, ch);
    const uint32_t scaler = (65536 + 64 + ((longer * 2 + 3) >> 2 << 5) + 64) * 8 + (((longer * 2 + 3) >> 2 << 4) + ((longer + 3) >> 2 << 4) + 512) * 2 + (cw + 1) * 8 + ch * 32;
    return UPTO(cw, 256) * 2 + UPTO(data, 256) + UPTO(data / 2, 256) * 2 + UPTO(left + 512, 512) * 4 + UPTO((ten + 1) * 2 * ch + 256, 2048) +
      (hevc ? UPTO(64 * (cw >> 5), 256) : UPTO(256 + 16 * (cw >> 4), 256)) + UPTO(256 + 64 * (ch / (8 * unit)), 256) * 4 + UPTO(256 + 64 * (ch / (4 * unit)), 256) * 4 + UPTO((ten ? 3 : 2) * cw, 256) +
      UPTO(256 + 64 * (ch >> 4), 2048) * 4 + UPTO(256 + 16 * (cw >> 4), 256) + UPTO(16 * (cw >> 5), 256) + UPTO(scaler, 256);
  }
  // Reference frames, compressed.
  const uint32_t luma = UPTO(h, 32), chroma = UPTO((h + 1) / 2, 32), stride = UPTO(UPTO(w, 192) / 3 * 4, 128);
  const uint32_t one = ten ? UPTO(luma * stride, 4096) + UPTO(chroma * stride, 4096) + 2 * UPTO(UPTO(UP(w, 48), 64) * UPTO(UP(h, 4), 16), 4096) :
    (luma + chroma) * UPTO(w, 128) + 2 * UPTO(UPTO(UP(w, 32), 64) * UPTO(UP(h, 8), 16), 4096);
  return one * 4 + 4096;
}

// ---- frames ----
static void emit(Encoder *d, Frame *f, OSStatus status, CMSampleBufferRef sample)
{
  const VTVideoEncoderFrame frame = f->frame;
  const VTVideoEncoderSession session = d->session;
  f->used = false;
  dispatch_async(d->queue, ^{
    VTEncoderSessionEmitEncodedFrame(session, frame, status, 0, sample);
    if (sample) CFRelease(sample);
  });
}
static void release(Frame *f)                              // the encoder does not read the picture any more
{
  f->reading = false;
  if (f->surface) --f->surface->users;
  f->surface = NULL;
  if (f->buffer) CFRelease(f->buffer);
  f->buffer = NULL;
}
static uint32_t sizeOfFrame(const Encoder *d) {return UPTO(d->width, 128) * (d->depth / 8 + d->depth % 8 / 2) * UPTO(d->height, 32) * 3 / 2;}
// Address of the picture for the encoder. Pools use the same surfaces again and again, so their mappings are kept.
static uint32_t place(Encoder *d, Frame *f, CVPixelBufferRef picture)
{
  const uint32_t stride = UPTO(d->width, 128) * (d->depth == 8 ? 1 : 2), lines = UPTO(d->height, 32), bytes = sizeOfFrame(d);
  IOSurfaceRef surface = CVPixelBufferGetIOSurface(picture);
  f->buffer = (CVPixelBufferRef)CFRetain(picture);
  if (surface && IOSurfaceGetPlaneCount(surface) == 2 && IOSurfaceGetBytesPerRowOfPlane(surface, 0) == stride && IOSurfaceGetBytesPerRowOfPlane(surface, 1) == stride &&
    planeOffset(surface, 1) == planeOffset(surface, 0) + (size_t)stride * lines && planeOffset(surface, 0) + bytes <= IOSurfaceGetAllocSize(surface) && !(planeOffset(surface, 0) & 255)) {
    Surface *s = NULL;
    for (Surface *each = d->surfaces; each < d->surfaces + kSurfaces; ++each) {
      if (each->surface == surface) {s = each; break;}
      if (!each->users && (!s || each->used < s->used)) s = each;
    }
    if (s->surface != surface) {
      if (s->surface) {unmap(d, s->iova); CFRelease(s->surface);}
      *s = (Surface){(IOSurfaceRef)CFRetain(surface), map(d, IOSurfaceGetBaseAddress(surface), UPTO(IOSurfaceGetAllocSize(surface), 16384)), 0, 0};
    }
    s->used = ++d->uses;
    ++s->users;
    f->surface = s;
    return s->iova ? s->iova + (uint32_t)planeOffset(surface, 0) : 0;
  }
  if (!f->copy.memory && !allocate(d, &f->copy, bytes)) return 0;
  if (CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly)) return 0;
  uint8_t *to = f->copy.memory;
  for (unsigned plane = 0; plane < 2; ++plane, to += (size_t)stride * lines) {
    const uint8_t *from = CVPixelBufferGetBaseAddressOfPlane(picture, plane);
    const size_t row = CVPixelBufferGetBytesPerRowOfPlane(picture, plane), rows = CVPixelBufferGetHeightOfPlane(picture, plane);
    for (size_t y = 0; y < rows; ++y) memcpy(to + y * stride, from + y * row, MIN2(row, stride));
  }
  CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
  return f->copy.iova;
}

// ---- what comes out ----
static void merge(const void *key, const void *value, void *context) {CFDictionarySetValue(context, key, value);}
static bool describe(Encoder *d, const uint8_t *const *sets, const size_t *sizes, size_t count)
{
  size_t bytes = 0;
  uint8_t all[sizeof d->headers];
  for (size_t i = 0; i < count; ++i) {
    if (bytes + sizes[i] > sizeof all) return false;
    memcpy(all + bytes, sets[i], sizes[i]);
    bytes += sizes[i];
  }
  if (d->format && bytes == d->headersBytes && !memcmp(all, d->headers, bytes)) return true;
  CMVideoFormatDescriptionRef plain = NULL;
  const OSStatus status = d->codec == kAvc ? CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, sets, sizes, 4, &plain) :
    CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, sets, sizes, 4, NULL, &plain);
  if (status) {LOG("headers not understood: %d", (int)status); return false;}
  CFMutableDictionaryRef extensions = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDictionaryRef own = CMFormatDescriptionGetExtensions(plain);
  if (own) CFDictionaryApplyFunction(own, merge, extensions);
  const CFStringRef also[] = {kVTCompressionPropertyKey_PixelAspectRatio, kVTCompressionPropertyKey_CleanAperture, kVTCompressionPropertyKey_MasteringDisplayColorVolume,
    kVTCompressionPropertyKey_ContentLightLevelInfo}, names[] = {kCMFormatDescriptionExtension_PixelAspectRatio, kCMFormatDescriptionExtension_CleanAperture,
    kCMFormatDescriptionExtension_MasteringDisplayColorVolume, kCMFormatDescriptionExtension_ContentLightLevelInfo};
  for (unsigned i = 0; i < 4; ++i) {const void *v = CFDictionaryGetValue(d->properties, also[i]); if (v) CFDictionarySetValue(extensions, names[i], v);}
  if (d->format) CFRelease(d->format);
  d->format = NULL;
  CMVideoFormatDescriptionCreate(NULL, CMFormatDescriptionGetMediaSubType(plain), d->width, d->height, extensions, &d->format);
  CFRelease(extensions); CFRelease(plain);
  memcpy(d->headers, all, bytes);
  d->headersBytes = bytes;
  return d->format != NULL;
}
// Start codes become lengths, the headers go into the description of the format.
static CMSampleBufferRef sampleOf(Encoder *d, const Frame *f, const uint8_t *data, size_t bytes)
{
  const uint8_t *sets[8]; size_t sizes[8], count = 0, total = 0;
  uint8_t *out = malloc(bytes + 64);
  bool sync = false;
  for (size_t at = 0; out && at + 3 < bytes;) {
    if (data[at] || data[at + 1] || data[at + 2] != 1) {++at; continue;}
    const uint8_t *nal = data + at + 3, *next = nal;
    while ((next = memchr(next, 1, data + bytes - next)) && (next - nal < 2 || next[-1] || next[-2])) ++next;
    const uint8_t *end = next ? next - 2 : data + bytes;
    at = next ? (size_t)(next - 2 - data) : bytes;
    while (end > nal && !end[-1]) --end;
    const size_t size = (size_t)(end - nal);
    if (!size) continue;
    const unsigned type = d->codec == kAvc ? nal[0] & 31 : nal[0] >> 1 & 63;
    if (d->codec == kAvc ? type == 7 || type == 8 : type >= 32 && type <= 34) {if (count < 8) {sets[count] = nal; sizes[count++] = size;} continue;}
    if (d->codec == kAvc ? type == 9 : type == 35) continue;
    if (d->codec == kAvc ? type == 5 : type >= 16 && type <= 21) sync = true;
    const uint8_t length[4] = {(uint8_t)(size >> 24), (uint8_t)(size >> 16), (uint8_t)(size >> 8), (uint8_t)size};
    if (total + 4 + size > bytes + 64) break;
    memcpy(out + total, length, 4);
    memcpy(out + total + 4, nal, size);
    total += 4 + size;
  }
  CMBlockBufferRef block = NULL;
  CMSampleBufferRef sample = NULL;
  if (!total || (count && !describe(d, sets, sizes, count)) || !d->format ||
    CMBlockBufferCreateWithMemoryBlock(NULL, out, total, kCFAllocatorMalloc, NULL, 0, total, 0, &block)) {free(out); return NULL;}
  const CMSampleTimingInfo timing = {f->duration, f->pts, f->pts};
  CMSampleBufferCreateReady(NULL, block, d->format, 1, 1, &timing, 1, &total, &sample);
  CFRelease(block);
  CFArrayRef list = sample ? CMSampleBufferGetSampleAttachmentsArray(sample, true) : NULL;
  if (list) {
    CFMutableDictionaryRef first = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(list, 0);
    if (!sync) CFDictionarySetValue(first, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    CFDictionarySetValue(first, kCMSampleAttachmentKey_DependsOnOthers, sync ? kCFBooleanFalse : kCFBooleanTrue);
  }
  return sample;
}
static void handle(Encoder *d, const uint32_t *m, uint32_t words)
{
  uint32_t at = 8;
  for (uint32_t i = 0; i < m[7] && at + 8 <= words; ++i) {
    const uint32_t *p = m + at, *v = p + 8, count = p[0] / 4 - 8;
    if (p[0] < 32 || p[0] / 4 > words - at) break;
    at += p[0] / 4;
    if (p[2] & 4 || p[1] >> 24 == 4) {LOG("error of the encoder: %x", p[1]); return fail(d);}
    if (p[1] != kBuffer || count < 16) continue;
    const uint64_t time = v[8] | (uint64_t)v[9] << 32;
    if (v[0] == kRaw) {
      if (v[1] < kFrames && d->frames[v[1]].reading) release(&d->frames[v[1]]);
    } else if (v[0] == kStream && v[1] < kStreams) {
      Memory *s = &d->streams[v[1]];
      if (v[7] && v[6] + (uint64_t)v[7] <= s->bytes) for (unsigned k = 0; k < kFrames; ++k) if (d->frames[k].used && d->frames[k].time == time) {
        CMSampleBufferRef sample = sampleOf(d, &d->frames[k], (uint8_t *)s->memory + v[6], v[7]);
        emit(d, &d->frames[k], sample ? noErr : kVTVideoEncoderMalfunctionErr, sample);
        break;
      }
      if (!d->closing) buffer(d, 1, kStream, v[1], s->iova, s->bytes, 0, 0, 0);
    }
  }
  pthread_cond_broadcast(&d->changed);
}
static void *receive(void *context)
{
  Encoder *d = context;
  pthread_setname_np("DragonVideo");
  for (bool more = true; more;) {
    uint32_t m[256];
    size_t bytes = sizeof m;
    const uint64_t wait = 200;
    const kern_return_t status = IOConnectCallMethod(d->port, DragonVideoReceive, &wait, 1, NULL, 0, NULL, NULL, m, &bytes);
    pthread_mutex_lock(&d->lock);
    if (!status && bytes >= 32) handle(d, m, (uint32_t)(bytes / 4));
    else if (status != kIOReturnTimeout && status != kIOReturnAborted && !d->closing) {LOG("the encoder stopped: %x", status); fail(d);}
    if (d->failed) for (unsigned i = 0; i < kFrames; ++i) if (d->frames[i].used) emit(d, &d->frames[i], kVTVideoEncoderMalfunctionErr, NULL);
    if (d->failed) pthread_cond_broadcast(&d->changed);
    more = !d->failed && !d->closing;
    pthread_mutex_unlock(&d->lock);
  }
  return NULL;
}

// ---- methods ----
static Encoder *of(VTVideoEncoderRef encoder) {return CMBaseObjectGetDerivedStorage((CMBaseObjectRef)encoder);}
static OSStatus start(VTVideoEncoderRef encoder, VTVideoEncoderSession session, CMVideoDimensions size, CFAllocatorRef allocator)
{
  (void)allocator;
  Encoder *d = of(encoder);
  if (d->running) return kVTVideoEncoderMalfunctionErr;
  if (size.width < 128 || size.height < 128 || size.width > 4096 || size.height > 4096 || size.width * size.height > 4096 * 2304 || size.width & 1 || size.height & 1)
    return kVTVideoEncoderNotAvailableNowErr;              // VideoToolbox goes on to the next encoder
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("DragonVideo"));
  const kern_return_t status = service ? IOServiceOpen(service, mach_task_self(), 0, &d->port) : kIOReturnNoDevice;
  if (service) IOObjectRelease(service);
  if (status) {LOG("not available: %x", status); return kVTVideoEncoderNotAvailableNowErr;}
  const uint32_t block = d->codec == kHevc ? 32 : 16;
  d->session = session;
  d->width = size.width; d->height = size.height;
  d->codedWidth = UPTO(d->width, block); d->codedHeight = UPTO(d->height, block);
  d->lastSync = kCMTimeInvalid;
  pthread_mutex_init(&d->lock, NULL);
  pthread_cond_init(&d->changed, NULL);
  d->queue = dispatch_queue_create("dev.q8b.video", DISPATCH_QUEUE_SERIAL);
  d->running = true;
  attributes(d);
  return noErr;
}
static uint32_t colorOf(const Encoder *d, CVPixelBufferRef picture, CFStringRef key, CFStringRef attachment, int (*code)(CFStringRef))
{
  CFTypeRef own = CFDictionaryGetValue(d->properties, key), found = own ? CFRetain(own) : CVBufferCopyAttachment(picture, attachment, NULL);
  const int n = found && CFGetTypeID(found) == CFStringGetTypeID() ? code(found) : 2;
  if (found) CFRelease(found);
  return n > 0 && n < 256 ? (uint32_t)n : 2;               // 2: not specified
}
static void work(Encoder *d, uint32_t type)
{
  Memory *m = d->working;
  while (m->memory) ++m;
  if (allocate(d, m, sizeOf(d, type))) buffer(d, type == kArp ? 0 : 1, type, 0, m->iova, m->bytes, 0, 0, 0);
}
static void configure(Encoder *d, CVPixelBufferRef picture)// with the first frame everything is known
{
  const OSType format = CVPixelBufferGetPixelFormatType(picture);
  const bool avc = d->codec == kAvc, full = format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
  d->depth = format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ? 10 : 8;
  const double rate = bitRate(d);
  const bool constant = numberOf(d, kVTCompressionPropertyKey_ConstantBitRate, 0) > 0 || (isTrue(d, kVTCompressionPropertyKey_RealTime) && CFDictionaryGetValue(d->properties, kVTCompressionPropertyKey_DataRateLimits));
  d->control = !rate ? kFixedQp : constant ? kCbr : kVbr;
  const bool baseline = profileHas(d, "Baseline"), cavlc = baseline || (CFDictionaryGetValue(d->properties, kVTCompressionPropertyKey_H264EntropyMode) &&
    CFEqual(CFDictionaryGetValue(d->properties, kVTCompressionPropertyKey_H264EntropyMode), kVTH264EntropyMode_CAVLC));
  double gop = numberOf(d, kVTCompressionPropertyKey_MaxKeyFrameInterval, 0);
  if (!(gop >= 1)) gop = 1 << 20;
  const uint32_t crop[2] = {0, (d->codedWidth - d->width) << 16 | (d->codedHeight - d->height)}, none[2] = {0, 0};
  property(d, kCodec, 0, 9, d->codec);
  property(d, kResolution, 1, 0xa, d->codedWidth << 16 | d->codedHeight);
  message(d, kCrop, 0, 1, 0xd, crop, 2);
  property(d, kFrameRate, 1, 8, d->rate = (uint32_t)(frameRate(d) * 65536));
  property(d, kProfile, 1, 9, avc ? (baseline ? 1 : profileHas(d, "Main") ? 2 : 4) : d->depth == 10 ? 2 : 0);
  property(d, kLevel, 1, 9, levelOf(d));
  property(d, kHostCount, 2, 1, 64);
  property(d, kHostCount, 1, 1, 64);
  property(d, kStage, 0, 1, 2);
  property(d, kHeaderMode, 1, 9, 4);                       // with every sync frame
  property(d, kSync, 2, 9, 2);
  if (rate) property(d, kBitRate, 2, 1, d->frameBits = wanted(d, rate));
  property(d, kRateControl, 1, 9, d->control);
  if (!rate) property(d, kQp, 2, 0xa, fixedQp(d) * 0x10101 | 7 << 24);
  property(d, kGop, 2, 1, (uint32_t)MIN2(gop, 1 << 20));
  if (avc) property(d, kCabac, 1, 1, !cavlc);
  property(d, kDeblocking, 1, 0xa, 0x60600);
  property(d, kBFrames, 1, 1, 0);
  property(d, kTimeRateControl, 1, 1, 1);                    // by the time of the frames: programs often do not tell the rate
  work(d, kArp);
  work(d, kBin);
  property(d, kComvCount, 1, 1, 4);
  work(d, kComv);
  work(d, kNonComv);
  work(d, kLine);
  work(d, kDpb);
  message(d, kStart, 3, 1, 0, NULL, 0);
  property(d, kFormat, 2, 9, d->depth == 10 ? 3 : 1);
  property(d, kRawSize, 2, 0xa, d->width << 16 | d->height);
  message(d, kCrop, 0, 2, 0xd, none, 2);
  const uint32_t stride = UPTO(d->width, 128), lines = UPTO(d->height, 32), layout[2] = {stride << 16 | lines, stride << 16 | lines / 2};
  message(d, kStride, 0, 2, 0xd, layout, 2);
  const uint32_t primaries = colorOf(d, picture, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimariesKey, CVColorPrimariesGetIntegerCodePointForString),
    transfer = colorOf(d, picture, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunctionKey, CVTransferFunctionGetIntegerCodePointForString),
    matrix = colorOf(d, picture, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrixKey, CVYCbCrMatrixGetIntegerCodePointForString);
  property(d, kColors, 2, 0xa, matrix | transfer << 8 | primaries << 16 | 1u << 24 | (uint32_t)full << 25 | 5u << 26 | 1u << 29);
  message(d, kStart, 3, 2, 0, NULL, 0);
  for (unsigned i = 0; i < kStreams && !d->failed; ++i) if (allocate(d, &d->streams[i], sizeOf(d, kStream))) buffer(d, 1, kStream, i, d->streams[i].iova, d->streams[i].bytes, 0, 0, 0);
  d->started = true;
  if (!d->failed && pthread_create(&d->thread, NULL, receive, d)) fail(d);
}
static OSStatus encode(VTVideoEncoderRef encoder, VTVideoEncoderFrame frame, CVPixelBufferRef picture, const CMTime *pts, const CMTime *duration, CFDictionaryRef options, VTEncodeInfoFlags *info)
{
  Encoder *d = of(encoder);
  if (!d->running || !picture) return kVTVideoEncoderMalfunctionErr;
  if (CVPixelBufferGetWidth(picture) != d->width || CVPixelBufferGetHeight(picture) != d->height || CVPixelBufferGetPlaneCount(picture) != 2) return kVTParameterErr;
  pthread_mutex_lock(&d->lock);
  if (!d->started) configure(d, picture);
  Frame *f = NULL;
  while (!d->failed) {
    for (unsigned i = 0; i < kFrames && !f; ++i) if (!d->frames[i].used && !d->frames[i].reading) f = &d->frames[i];
    if (f) break;
    if (!answer(d, 2000)) {LOG("the encoder does not answer"); fail(d);}
  }
  const uint32_t address = d->failed ? 0 : place(d, f, picture);
  if (address) {
    const double rate = bitRate(d), since = CMTIME_IS_NUMERIC(d->lastSync) && CMTIME_IS_NUMERIC(*pts) ? CMTimeGetSeconds(CMTimeSubtract(*pts, d->lastSync)) : 0;
    const double longest = numberOf(d, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 0);
    const uint32_t frames = (uint32_t)(frameRate(d) * 65536);
    if (d->control != kFixedQp && rate && wanted(d, rate) != d->frameBits) property(d, kBitRate, 2, 1, d->frameBits = wanted(d, rate));
    if (frames != d->rate) property(d, kFrameRate, 1, 8, d->rate = frames);
    const bool first = !d->time, sync = first || (longest > 0 && since >= longest) || CFDictionaryGetValue(d->properties, kVTCompressionPropertyKey_AllowTemporalCompression) == kCFBooleanFalse ||
      (options && CFDictionaryGetValue(options, kVTEncodeFrameOptionKey_ForceKeyFrame) == kCFBooleanTrue);
    if (sync) d->lastSync = *pts;
    if (first) d->base = *pts;
    if (sync && !first) property(d, kSync, 2, 9, 2);
    const double at = CMTIME_IS_NUMERIC(*pts) ? CMTimeGetSeconds(CMTimeSubtract(*pts, d->base)) * 1e9 + 1 : 0;
    f->frame = frame; f->pts = *pts; f->duration = *duration; f->time = d->time = MAX2((uint64_t)MAX2(at, 0), d->time + 1); f->used = f->reading = true;
    const uint32_t bytes = sizeOfFrame(d);
    buffer(d, 2, kRaw, (uint32_t)(f - d->frames), address, bytes, bytes, f->time, 0);
    if (info) *info |= kVTEncodeInfo_Asynchronous;
  } else if (f) release(f);
  pthread_mutex_unlock(&d->lock);
  return address ? noErr : kVTVideoEncoderMalfunctionErr;
}
static OSStatus complete(VTVideoEncoderRef encoder, const CMTime *until)
{
  (void)until;
  Encoder *d = of(encoder);
  if (!d->running) return noErr;
  pthread_mutex_lock(&d->lock);
  for (;;) {
    bool busy = false;
    for (unsigned i = 0; i < kFrames; ++i) busy |= d->frames[i].used;
    if (!busy || d->failed) break;
    if (!answer(d, 2000)) {LOG("frames are missing"); fail(d);}
  }
  pthread_mutex_unlock(&d->lock);
  dispatch_sync(d->queue, ^{});
  return noErr;
}
static OSStatus prepare(VTVideoEncoderRef encoder) {(void)encoder; return noErr;}
static OSStatus invalidate(CMBaseObjectRef object)
{
  Encoder *d = CMBaseObjectGetDerivedStorage(object);
  if (d->thread) {
    pthread_mutex_lock(&d->lock);
    d->closing = true;
    pthread_mutex_unlock(&d->lock);
    pthread_join(d->thread, NULL);
    d->thread = NULL;
  }
  if (d->port) IOServiceClose(d->port);                    // the encoder forgets the session, then the memory may go
  d->port = 0;
  if (d->queue) {
    for (unsigned i = 0; i < kFrames; ++i) if (d->frames[i].used) emit(d, &d->frames[i], kVTInvalidSessionErr, NULL);
    dispatch_sync(d->queue, ^{});
    dispatch_release(d->queue);
    d->queue = NULL;
  }
  d->running = false;
  for (unsigned i = 0; i < kWorking; ++i) if (d->working[i].memory) munmap(d->working[i].memory, d->working[i].bytes);
  for (unsigned i = 0; i < kStreams; ++i) if (d->streams[i].memory) munmap(d->streams[i].memory, d->streams[i].bytes);
  for (unsigned i = 0; i < kFrames; ++i) {release(&d->frames[i]); if (d->frames[i].copy.memory) munmap(d->frames[i].copy.memory, d->frames[i].copy.bytes);}
  for (unsigned i = 0; i < kSurfaces; ++i) if (d->surfaces[i].surface) CFRelease(d->surfaces[i].surface);
  memset(d->working, 0, sizeof d->working); memset(d->streams, 0, sizeof d->streams); memset(d->frames, 0, sizeof d->frames); memset(d->surfaces, 0, sizeof d->surfaces);
  if (d->format) CFRelease(d->format);
  d->format = NULL;
  return noErr;
}
static void finalize(CMBaseObjectRef object)
{
  Encoder *d = CMBaseObjectGetDerivedStorage(object);
  (void)invalidate(object);
  if (d->properties) CFRelease(d->properties);
  d->properties = NULL;
}
static CFStringRef copyDescription(CMBaseObjectRef object) {(void)object; return CFStringCreateCopy(NULL, CFSTR("Iris hardware encoder"));}

static OSStatus copyProperties(VTVideoEncoderRef encoder, CFDictionaryRef *out)
{
  const CFStringRef both[] = {kVTCompressionPropertyKey_ProfileLevel, kVTCompressionPropertyKey_AverageBitRate, kVTCompressionPropertyKey_ConstantBitRate, kVTCompressionPropertyKey_DataRateLimits,
    kVTCompressionPropertyKey_Quality, kVTCompressionPropertyKey_ExpectedFrameRate, kVTCompressionPropertyKey_MaxKeyFrameInterval, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
    kVTCompressionPropertyKey_AllowFrameReordering, kVTCompressionPropertyKey_AllowTemporalCompression, kVTCompressionPropertyKey_RealTime, kVTCompressionPropertyKey_MaxFrameDelayCount,
    kVTCompressionPropertyKey_MaximizePowerEfficiency, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kVTCompressionPropertyKey_ColorPrimaries, kVTCompressionPropertyKey_TransferFunction,
    kVTCompressionPropertyKey_YCbCrMatrix, kVTCompressionPropertyKey_PixelAspectRatio, kVTCompressionPropertyKey_CleanAperture, kVTCompressionPropertyKey_MasteringDisplayColorVolume,
    kVTCompressionPropertyKey_ContentLightLevelInfo, kVTCompressionPropertyKey_H264EntropyMode};
  const CFStringRef only[] = {kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, kVTCompressionPropertyKey_NumberOfPendingFrames};
  const void *key = kVTPropertyReadWriteStatusKey, *values[] = {kVTPropertyReadWriteStatus_ReadWrite, kVTPropertyReadWriteStatus_ReadOnly};
  CFDictionaryRef kinds[2];
  for (unsigned i = 0; i < 2; ++i) kinds[i] = CFDictionaryCreate(NULL, &key, &values[i], 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  for (size_t i = 0; i < sizeof both / sizeof *both - (of(encoder)->codec != kAvc); ++i) CFDictionarySetValue(all, both[i], kinds[0]);
  for (size_t i = 0; i < 2; ++i) CFDictionarySetValue(all, only[i], kinds[1]);
  CFRelease(kinds[0]); CFRelease(kinds[1]);
  *out = all;
  return noErr;
}
static OSStatus copyProperty(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *value)
{
  (void)allocator;
  Encoder *d = CMBaseObjectGetDerivedStorage(object);
  CFTypeRef *out = value;
  if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) {*out = CFRetain(kCFBooleanTrue); return noErr;}
  if (CFEqual(key, kVTCompressionPropertyKey_NumberOfPendingFrames)) {
    int32_t n = 0;
    for (unsigned i = 0; i < kFrames; ++i) n += d->frames[i].used;
    *out = CFNumberCreate(NULL, kCFNumberSInt32Type, &n);
    return noErr;
  }
  CFDictionaryRef all;
  copyProperties((VTVideoEncoderRef)object, &all);
  const bool known = CFDictionaryContainsKey(all, key);
  CFRelease(all);
  if (!known) return kVTPropertyNotSupportedErr;
  CFTypeRef v = CFDictionaryGetValue(d->properties, key);
  *out = v ? CFRetain(v) : NULL;
  return noErr;
}
static OSStatus setProperty(CMBaseObjectRef object, CFStringRef key, CFTypeRef value)
{
  Encoder *d = CMBaseObjectGetDerivedStorage(object);
  CFDictionaryRef all;
  copyProperties((VTVideoEncoderRef)object, &all);
  CFDictionaryRef kind = CFDictionaryGetValue(all, key);
  const bool known = kind != NULL, writable = known && CFEqual(CFDictionaryGetValue(kind, kVTPropertyReadWriteStatusKey), kVTPropertyReadWriteStatus_ReadWrite);
  CFRelease(all);
  if (!writable) return known ? kVTPropertyReadOnlyErr : kVTPropertyNotSupportedErr;
  const bool profile = CFEqual(key, kVTCompressionPropertyKey_ProfileLevel);
  if (profile && value) {
    char name[80] = "";
    if (CFGetTypeID(value) != CFStringGetTypeID() || !CFStringGetCString(value, name, sizeof name, kCFStringEncodingASCII)) return kVTParameterErr;
    if (d->codec == kAvc ? !strstr(name, "Baseline_") && !strstr(name, "Main_") && !strstr(name, "High_") : strcmp(name, "HEVC_Main_AutoLevel") && strcmp(name, "HEVC_Main10_AutoLevel"))
      return kVTPropertyNotSupportedErr;
  }
  if (d->running) pthread_mutex_lock(&d->lock);
  if (value && value != kCFNull) CFDictionarySetValue(d->properties, key, value); else CFDictionaryRemoveValue(d->properties, key);
  if (d->running) pthread_mutex_unlock(&d->lock);
  if (profile && d->running && !d->started) attributes(d);
  return noErr;
}

static const BaseClass kBase = {.version = 1, .size = sizeof(Encoder), .invalidate = invalidate, .finalize = finalize, .describe = copyDescription, .copy = copyProperty, .set = setProperty};
static const EncoderClass kEncoder = {.version = 2, .start = start, .encode = encode, .complete = complete, .properties = copyProperties, .prepare = prepare};
static const Class kClass = {NULL, &kBase, &kEncoder};

__attribute__((visibility("default"))) OSStatus DragonVideoEncoderCreate(FourCharCode codec, CFAllocatorRef allocator, VTVideoEncoderRef *out)
{
  const OSStatus status = CMDerivedObjectCreate(allocator, &kClass, VTVideoEncoderGetClassID(), (CMBaseObjectRef *)out);
  if (status) return status;
  of(*out)->codec = codec == kCMVideoCodecType_H264 ? kAvc : kHevc;
  of(*out)->properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  return noErr;
}
