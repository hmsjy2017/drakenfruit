// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test. Link dispatch.c with -ffunction-sections and -Wl,--gc-sections.
#include <assert.h>
#include "nw_abi.h"
#include "dispatch.h"

struct nw_wifi_stats mt76_nw_wifi_stats = {.stage = 4};
struct nw_wifi_stats ath11k_nw_wifi_stats = {.stage = 5};
int mt76_nw_wifi_step(void) { return 11; }
int ath11k_nw_wifi_step(void) { return 22; }
int mt76_nw_awdl_bridge_moving(void) { return 1; }
int nwk_nw_awdl_bridge_moving(void);
static uint32_t mt_irq, ath_irq;
void mt76_nw_wifi_irq_pending(uint32_t v) { mt_irq = v; }
void ath11k_nw_wifi_irq_pending(uint32_t v) { ath_irq = v; }

int main(void)
{
    assert(dragon_wifi_select(0xffffffff, 0xffffffff) == DRAGON_WIFI_UNKNOWN);
    assert(dragon_wifi_select(0x110317cb, 0x1234105b) == DRAGON_WIFI_UNKNOWN);
    assert(dragon_wifi_select(0x061614c3, 0) == DRAGON_WIFI_MT7922);
    assert(dragon_wifi_stage() == 4 && nw_wifi_step() == 11);
    assert(dragon_wifi_select(0x792214c3, 0) == DRAGON_WIFI_MT7922);
    assert(nwk_nw_awdl_bridge_moving() == 1);
    nw_wifi_irq_pending(1);
    assert(mt_irq == 1 && ath_irq == 0);
    assert(dragon_wifi_select(0x110317cb, 0xe0ce105b) == DRAGON_WIFI_NFA765);
    assert(dragon_wifi_stage() == 5 && nw_wifi_step() == 22);
    assert(nwk_nw_awdl_bridge_moving() == 0);
    nw_wifi_irq_pending(8);
    assert(mt_irq == 1 && ath_irq == 8);
    return 0;
}
