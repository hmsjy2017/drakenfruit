// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bluetooth: bridge between /dev/cu.BLTH, where bluetoothd expects an H4 controller (qbt_tty.c of QcaBluetooth), and the daemon
// bluetooth/dragonbt.c, which talks to the module over USB. The daemon connects to a control socket and reports the address and firmware.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/thread_call.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/errno.h>
#include "qbt_transport.h"
extern "C" void qbt_transport_power_result(bool enabled, int error, const char *firmware, uint32_t speed);

namespace {
constexpr uint32_t kSpeed = 3200000;
struct Ready { uint8_t address[6]; char firmware[58]; };   // same as in bluetooth/dragonbt.c
kern_ctl_ref gControl;
uint32_t gUnit;
volatile bool gReady, gAbsent;
thread_call_t gSender;

void send(void *, void *)
{
  static uint8_t data[2048];
  for (size_t room; gReady && !ctl_getenqueuespace(gControl, gUnit, &room) && room > sizeof data;) {
    const uint32_t bytes = qbt_transport_tx_take(data, sizeof data);
    if (!bytes) break;
    ctl_enqueuedata(gControl, gUnit, data, bytes, CTL_DATA_EOR);
  }
}

// bluetoothd recognizes the controller by a device tree node and a service of the same name.
void publish(const uint8_t address[6])
{
  static IOService *radio;
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) { chosen->setProperty("mac-address-bluetooth0", const_cast<uint8_t *>(address), 6); chosen->release(); }
  if (IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane)) { node->setProperty("local-mac-address", const_cast<uint8_t *>(address), 6); node->release(); }
  if (radio) return;
  radio = new IOService;
  if (!radio || !radio->init()) return;
  uint32_t encoding = 1, speed = kSpeed;
  radio->setName("bluetooth");
  radio->setProperty("device_type", "bluetooth");
  radio->setProperty("transport-encoding", &encoding, sizeof encoding);
  radio->setProperty("transport-speed", &speed, sizeof speed);
  radio->setProperty("local-mac-address", const_cast<uint8_t *>(address), 6);
  if (radio->attach(IOService::getPlatform())) radio->registerService();
}
}

// No module in the slot. bluetoothd has to hear it at once: programs that ask before its 30 s are over never get an answer, and
// Setup Assistant stays black.
extern "C" void dragon_bluetooth_absent(void)
{
  gAbsent = true;
  qbt_transport_power_result(true, ENXIO, nullptr, kSpeed);
}

extern "C" void dragon_bluetooth_probe(void)
{
  static const qbt_transport_ops transport = {nullptr, [](void *) { thread_call_enter(gSender); },
    // bluetoothd waits for the daemon while it is absent (up to 30 s)
    [](void *, bool on) -> int { if (gReady) qbt_transport_power_result(on, 0, nullptr, kSpeed); else if (gAbsent) return ENXIO; return 0; }};
  kern_ctl_reg control{};
  strlcpy(control.ctl_name, "dev.q8b.bluetooth", sizeof control.ctl_name);
  control.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
  control.ctl_sendsize = control.ctl_recvsize = 64 << 10;
  control.ctl_connect = [](kern_ctl_ref, sockaddr_ctl *address, void **) -> errno_t {
    if (gUnit) return EBUSY;
    gUnit = address->sc_unit;
    return 0;
  };
  control.ctl_disconnect = [](kern_ctl_ref, uint32_t, void *) -> errno_t {
    gReady = false;
    thread_call_cancel_wait(gSender);
    gUnit = 0;
    qbt_transport_power_result(true, ENXIO, nullptr, kSpeed);
    return 0;
  };
  control.ctl_setopt = [](kern_ctl_ref, uint32_t, void *, int, void *data, size_t bytes) -> errno_t {
    if (bytes != sizeof(Ready)) return EINVAL;
    auto *ready = static_cast<Ready *>(data);
    ready->firmware[sizeof ready->firmware - 1] = 0;
    publish(ready->address);
    gReady = true;
    qbt_transport_power_result(true, 0, ready->firmware, kSpeed);
    return 0;
  };
  control.ctl_send = [](kern_ctl_ref, uint32_t, void *, mbuf_t packet, int) -> errno_t {
    for (mbuf_t part = packet; part; part = mbuf_next(part)) {
      auto *data = static_cast<const uint8_t *>(mbuf_data(part));
      for (uint32_t left = uint32_t(mbuf_len(part)); left && gReady;) {
        const uint32_t taken = qbt_transport_receive(data, left);
        data += taken; left -= taken;
        if (left) IOSleep(1);          // bluetoothd has not read the previous data yet
      }
    }
    mbuf_freem(packet);
    return 0;
  };
  control.ctl_rcvd = [](kern_ctl_ref, uint32_t, void *, int) { thread_call_enter(gSender); };
  gSender = thread_call_allocate_with_options(send, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
  const int error = gSender ? qbt_transport_init(&transport) : ENOMEM;
  if (error || ctl_register(&control, &gControl)) IOLog("DragonBluetooth: not started (%d)\n", error);
}
