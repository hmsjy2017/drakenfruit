// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { DRAGON_WIFI_UNKNOWN, DRAGON_WIFI_MT7922, DRAGON_WIFI_NFA765 };
int dragon_wifi_select(uint32_t id, uint32_t subsystem);
unsigned dragon_wifi_stage(void);
#ifdef __cplusplus
}
#endif
