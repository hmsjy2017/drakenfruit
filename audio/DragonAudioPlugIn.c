// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreAudio plug-in: HDMI, DisplayPort, Headphones and Headset Microphone (3.5 mm) devices on top of the DragonAudio driver. The ring is shared with the DSP, the clock is the periods it has completed.
#include <CoreAudio/AudioServerPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <string.h>
#include "DragonAudioAbi.h"

#define RATE 48000.0
#define MIN_DB (-48.0f)
enum { kPlugIn = kAudioObjectPlugInObject, kDevice = 16, kStream, kVolume, kMute, kDevices = 4 };   // object number: kDevice + 16 * device
typedef struct {
  io_connect_t connect;
  volatile struct DragonAudioShared *shared;
  UInt32 users, muted, present;
  Float32 volume;
  CFStringRef name;
} Device;
static Device gDevices[kDevices] = {{.volume = 1}, {.volume = 1}, {.volume = 0.5}, {.volume = 1}};
static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static IONotificationPortRef gPort;

static void changed(AudioObjectID object, AudioObjectPropertySelector selector)
{
  const AudioObjectPropertyAddress address = {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  gHost->PropertiesChanged(gHost, object, 1, &address);
}

// Something was plugged into the jack or pulled out. The object stays, the audio server stops it by itself.
static void replugged(void *context, io_service_t service, natural_t type, void *argument)
{
  (void)service; (void)type; (void)argument;
  Device *d = context;
  const UInt32 present = d->shared->present;
  if (present == d->present) return;
  d->present = present;
  changed(kPlugIn, kAudioPlugInPropertyDeviceList);
}

// The driver appears when the DSP is ready, later than the audio server starts.
static void appeared(void *context, io_iterator_t services)
{
  (void)context;
  for (io_service_t service; (service = IOIteratorNext(services)); IOObjectRelease(service)) {
    CFNumberRef number = IORegistryEntryCreateCFProperty(service, CFSTR("index"), NULL, 0);
    CFStringRef name = IORegistryEntryCreateCFProperty(service, CFSTR("name"), NULL, 0);
    SInt32 index = -1;
    if (number) CFNumberGetValue(number, kCFNumberSInt32Type, &index);
    if (number) CFRelease(number);
    if (index < 0 || index >= kDevices || !name || gDevices[index].shared) { if (name) CFRelease(name); continue; }
    Device *d = &gDevices[index];
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    if (IOServiceOpen(service, mach_task_self(), 0, &d->connect)) continue;
    if (IOConnectMapMemory64(d->connect, 0, mach_task_self(), &address, &size, kIOMapAnywhere) || size < DRAGON_AUDIO_BYTES) { IOServiceClose(d->connect); continue; }
    d->name = name;
    d->shared = (volatile struct DragonAudioShared *)(uintptr_t)address;
    io_object_t notification;
    IOServiceAddInterestNotification(gPort, service, kIOGeneralInterest, replugged, d, &notification);
    replugged(d, 0, 0, NULL);
  }
}

static ULONG AddRef(void *self) { (void)self; return 1; }
static ULONG Release(void *self) { (void)self; return 1; }

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host)
{
  (void)driver;
  gHost = host;
  gPort = IONotificationPortCreate(kIOMainPortDefault);
  IONotificationPortSetDispatchQueue(gPort, dispatch_queue_create("DragonAudio", NULL));
  io_iterator_t services = 0;
  if (!IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification, IOServiceMatching(DRAGON_AUDIO_CLASS), appeared, NULL, &services)) appeared(NULL, services);
  return 0;
}
static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef a, const AudioServerPlugInClientInfo *c, AudioObjectID *o) { (void)d; (void)a; (void)c; (void)o; return kAudioHardwareUnsupportedOperationError; }
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o) { (void)d; (void)o; return kAudioHardwareUnsupportedOperationError; }
static OSStatus Client(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c) { (void)d; (void)o; (void)c; return 0; }
static OSStatus Configuration(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i) { (void)d; (void)o; (void)a; (void)i; return 0; }

static Device *device(AudioObjectID object) { return object >= kDevice && object < kDevice + 16 * kDevices && gDevices[(object - kDevice) / 16].shared ? &gDevices[(object - kDevice) / 16] : NULL; }
static Boolean isInput(const Device *d) { return d == gDevices + DRAGON_AUDIO_MICROPHONE; }
static Float32 decibels(Float32 scalar) { return scalar <= 0 ? MIN_DB : MIN_DB * (1 - scalar); }
static Float32 scalar(Float32 value) { return fminf(fmaxf(1 - value / MIN_DB, 0), 1); }

#define REPLY(type, ...) do { if (room < sizeof(type)) return kAudioHardwareBadPropertySizeError; *(type *)out = (__VA_ARGS__); *size = sizeof(type); return 0; } while (0)
#define TEXT(value) REPLY(CFStringRef, CFRetain(value))

static OSStatus Get(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qualifierSize, const void *qualifier,
  UInt32 room, UInt32 *size, void *out)
{
  (void)driver; (void)pid;
  const AudioObjectPropertySelector s = a->mSelector;
  AudioObjectID *list = out;
  UInt32 count = 0;
  if (object == kPlugIn) switch (s) {
    case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioPlugInClassID);
    case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer: TEXT(CFSTR("Dragon Q8B"));
    case kAudioPlugInPropertyResourceBundle: TEXT(CFSTR(""));
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
      for (UInt32 i = 0; i < kDevices && (count + 1) * sizeof(AudioObjectID) <= room; ++i) if (gDevices[i].present) list[count++] = kDevice + 16 * i;
      *size = count * sizeof(AudioObjectID);
      return 0;
    case kAudioObjectPropertyCustomPropertyInfoList: case kAudioPlugInPropertyBoxList: case kAudioPlugInPropertyClockDeviceList: *size = 0; return 0;
    case kAudioPlugInPropertyTranslateUIDToDevice:
      for (UInt32 i = 0; i < kDevices && qualifierSize == sizeof(CFStringRef); ++i)
        if (gDevices[i].present && CFEqual(*(const CFStringRef *)qualifier, gDevices[i].name)) REPLY(AudioObjectID, kDevice + 16 * i);
      REPLY(AudioObjectID, kAudioObjectUnknown);
    default: return kAudioHardwareUnknownPropertyError;
  }
  Device *d = device(object);
  if (!d) return kAudioHardwareBadObjectError;
  const AudioObjectID base = kDevice + 16 * (UInt32)(d - gDevices);
  const Boolean input = isInput(d);
  const UInt32 channels = input ? 1 : 2;
  const AudioStreamBasicDescription format = {RATE, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked, 4 * channels, 1, 4 * channels, channels, 32, 0};
  if (s == kAudioObjectPropertyCustomPropertyInfoList) { *size = 0; return 0; }
  if (s == kAudioObjectPropertyBaseClass) REPLY(AudioClassID, object == base + kVolume - kDevice ? kAudioLevelControlClassID : object == base + kMute - kDevice ? kAudioBooleanControlClassID : kAudioObjectClassID);
  if (s == kAudioObjectPropertyOwner) REPLY(AudioObjectID, object == base ? kPlugIn : base);
  switch (object - base + kDevice) {
  case kDevice: switch (s) {
    case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
    case kAudioObjectPropertyName: case kAudioObjectPropertyModelName: case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID: TEXT(d->name);
    case kAudioObjectPropertyManufacturer: TEXT(CFSTR("Dragon Q8B"));
    case kAudioDevicePropertyConfigurationApplication: TEXT(CFSTR("com.apple.audio.AudioMIDISetup"));
    case kAudioDevicePropertyTransportType: REPLY(UInt32, d == gDevices ? kAudioDeviceTransportTypeHDMI : d == gDevices + 1 ? kAudioDeviceTransportTypeDisplayPort : kAudioDeviceTransportTypeBuiltIn);
    case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, base);
    case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyIsHidden: REPLY(UInt32, 0);
    case kAudioDevicePropertyDeviceIsAlive: REPLY(UInt32, d->present);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice: case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 1);
    case kAudioDevicePropertyDeviceIsRunning: REPLY(UInt32, d->users > 0);
    case kAudioDevicePropertyLatency: REPLY(UInt32, 0);
    case kAudioDevicePropertySafetyOffset: REPLY(UInt32, (a->mScope == kAudioObjectPropertyScopeInput) != input ? 0 : input ? 2 * DRAGON_AUDIO_PERIOD : DRAGON_AUDIO_SAFETY);   // DSP hands a recorded period over as a whole
    case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, RATE);
    case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, (AudioValueRange){RATE, RATE});
    case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UInt32, DRAGON_AUDIO_FRAMES);
    case kAudioDevicePropertyPreferredChannelsForStereo:
      if (room < 8) return kAudioHardwareBadPropertySizeError;
      ((UInt32 *)out)[0] = 1; ((UInt32 *)out)[1] = channels; *size = 8;
      return 0;
    case kAudioDevicePropertyPreferredChannelLayout: {
      const UInt32 bytes = offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription);
      if (room < bytes) return kAudioHardwareBadPropertySizeError;
      AudioChannelLayout *layout = memset(out, 0, bytes);
      layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
      layout->mNumberChannelDescriptions = channels;
      layout->mChannelDescriptions[0].mChannelLabel = input ? kAudioChannelLabel_Mono : kAudioChannelLabel_Left;
      if (!input) layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
      *size = bytes;
      return 0;
    }
    case kAudioObjectPropertyOwnedObjects: case kAudioDevicePropertyStreams: case kAudioObjectPropertyControlList:
      if (a->mScope != (input ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput)) for (UInt32 i = s == kAudioObjectPropertyControlList ? kVolume : kStream; i <= (s == kAudioDevicePropertyStreams ? kStream : kMute); ++i)
        if ((count + 1) * sizeof(AudioObjectID) <= room) list[count++] = base + i - kDevice;
      *size = count * sizeof(AudioObjectID);
      return 0;
    default: return kAudioHardwareUnknownPropertyError;
  }
  case kStream: switch (s) {
    case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioStreamClassID);
    case kAudioObjectPropertyName: TEXT(d->name);
    case kAudioObjectPropertyOwnedObjects: *size = 0; return 0;
    case kAudioStreamPropertyIsActive: case kAudioStreamPropertyStartingChannel: REPLY(UInt32, 1);
    case kAudioStreamPropertyDirection: REPLY(UInt32, input);
    case kAudioStreamPropertyLatency: REPLY(UInt32, 0);
    case kAudioStreamPropertyTerminalType: REPLY(UInt32, d == gDevices ? kAudioStreamTerminalTypeHDMI : d == gDevices + 1 ? kAudioStreamTerminalTypeDisplayPort : input ? kAudioStreamTerminalTypeHeadsetMicrophone : kAudioStreamTerminalTypeHeadphones);
    case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat: REPLY(AudioStreamBasicDescription, format);
    case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats: REPLY(AudioStreamRangedDescription, (AudioStreamRangedDescription){format, {RATE, RATE}});
    default: return kAudioHardwareUnknownPropertyError;
  }
  case kVolume: case kMute: switch (s) {
    case kAudioObjectPropertyClass: REPLY(AudioClassID, object - base + kDevice == kVolume ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
    case kAudioObjectPropertyOwnedObjects: *size = 0; return 0;
    case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
    case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
    case kAudioBooleanControlPropertyValue: REPLY(UInt32, d->muted);
    case kAudioLevelControlPropertyScalarValue: REPLY(Float32, d->volume);
    case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, decibels(d->volume));
    case kAudioLevelControlPropertyDecibelRange: REPLY(AudioValueRange, (AudioValueRange){MIN_DB, 0});
    case kAudioLevelControlPropertyConvertScalarToDecibels: REPLY(Float32, decibels(*(Float32 *)out));
    case kAudioLevelControlPropertyConvertDecibelsToScalar: REPLY(Float32, scalar(*(Float32 *)out));
    default: return kAudioHardwareUnknownPropertyError;
  }
  default: return kAudioHardwareBadObjectError;
  }
}

static OSStatus DataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qualifierSize, const void *qualifier, UInt32 *size)
{
  UInt8 scratch[512] = {0};
  UInt32 written = 0;
  const OSStatus result = Get(driver, object, pid, a, qualifierSize, qualifier, sizeof scratch, &written, scratch);
  if (!result) *size = written;
  return result;
}
static Boolean Has(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *a)
{
  UInt32 size;
  return DataSize(driver, object, pid, a, 0, NULL, &size) == 0;
}
static OSStatus Settable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out)
{
  if (!Has(driver, object, pid, a)) return kAudioHardwareUnknownPropertyError;
  const AudioObjectPropertySelector s = a->mSelector;
  *out = s == kAudioLevelControlPropertyScalarValue || s == kAudioLevelControlPropertyDecibelValue || s == kAudioBooleanControlPropertyValue ||
    s == kAudioStreamPropertyVirtualFormat || s == kAudioStreamPropertyPhysicalFormat || s == kAudioDevicePropertyNominalSampleRate || s == kAudioStreamPropertyIsActive;
  return 0;
}
static OSStatus Set(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qualifierSize, const void *qualifier, UInt32 size, const void *data)
{
  (void)driver; (void)pid; (void)qualifierSize; (void)qualifier;
  Device *d = device(object);
  if (!d) return kAudioHardwareBadObjectError;
  switch (a->mSelector) {
  case kAudioLevelControlPropertyScalarValue: case kAudioLevelControlPropertyDecibelValue:
    if (size < 4) return kAudioHardwareBadPropertySizeError;
    d->volume = a->mSelector == kAudioLevelControlPropertyDecibelValue ? scalar(*(const Float32 *)data) : fminf(fmaxf(*(const Float32 *)data, 0), 1);
    changed(object, kAudioLevelControlPropertyScalarValue);
    changed(object, kAudioLevelControlPropertyDecibelValue);
    return 0;
  case kAudioBooleanControlPropertyValue:
    if (size < 4) return kAudioHardwareBadPropertySizeError;
    d->muted = *(const UInt32 *)data != 0;
    changed(object, kAudioBooleanControlPropertyValue);
    return 0;
  case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat: {
    const AudioStreamBasicDescription *f = data;
    return size >= sizeof *f && f->mSampleRate == RATE && f->mChannelsPerFrame == (isInput(d) ? 1 : 2) ? 0 : kAudioDeviceUnsupportedFormatError;
  }
  case kAudioDevicePropertyNominalSampleRate: return *(const Float64 *)data == RATE ? 0 : kAudioDeviceUnsupportedFormatError;
  case kAudioStreamPropertyIsActive: return 0;
  default: return kAudioHardwareUnknownPropertyError;
  }
}

static OSStatus StartIO(AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client)
{
  (void)driver; (void)client;
  Device *d = device(object);
  if (!d) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  const kern_return_t result = d->users ? 0 : IOConnectCallScalarMethod(d->connect, DragonAudioStart, NULL, 0, NULL, NULL);
  if (!result) ++d->users;
  pthread_mutex_unlock(&gLock);
  return result ? kAudioHardwareNotRunningError : 0;
}
static OSStatus StopIO(AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client)
{
  (void)driver; (void)client;
  Device *d = device(object);
  if (!d) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (d->users && !--d->users) IOConnectCallScalarMethod(d->connect, DragonAudioStop, NULL, 0, NULL, NULL);
  pthread_mutex_unlock(&gLock);
  return 0;
}
static OSStatus ZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client, Float64 *sample, UInt64 *host, UInt64 *seed)
{
  (void)driver; (void)client;
  Device *d = device(object);
  if (!d) return kAudioHardwareBadObjectError;
  UInt32 sequence;
  do {
    sequence = d->shared->sequence;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *sample = (Float64)d->shared->sample;
    *host = d->shared->host;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
  } while ((sequence & 1) || sequence != d->shared->sequence);
  *seed = 1;
  return 0;
}
static OSStatus WillDo(AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client, UInt32 operation, Boolean *will, Boolean *inPlace)
{
  (void)driver; (void)client;
  const Device *d = device(object);
  *will = d && operation == (isInput(d) ? kAudioServerPlugInIOOperationReadInput : kAudioServerPlugInIOOperationWriteMix);
  *inPlace = true;
  return 0;
}
static OSStatus Boundary(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 c, UInt32 p, UInt32 f, const AudioServerPlugInIOCycleInfo *i) { (void)d; (void)o; (void)c; (void)p; (void)f; (void)i; return 0; }
static OSStatus DoIO(AudioServerPlugInDriverRef driver, AudioObjectID object, AudioObjectID stream, UInt32 client, UInt32 operation, UInt32 frames,
  const AudioServerPlugInIOCycleInfo *info, void *main, void *secondary)
{
  (void)driver; (void)stream; (void)client; (void)secondary;
  Device *d = device(object);
  if (!d) return 0;
  int16_t *ring = (int16_t *)((uintptr_t)d->shared + DRAGON_AUDIO_RING);
  const Float32 gain = d->muted || d->volume <= 0 ? 0 : 32767 * powf(10, decibels(d->volume) / 20);
  if (operation == kAudioServerPlugInIOOperationReadInput) {
    Float32 *to = main;                                    // the second channel is empty
    for (UInt64 i = 0, at = (UInt64)info->mInputTime.mSampleTime; i < frames; ++i) to[i] = ring[2 * ((at + i) % DRAGON_AUDIO_FRAMES)] * gain / (32767 * 32768.0f);
    return 0;
  }
  if (operation != kAudioServerPlugInIOOperationWriteMix) return 0;
  const Float32 *in = main;
  UInt64 at = (UInt64)info->mOutputTime.mSampleTime % DRAGON_AUDIO_FRAMES;
  for (UInt32 i = 0; i < frames; ++i, at = at + 1 == DRAGON_AUDIO_FRAMES ? 0 : at + 1)
    for (UInt32 c = 0; c < 2; ++c) ring[2 * at + c] = (int16_t)lrintf(fminf(fmaxf(*in++ * gain, -32768), 32767));
  return 0;
}

static HRESULT Query(void *self, REFIID id, LPVOID *out);
static AudioServerPlugInDriverInterface gInterface = {NULL, Query, AddRef, Release, Initialize, CreateDevice, DestroyDevice, Client, Client, Configuration, Configuration,
  Has, Settable, DataSize, Get, Set, StartIO, StopIO, ZeroTimeStamp, WillDo, Boundary, DoIO, Boundary};
static AudioServerPlugInDriverInterface *gDriver = &gInterface;

static HRESULT Query(void *self, REFIID id, LPVOID *out)
{
  (void)self;
  CFUUIDRef wanted = CFUUIDCreateFromUUIDBytes(NULL, id);
  const Boolean known = CFEqual(wanted, IUnknownUUID) || CFEqual(wanted, kAudioServerPlugInDriverInterfaceUUID);
  CFRelease(wanted);
  *out = known ? &gDriver : NULL;
  return known ? S_OK : E_NOINTERFACE;
}

__attribute__((visibility("default"))) void *DragonAudioCreate(CFAllocatorRef allocator, CFUUIDRef type)
{
  (void)allocator;
  return CFEqual(type, kAudioServerPlugInTypeUUID) ? &gDriver : NULL;
}
