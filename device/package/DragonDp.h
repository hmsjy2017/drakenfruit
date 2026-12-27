// SPDX-License-Identifier: GPL-2.0-only
// DisplayPort link on the USB-C ports: 0 - MDSS0 DP0, 1 - DP1. All calls come from one thread.
#pragma once
#include "ShengDpCore.h"
extern "C" {
bool dragon_dp_map(void);
void dragon_dp_select(unsigned connector);                          // the other calls refer to it
bool dragon_dp_live(void);                                          // the firmware brought up the link and the clocks are running
bool dragon_dp_describe(ShengDpEdidInfo *info, uint32_t *serial);   // EDID over a working AUX
bool dragon_dp_connect(bool reverse, unsigned lanes, ShengDpEdidInfo *info, uint32_t *serial, ShengDpTiming *mode);
bool dragon_dp_video(void);                                         // after INTF starts
bool dragon_dp_good(void);                                          // the monitor keeps the link
void dragon_dp_down(bool unplugged);                                // INTF already stopped
}
