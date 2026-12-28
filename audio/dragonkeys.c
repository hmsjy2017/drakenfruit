// SPDX-License-Identifier: BSD-2-Clause-Patent
// dragonkeys: the power button and the buttons of a wired headset as keys. The kernel sends a message, macOS takes keys only from a HID device.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hidsystem/IOHIDUserDevice.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <time.h>
#include "DragonAudioAbi.h"

static const uint8_t kDescriptor[] = {
  0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x05,   // Consumer Control, five one-bit keys
  0x09, 0xcd, 0x09, 0xcf, 0x09, 0xe9, 0x09, 0xea, 0x09, 0x30, 0x81, 0x02,               // play/pause, voice, volume up, volume down, power
  0x95, 0x03, 0x81, 0x01, 0xc0};
static IOHIDUserDeviceRef gKeys;
static IONotificationPortRef gPort;

static void press(uint8_t report) { IOHIDUserDeviceHandleReportWithTimeStamp(gKeys, mach_absolute_time(), &report, 1); }
static void pressed(void *context, io_service_t service, natural_t type, void *argument)
{
  (void)context; (void)service; (void)argument;
  const natural_t button = type - iokit_vendor_specific_msg(DRAGON_BUTTON);
  static uint64_t down;
  if (button == 5) {                                       // power goes down and up by itself: macOS counts how long it is held
    down = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    press(16);
  } else if (button == 6) {                                // and ignores less than 0.35 s, but a tap is usually shorter
    const uint64_t held = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - down, least = 400 * NSEC_PER_MSEC;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, held < least ? (int64_t)(least - held) : 0), dispatch_get_main_queue(), ^{ press(0); });
  }
  else if (button >= 1 && button <= 4) { press((uint8_t)(1u << (button - 1))); press(0); }
}

int main(void)
{
  CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFDataRef descriptor = CFDataCreate(NULL, kDescriptor, sizeof kDescriptor);
  CFDictionarySetValue(properties, CFSTR("ReportDescriptor"), descriptor);
  CFDictionarySetValue(properties, CFSTR("Product"), CFSTR("Dragon Buttons"));
  CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("Audio"));
  gKeys = IOHIDUserDeviceCreateWithProperties(NULL, properties, 0);
  if (!gKeys) { fprintf(stderr, "dragonkeys: no HID device\n"); return 1; }
  IOHIDUserDeviceSetDispatchQueue(gKeys, dispatch_get_main_queue());
  IOHIDUserDeviceActivate(gKeys);
  gPort = IONotificationPortCreate(kIOMainPortDefault);
  IONotificationPortSetDispatchQueue(gPort, dispatch_get_main_queue());
  io_object_t notification;
  if (IOServiceAddInterestNotification(gPort, IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpert")), kIOGeneralInterest, pressed, NULL, &notification)) return 1;
  dispatch_main();
}
