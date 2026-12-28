// SPDX-License-Identifier: GPL-2.0-only
// DisplayPort links: USB-C ports 0 - MDSS0 DP0, 1 - DP1, and 2 - DP2, the HDMI converter. One call at a time.
#pragma once
#include "ShengDpCore.h"
extern "C" {
bool dragon_dp_map(void);
void dragon_dp_select(unsigned connector);                          // the other calls refer to it
bool dragon_dp_live(void);                                          // the firmware brought up the link and the clocks are running
bool dragon_dp_describe(ShengDpEdidInfo *info, uint32_t *serial);   // EDID over a working AUX
bool dragon_dp_connect(bool reverse, unsigned lanes, ShengDpEdidInfo *info, uint32_t *serial, ShengDpTiming *mode);   // mode: the wanted one, or zeros
void dragon_dp_bridge_reset(void);
unsigned dragon_dp_speed(unsigned connector);
unsigned dragon_dp_hotplug(void);
bool dragon_dp_video(void);                                         // after INTF starts
bool dragon_dp_good(void);                                          // the monitor keeps the link
void dragon_dp_sleep(void);                                         // the monitor turns itself off, the pixel clock goes on for INTF; dragon_dp_connect() ends it
void dragon_dp_down(bool unplugged);                                // INTF already stopped
}
