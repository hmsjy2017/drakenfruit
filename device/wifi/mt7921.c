// SPDX-License-Identifier: GPL-2.0-only
// Start of cfg80211/mac80211 and the mt7921e driver on the Ath12kWifi shim: the board's PCI bus, receive buffers, link state.
#include "lx_plat.h"
#include "mt792x.h"
#include "nw_board.h"
#include "nw_mainline.h"
#include "nw_awdl_bridge.h"
#include "nw_events.h"
#include "nw_control_endpoint.h"

const struct nw_board *nw_board;
struct nw_wifi_stats nw_wifi_stats;
struct atomic_notifier_head lx_panic_list;
static struct ieee80211_hw *gHw;
static struct pci_dev gDevice;
static struct pci_bus gBus = {1};
static bool gCfg, gMac;
struct net_device *nw_cfg80211_primary(void);
int dragon_mt7921_init(void);
int lx_init_cfg80211_init(void);
int lx_init_ieee80211_init(void);
void lx_exit_cfg80211_exit(void);
void lx_exit_ieee80211_exit(void);

// Bus: the device was already found by the board, there is one MSI vector.
int lx_pci_read_config(struct pci_dev *d, int off, int size, u32 *v) { (void)d; return nw_board->cfg_read(off, size, v); }
int lx_pci_write_config(struct pci_dev *d, int off, int size, u32 v) { (void)d; return nw_board->cfg_write(off, size, v); }
void pci_set_master(struct pci_dev *d) { (void)d; }
int pci_alloc_irq_vectors(struct pci_dev *d, unsigned min, unsigned max, unsigned flags) { (void)min; (void)max; (void)flags; d->irq = nw_board->irq_base; return 1; }
void pci_free_irq_vectors(struct pci_dev *d) { (void)d; }
void **dragon_iomap_table(void) { static void *table[6]; table[0] = nw_board->bar; return table; }
int pci_register_driver(struct pci_driver *driver) {
  u32 id = 0;
  if (nw_board->cfg_read(0, 4, &id)) return -EIO;
  gDevice.vendor = id & 0xffff; gDevice.device = id >> 16; gDevice.bus = &gBus; gDevice.dev.name = "wlan0pci";
  device_initialize(&gDevice.dev);
  for (const struct pci_device_id *entry = driver->id_table; entry->vendor; entry++)
    if (entry->vendor == gDevice.vendor && entry->device == gDevice.device) return driver->probe(&gDevice, entry);
  return -ENODEV;
}
void pci_unregister_driver(struct pci_driver *driver) { driver->remove(&gDevice); }
bool mt76_pci_aspm_supported(struct pci_dev *d) { (void)d; return false; }
void mt76_pci_disable_aspm(struct pci_dev *d) { (void)d; }

// Receive buffer: an skb with ready DMA memory, a reference to it in a free field of the page descriptor.
struct page *dragon_buffer_get(unsigned size) {
  struct sk_buff *skb = alloc_skb(size, GFP_ATOMIC);
  if (!skb) return NULL;
  skb->shared->owner.pool_next = (struct page *)skb;
  return &skb->shared->owner;
}
struct sk_buff *dragon_buffer_skb(const void *data) {
  struct page *page = virt_to_head_page(data);
  struct sk_buff *skb = (struct sk_buff *)page->pool_next;
  page->pool_next = NULL;
  return skb;
}
#undef skb_add_rx_frag
void dragon_buffer_frag(struct sk_buff *skb, int index, struct page *page, int offset, int size, unsigned truesize) {
  get_page(page); kfree_skb(dragon_buffer_skb(page_address(page)));
  skb_add_rx_frag(skb, index, page, offset, size, truesize);
}
int dragon_skb_pad(struct sk_buff *skb, int pad) {
  if (skb_tailroom(skb) < (u32)pad && pskb_expand_head(skb, 0, pad, GFP_ATOMIC)) { kfree_skb(skb); return -ENOMEM; }
  memset(skb->tail, 0, pad);
  return 0;
}
int mt7921_init_debugfs(struct mt792x_dev *dev) { (void)dev; return 0; }

// AWDL: the bridge expects 802.11 frames, the start and end of a window on a foreign channel and the departure of every frame.
int nw_awdl_mgmt_rx_hook(const u8 *frame, size_t len, u32 mhz, s8 rssi, u64 us);
void nw_awdl_scan_event_hook(u32 mhz, int begun, int ended, int error);
void nw_awdl_mgmt_tx_compl_hook(u32 status, const u8 *frame, u32 len);
int nw_awdl_is_action_frame(const u8 *frame, size_t len);
bool dragon_awdl_rx(struct sk_buff *skb) {
  const struct mt76_rx_status *s = (struct mt76_rx_status *)skb->cb;
  if (!nw_awdl_bridge_is_active() || (s->flag & RX_FLAG_8023) || skb_linearize(skb)) return false;
  const bool taken = nw_awdl_is_action_frame(skb->data, skb->len) ? nw_awdl_mgmt_rx_hook(skb->data, skb->len, s->freq, s->signal, ktime_get_ns() / 1000)
                                                                  : nw_awdl_data_rx_hook(skb->data, skb->len, s->freq, s->signal);
  if (taken) dev_kfree_skb(skb);
  return taken;
}
void dragon_awdl_window(u32 mhz) { nw_awdl_scan_event_hook(mhz, mhz != 0, !mhz, 0); }
void dragon_awdl_sent(struct sk_buff *skb) {
  if (nw_awdl_bridge_is_active() && (nw_awdl_is_action_frame(skb->data, skb->len) || nw_awdl_is_data_frame(skb->data, skb->len))) nw_awdl_mgmt_tx_compl_hook(0, skb->data, skb->len);
}
int mt7921_mcu_set_rxfilter(struct mt792x_dev *dev, u32 fif, u8 bit_op, u32 bit_map);
static int awdl_filter(void *hw, int mode) {   // 0 and 16: receive own network only
  const bool open = mode && mode != 16;
  return mt7921_mcu_set_rxfilter(mt792x_hw_dev(hw), BIT(31) | (open ? BIT(6) : 0), 0, 0);
}
void nw_wifi_hw_ready(struct ieee80211_hw *hw) { gHw = hw; nw_awdl_bridge_register_rx_filter(awdl_filter, hw); }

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
void nw_wifi_irq_pending(uint32_t vectors) { if (nw_board && vectors) lx_irq_raise(nw_board->irq_base); }
unsigned nw_wifi_wait_ms(unsigned maximum) {
  if (nw_mainline_pending() || nw_wifi_control_pending()) return 0;
  const unsigned bounded = nw_mainline_next_wait_ms(maximum);
  return bounded ? lx_next_wait_ms(bounded) : 0;
}
void nw_wifi_set_platform(const struct lx_platform *p) { lx_plat = p; }

int nw_wifi_start(const struct lx_platform *p, const struct nw_board *b) {
  lx_plat = p; nw_board = b;
  nw_wifi_buffer_pool_configure(12 << 20);
  lx_root_init();
  int r = nw_mainline_init();
  if (!r) { r = lx_init_cfg80211_init(); gCfg = !r; }
  if (!r) { r = lx_init_ieee80211_init(); gMac = !r; }
  nw_wifi_stats.stage = 1;
  if (!r) r = dragon_mt7921_init();
  if (r) { nw_wifi_stats.last_err = r; lx_log(3, "wifi: driver start failed: %d", r); return r; }
  nw_wifi_stats.stage = 2;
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
