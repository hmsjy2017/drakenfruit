// SPDX-License-Identifier: GPL-2.0-only
#include "lx_plat.h"
#include <net/mac80211.h>
#include "nw_qrtr.h"
int mhi_init_hook(void);
int nw_ath11k_init(void);
#include "nw_board.h"
#include "nw_mainline.h"
#include "nw_awdl_bridge.h"
#include "nw_events.h"
#include "nw_control_endpoint.h"

struct nw_wifi_stats nw_wifi_stats;
static struct ieee80211_hw *gHw;
static bool gCfg, gMac;
struct net_device *nw_cfg80211_primary(void);
int lx_init_cfg80211_init(void);
int lx_init_ieee80211_init(void);
void lx_exit_cfg80211_exit(void);
void lx_exit_ieee80211_exit(void);

void nw_wifi_hw_ready(struct ieee80211_hw *hw) { gHw = hw; }
// Rate and signal of the access point from station statistics mac80211.
static void link_refresh(void) {
  struct nw_wifi_status state; nw_wifi_status_get(&state);
  struct net_device *dev = nw_cfg80211_primary();
  if (state.state != NW_STA_UP || !dev) return;
  struct station_info *info = lx_alloc(sizeof *info, 1);
  if (!info) return;
  if (!cfg80211_get_station(dev, state.bssid, info)) {
    const struct rate_info *r = &info->txrate;
    const u8 phy = r->flags & RATE_INFO_FLAGS_HE_MCS ? NW_PHY_11AX : r->flags & RATE_INFO_FLAGS_VHT_MCS ? NW_PHY_11AC : r->flags & RATE_INFO_FLAGS_MCS ? NW_PHY_11N : state.freq_mhz >= 4900 ? NW_PHY_11A : NW_PHY_11G;
    const u8 width = r->bw == RATE_INFO_BW_160 ? NW_BW_160 : r->bw == RATE_INFO_BW_80 ? NW_BW_80 : r->bw == RATE_INFO_BW_40 ? NW_BW_40 : NW_BW_20;
    if (info->filled & BIT_ULL(NL80211_STA_INFO_TX_BITRATE))
      nw_mainline_link_info_update(state.bssid, cfg80211_calculate_bitrate((struct rate_info *)r), phy, r->mcs, r->nss ? r->nss : 1, width);
    if (info->filled & BIT_ULL(NL80211_STA_INFO_SIGNAL_AVG)) nw_mainline_signal_update(state.bssid, info->signal_avg);
    else if (info->filled & BIT_ULL(NL80211_STA_INFO_SIGNAL)) nw_mainline_signal_update(state.bssid, info->signal);
  }
  cfg80211_sinfo_release_content(info); lx_free(info);
}
void nw_wifi_link_state(char *text, int size) {
  struct nw_wifi_status s; nw_wifi_status_get(&s);
  snprintf(text, size, "freq %u rssi %d rate %u mcs %u nss %u bw %u", s.freq_mhz, s.signal_dbm, s.tx_rate_100kbps, s.mcs, s.nss, s.bw_code);
}
static char gCountry[3] = "XX";
void nw_wifi_country_get(char cc[3]) { memcpy(cc, gCountry, 3); }
size_t nw_wifi_diag_summary(char *text, size_t size) { if (size) text[0] = 0; return 0; }
void nw_wifi_tx_reasons(char *text, int size) { if (size) text[0] = 0; }
int nw_wifi_m3_request(int enter) { (void)enter; return 0; }
int nw_wifi_m3_state(void) { return NW_M3_AWAKE; }

void nw_wifi_irq_mode(int delivered) { lx_irq_polling(!delivered); }
void nw_wifi_poll(void) { nw_mainline_poll(); nw_wifi_control_poll(); }
void nw_wifi_irq_pending(uint32_t vectors) { if (!nw_board) return;
  while (vectors) {
    unsigned bit = __builtin_ctz(vectors);
    vectors &= vectors - 1;
    lx_irq_raise(nw_board->irq_base + bit);
  } }
unsigned nw_wifi_wait_ms(unsigned maximum) {
  if (nw_mainline_pending() || nw_wifi_control_pending()) return 0;
  const unsigned bounded = nw_mainline_next_wait_ms(maximum);
  return bounded ? lx_next_wait_ms(bounded) : 0;
}
void nw_wifi_set_platform(const struct lx_platform *p) { lx_plat = p; }

int nw_wifi_start(const struct lx_platform *p, const struct nw_board *b) {
  lx_plat = p; nw_board = b;
  nw_wifi_buffer_pool_configure(12 << 20);
  lx_root_init(); nw_qrtr_init();
  int r = nw_mainline_init();
  if (!r) { r = lx_init_cfg80211_init(); gCfg = !r; }
  if (!r) { r = lx_init_ieee80211_init(); gMac = !r; }
  nw_wifi_stats.stage = 1;
  if (!r) r = mhi_init_hook();
  if (!r) r = nw_qrtr_mhi_register();
  if (!r) r = nw_ath11k_init();
  if (r) { nw_wifi_stats.last_err = r; lx_log(3, "wifi: driver start failed: %d", r); return r; }
  if (nw_wifi_stats.stage < 2) nw_wifi_stats.stage = 2;
  lx_log(5, "ath11k: PCI probe completed, stage %u", nw_wifi_stats.stage);
  return 0;
}
int nw_wifi_step(void) {
  static unsigned last; static u64 next;
  nw_wifi_control_poll(); lx_pump(); nw_mainline_run();
  if (gHw && lx_now_ms() >= next) {
    next = lx_now_ms() + 1000;
    link_refresh();
    const struct ieee80211_regdomain *rd = rcu_dereference_rtnl(gHw->wiphy->regd);
    if (rd && rd->alpha2[0] >= 'A' && memcmp(gCountry, rd->alpha2, 2)) { memcpy(gCountry, rd->alpha2, 2); nw_awdl_bridge_notify_country(gCountry); }
  }
  const bool moved = nw_wifi_stats.frames != last; last = nw_wifi_stats.frames;
  return moved || nw_mainline_pending() || nw_wifi_control_pending() || !lx_next_wait_ms(1000);
}
void nw_wifi_stop(void) {   // the module runs until power-off
  nw_mainline_shutdown(); nw_wifi_control_shutdown();
}
