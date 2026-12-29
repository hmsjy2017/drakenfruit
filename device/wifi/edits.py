# Edits of the mt76 copy. Memory that the module reads comes from the DMA window; receive buffer pages belong to the shim's skb.
def cut(name, begin, end, new=''):
    text = (mt76 / name).read_text()
    at = text.index(begin)
    (mt76 / name).write_text(text[:at] + new + (text[text.index(end, at):] if end else ''))
cut('util.h', 'struct mt76_worker\n', '#define MT76_INCR', '#include "worker.h"\n')
cut('util.h', 'int __mt76_worker_fn', None, '#endif\n')
cut('util.c', 'int __mt76_worker_fn', None)
edit('mt76.h', ('page_pool_put_full_page(pp_page_to_nmdesc(page)->pp, page,', 'page_pool_put_full_page(NULL, page,'))
edit('dma.c', ('txwi = kzalloc(size, GFP_ATOMIC);', 'txwi = lx_dma_zalloc(size);'), ('kfree(mt76_get_txwi_ptr(dev, t));', 'lx_dma_kfree(mt76_get_txwi_ptr(dev, t));'),
     ('dev->napi_dev->threaded = 1;', ''))
edit('mac80211.c', ('sched_set_fifo_low(dev->tx_worker.task);', ''))
# The temperature sensor and chip sleep between packets are not used.
cut('mt7921/init.c', 'static ssize_t mt7921_thermal_temp_show', 'static void\nmt7921_regd', 'static int mt7921_thermal_init(struct mt792x_phy *phy) { return 0; }\n')
edit('mt7921/init.c', ('dev->pm.enable_user = true;', ''), ('dev->pm.enable = true;', ''), ('dev->pm.ds_enable_user = true;', ''), ('dev->pm.ds_enable = true;', ''))
edit('mt7921/pci.c', ('module_pci_driver(mt7921_pci_driver);', 'int dragon_mt7921_init(void) { return pci_register_driver(&mt7921_pci_driver); }'))
# AWDL (AirDrop): frames of the foreign "network" 00:25:00:ff:94:73, channel windows and transmit completion go to the bridge nw_awdl_bridge.
edit('mt7921/mac.c', ('if (!mt7921_mac_fill_rx(dev, skb)) {\n', 'if (!mt7921_mac_fill_rx(dev, skb)) {\n\t\t\tif (dragon_awdl_rx(skb)) return;\n'))
edit('mt7921/mcu.c', ('\t\tieee80211_ready_on_channel(dev->mt76.phy.hw);\n', '\t\tdragon_awdl_window(ieee80211_channel_to_frequency(grant->primarychannel, grant->rfband == 2 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ)), ieee80211_ready_on_channel(dev->mt76.phy.hw);\n'))
edit('mt7921/main.c', ('\tieee80211_remain_on_channel_expired(phy->mt76->hw);\n', '\tieee80211_remain_on_channel_expired(phy->mt76->hw);\n\tdragon_awdl_window(0);\n'),
     ('\t\terr = mt7921_mcu_abort_roc(phy, vif, phy->roc_token_id);\n', '\t\terr = mt7921_mcu_abort_roc(phy, vif, phy->roc_token_id), dragon_awdl_window(0);\n'))
edit('tx.c', ('\tif (cb->pktid < MT_PACKET_ID_FIRST) {\n\t\tstruct ieee80211_rate_status rs = {};\n', '\tif (cb->pktid < MT_PACKET_ID_FIRST) {\n\t\tstruct ieee80211_rate_status rs = {};\n\n\t\tdragon_awdl_sent(skb);\n'))
# We answer message 1 of the WPA handshake in under 1 ms. A UniFi access point acknowledges message 2, loses it and never asks again: most joins
# after the first one ended with reason 15. 20 ms later it takes it.
edit('mt76_connac_mac.c', ('\tif (txwi[2] & cpu_to_le32(MT_TXD2_FIX_RATE)) {\n', '\tif (skb->protocol == cpu_to_be16(ETH_P_PAE)) mdelay(20);\n\tif (txwi[2] & cpu_to_le32(MT_TXD2_FIX_RATE)) {\n'))
# AWDL frame rate: OFDM 6 Mbit/s for management, 54 for data; otherwise the home channel rate would be used on 5 GHz.
# The bridge sends everything without acknowledgement; unicast data needs it, a lost frame is not repeated otherwise.
edit('mt76_connac_mac.c', ('\tif (txwi[2] & cpu_to_le32(MT_TXD2_FIX_RATE)) {\n', '\tif (vif && vif->type == NL80211_IFTYPE_P2P_DEVICE) { if (dragon_awdl_burst(txwi, skb->data, wmm_idx)) return; txwi[2] |= cpu_to_le32(MT_TXD2_FIX_RATE); }\n\tif (txwi[2] & cpu_to_le32(MT_TXD2_FIX_RATE)) {\n'),
     ('\t\tu32 val = MT_TXD6_FIXED_BW;\n', '\t\tu32 val = MT_TXD6_FIXED_BW;\n\n\t\tif (vif && vif->type == NL80211_IFTYPE_P2P_DEVICE)\n\t\t\trate = FIELD_PREP(MT_TX_RATE_MODE, MT_PHY_TYPE_OFDM) | (ieee80211_is_data(hdr->frame_control) ? 12 : 11);\n'
      '\t\tif (vif && vif->type == NL80211_IFTYPE_P2P_DEVICE && !is_multicast_ether_addr(hdr->addr1)) txwi[3] = (txwi[3] & ~cpu_to_le32(MT_TXD3_NO_ACK | MT_TXD3_REM_TX_COUNT)) | cpu_to_le32(FIELD_PREP(MT_TXD3_REM_TX_COUNT, 5));\n'
      '\t\tif (vif && vif->type == NL80211_IFTYPE_P2P_DEVICE && !is_multicast_ether_addr(hdr->addr1) && ieee80211_is_data(hdr->frame_control)) dragon_awdl_station(txwi, hdr->addr1);\n'))
# The chip takes the interface of AWDL for an access point and a peer without a station record for its sleeping client: one frame in 5 ms.
# The record belongs to the interface: the firmware crashes when it outlives it. A network scan does not end while there is one.
edit('mt7921/main.c', ('\terr = mt76_connac_mcu_hw_scan(mphy, vif, req);\n', '\tdragon_awdl_peer(dev, NULL, false);\n\terr = mt76_connac_mcu_hw_scan(mphy, vif, req);\n'),
     ('\terr = mt7921_set_roc(phy, mvif, chan, duration, MT7921_ROC_REQ_ROC);\n', '\tif (vif->type == NL80211_IFTYPE_P2P_DEVICE) dragon_awdl_peer(phy->dev, vif, true);\n\terr = mt7921_set_roc(phy, mvif, chan, duration, MT7921_ROC_REQ_ROC);\n'))
edit('mt792x_core.c', ('\tmconf = mt792x_link_conf_to_mconf(&vif->bss_conf);\n\tmt792x_mac_link_bss_remove(', '\tif (vif->type == NL80211_IFTYPE_P2P_DEVICE) dragon_awdl_peer(dev, vif, false);\n\tmconf = mt792x_link_conf_to_mconf(&vif->bss_conf);\n\tmt792x_mac_link_bss_remove('))
edit('mt7921/mac.c', ('\tmt76_connac_mcu_uni_add_dev(&dev->mphy, &vif->bss_conf,\n', '\tif (vif->type == NL80211_IFTYPE_P2P_DEVICE) dragon_awdl_peer(NULL, vif, false);\n\tmt76_connac_mcu_uni_add_dev(&dev->mphy, &vif->bss_conf,\n'))
edit('mt76_connac_mcu.c', ('\tcase NL80211_IFTYPE_MESH_POINT:\n\tcase NL80211_IFTYPE_AP:\n\t\tif (vif->p2p && !is_mt7921(dev))\n', '\tcase NL80211_IFTYPE_P2P_DEVICE:\n\tcase NL80211_IFTYPE_MESH_POINT:\n\tcase NL80211_IFTYPE_AP:\n\t\tif (vif->p2p && !is_mt7921(dev))\n'))
# wpa_supplicant has no use for the events of the AWDL interface, one for every frame. A burst overflowed the queue to it, the driver cut it
# off, and scans stood for 20 s.
events = module / 'out/cfg80211-native-events.c'   # not made again for every build
text = events.read_text()
for old in ('\tmsg = nlmsg_new(100 + status->len, gfp);\n', '\tunsigned int duration, gfp_t gfp)\n{\n\tstruct sk_buff *msg;\n\tvoid *hdr;\n\n'):
    skip = '\tif (wdev->iftype == NL80211_IFTYPE_P2P_DEVICE) return;\n'
    new = skip + old if old.startswith('\tmsg') else old + skip
    if new not in text:
        if text.count(old) != 1: raise SystemExit(f'cfg80211-native-events.c: edit location missing: {old[:60]}')
        text = text.replace(old, new)
events.write_text(text)
with (mt76 / 'mt76.h').open('a') as f: f.write('struct mt792x_dev;\nvoid dragon_awdl_peer(struct mt792x_dev *dev, struct ieee80211_vif *vif, bool on);\nvoid dragon_awdl_station(__le32 *txwi, const u8 *to);\nbool dragon_awdl_burst(__le32 *txwi, const u8 *frame, u8 wmm);\nbool dragon_awdl_rx(struct sk_buff *skb);\nvoid dragon_awdl_window(u32 mhz);\nvoid dragon_awdl_sent(struct sk_buff *skb);\n')
# AWDL bulk data without the hardware data path of ath12k: the default is 4 windows of 64 ms a second on three channels and 3 frames in flight.
# While data waits or moves, all 16 slots stay on one 5 GHz channel, the peer follows, and Wi-Fi gets what is left; for single slots the
# chip often gives the channel too late. Of equally frequent channels of
# the peer the last is taken: 44 rather than 149, which Europe limits.
for name in ('nw_awdl_bridge.c', 'nw_awdl_proto.c'): shutil.copyfile(module / 'src' / name, mt76 / name)
edit('nw_awdl_proto.c', ('        if (cnt > best_cnt) {\n', '        if (cnt >= best_cnt) {\n'),
     ('      !(proto->hwdp_5g_lock && proto->suppress_ch6_in_xfer)) {\n', '      !((proto->hwdp_5g_lock || proto->xfer_lock_until_ms > now_ms) && proto->suppress_ch6_in_xfer)) {\n'),
     # The channel is ours for half of the cycle of 16 slots at most, and asking again costs a slot. Ask in slots 4 and 12, which Macs leave
     # empty: a request that falls on the slot of the peer falls on it in every cycle, and then the two do not hear each other.
     ('  uint32_t f0 = nw_awdl_proto_slot_freq_mhz(proto, cur_slot, now_ms);\n  if (f0 == 0u) return 0u;\n', '  uint32_t f0 = nw_awdl_proto_slot_freq_mhz(proto, cur_slot, now_ms);\n  if (f0 == 0u) return 0u;\n'
      '  if (max_slots == 8u && proto->suppress_ch6_in_xfer && proto->xfer_lock_until_ms > now_ms) {\n'
      '    const uint64_t half = 8ULL * NW_AWDL_SLOT_US, at = (uint64_t)cur_slot * NW_AWDL_SLOT_US + nw_awdl_proto_slot_offset_us(proto, now_us);\n'
      '    uint64_t left = half - (at + half - 4ULL * NW_AWDL_SLOT_US) % half;\n'
      '    if (left < 30000ULL) left += half;\n'
      '    return (uint32_t)((left + 999ULL) / 1000ULL);\n  }\n'),
     ('>= NW_AWDL_PEER_EXPIRY_MS', '>= 4u * NW_AWDL_PEER_EXPIRY_MS'))   # on one channel the peer is heard rarely; without its slots frames go blindly
edit('nw_awdl_bridge.c', ('  uint64_t step_slot_us = now_ms * 1000ULL;\n', '  uint64_t step_slot_us = now_ms * 1000ULL;\n'
     '  if (!READ_ONCE(g_awdl_dp_ops)) {\n'
     '    if (rt->tx_count >= 4u || drained_rx >= 4u || (rt->tx_count && !coex.connected && !(rt->tx_slots[rt->tx_head].frame[0] & 1u))) rt->proto.xfer_lock_until_ms = now_ms + 2500ULL;\n'
     '    rt->proto.suppress_ch6_in_xfer = rt->proto.xfer_lock_until_ms > now_ms;\n'
      '    if (rt->proto.suppress_ch6_in_xfer) coex.sta_active = coex.high_throughput = coex.bulk_throughput = false;\n  }\n'),
     ('      max_coalesce_slots = 2u;\n', '      max_coalesce_slots = rt->proto.suppress_ch6_in_xfer ? 4u : 2u;\n'),
     # While Wi-Fi is associated, the chip takes 135 ms to give another channel, 16 ms for that of the network. A slot lasts 65 ms,
     # so ask that much ahead. With other traffic or with nobody near there is one window a second: slot 10, where Apple
     # devices are on 44 whatever else they do, or slot 8, channel 6. Longer windows only while data moves:
     # an access point dropped us for them (reason 34).
     ('  next_slot_freq = nw_awdl_proto_slot_freq_mhz(', '  if (active_home_freq != 0u) {\n'
      '    early_slot = nw_awdl_proto_slot_at(&rt->proto, (now_ms + NW_AWDL_OTHER_CHANNEL_MS) * 1000ULL);\n'
      '    early_freq = peer_count ? nw_awdl_proto_slot_freq_mhz(&rt->proto, early_slot, now_ms) : nw_awdl_chan_to_freq(rt->proto.idle_chanseq[early_slot]);\n'
      '    early_dwell = nw_awdl_proto_multi_slot_dwell_ms(&rt->proto, now_ms + NW_AWDL_OTHER_CHANNEL_MS, rt->proto.suppress_ch6_in_xfer ? 4u : 2u);\n  }\n'
      '  next_slot_freq = nw_awdl_proto_slot_freq_mhz('),
     ('  uint32_t next_slot_freq = 0;\n', '  uint32_t next_slot_freq = 0;\n  uint32_t early_freq = 0, early_dwell = 0;\n  uint8_t early_slot = 0u;\n'),
     ('#define NW_AWDL_MIN_LAUNCH_SLOT_MS ', '#define NW_AWDL_OTHER_CHANNEL_MS      135u\n#define NW_AWDL_MIN_LAUNCH_SLOT_MS '),
     ('  if (target_freq != 0u) {\n    if (!rt->p2p_started) {\n', '''  if (coex.connected && coex.home_freq_mhz != 0u && rt->p2p_started && roc && rt->p2p_vdev_id != NW_P2P_VDEV_INVALID) {
    if (roc->state != NW_ROC_IDLE) {
      if (roc->target_freq_mhz != coex.home_freq_mhz && roc->target_freq_mhz != target_freq && lx_now_ms() < rt->hw_roc_slot_end_ms) return;
    } else {
      const bool busy = (coex.sta_active || coex.high_throughput || coex.bulk_throughput || !peer_count) && (!has_tx_data || !peer_count);
      const bool ch6 = early_freq == NW_AWDL_SOCIAL_CH_6_MHZ;
      const uint64_t at = now_ms + NW_AWDL_OTHER_CHANNEL_MS;
      const bool boost = rt->discovery_boost_until_ms > now_ms || rt->active_peer_boost_until_ms > now_ms;
      uint64_t cookie = 0;
      if (early_freq != 0u && early_freq != coex.home_freq_mhz && early_dwell >= NW_AWDL_MIN_ROC_DWELL &&
          (!busy || early_slot == (ch6 ? 8u : 10u)) && !(busy && ch6 && now_ms - rt->last_ch6_roc_ms < NW_AWDL_STA_CH6_THROTTLE_MS) &&
          at - rt->last_offchan_roc_end_ms >= awdl_offchan_roc_gap_ms(&coex, early_freq, escalated, peer_count, has_tx_data, has_tx_data, boost) &&
          nw_roc_request(roc, nw_mainline_p2p_vdevs(), &coex, rt->p2p_vdev_id, early_freq, early_dwell, now_ms, &cookie) == 0) {
        rt->hw_roc_slot_end_ms = at + early_dwell;
        rt->hw_roc_req_dwell_ms += NW_AWDL_OTHER_CHANNEL_MS;
        rt->offchan_gap_until_ms = 0u;
        rt->tx_kick = true;
        if (ch6) rt->last_ch6_roc_ms = now_ms;
        if (peer_count == 0u) awdl_idle_sweep_note(rt, early_freq, idle_unique_offchans);
        nw_awdl_bridge_drain_scan_events();
        return;
      }
      if (target_freq != 0u && target_freq != coex.home_freq_mhz) return;
    }
  }

  if (target_freq != 0u) {
    if (!rt->p2p_started) {
'''),
     # Bursts: ask a peer with a station record for a block acknowledgement session, then send QoS frames while the queue is long; single
     # packets go past the session (mt7921.c).
     ('            erc = nw_awdl_data_encap(&rt->proto, slot->frame, elen,\n', '            erc = (nw_awdl_burst_state(slot->frame) > 1 && rt->tx_count >= 8u ? nw_awdl_data_encap_qos0 : nw_awdl_data_encap)(&rt->proto, slot->frame, elen,\n'),
     ('static size_t awdl_build_addba_action(', '''static int nw_awdl_data_encap_qos0(struct nw_awdl_proto *p, const uint8_t *eth, size_t len, uint8_t *out, size_t cap, size_t *n) {
  return nw_awdl_data_encap_qos(p, eth, len, 0u, out, cap, n);
}
static size_t awdl_build_addba_action('''),
     ('          bool d_uc = false, d_on = false;\n          lx_shared_spin_lock(&g_awdl_lock);\n', '''          bool d_uc = false, d_on = false;
          uint8_t ba_req[33], ba_end[30]; size_t ba_len = 0u;
          lx_shared_spin_lock(&g_awdl_lock);
          if (n == 0u && step_ms - rt->ba_ask_ms > 100u) {
            const uint8_t *to = nw_awdl_burst_stale();
            if (!to && rt->tx_count >= 8u && nw_awdl_burst_state(rt->tx_slots[rt->tx_head].frame) == 1) to = rt->tx_slots[rt->tx_head].frame;
            if (to && nw_awdl_proto_peer_chan_at(&rt->proto, to, step_us) == nw_awdl_freq_to_chan(target_freq)) {
              rt->ba_ask_ms = step_ms;
              /* The numbers of the frames start from 0 with every session. A Mac keeps the old one and drops them as old, so end it first. */
              (void)awdl_build_addba_action(ba_req, to, rt->proto.self_mac, nw_awdl_default_bssid, 0u, 0u, 0u, 0u, 0u, 0u, rt->proto.action_seq++ & 0xfffu);
              memcpy(ba_end, ba_req, 25u); ba_end[25] = 2u; ba_end[26] = 0u; ba_end[27] = 8u; ba_end[28] = 39u; ba_end[29] = 0u;
              ba_len = awdl_build_addba_action(ba_req, to, rt->proto.self_mac, nw_awdl_default_bssid, 0u, 1u, 0u, 0u, 64u, 0u, rt->proto.action_seq++ & 0xfffu);
            }
          }
          if (ba_len) {
            lx_shared_spin_unlock(&g_awdl_lock);
            if (awdl_hw_tx_raw_dot11(rt, target_freq, ba_end, sizeof(ba_end)) == 0) (void)awdl_hw_tx_raw_dot11(rt, target_freq, ba_req, ba_len);
            continue;
          }
'''),
     ('  uint64_t txq_us[16];\n', '  uint64_t txq_us[256];\n  uint64_t ba_ask_ms;\n'),
     ('#define NW_AWDL_TX_INFLIGHT_BURST_CAP 12u', '#define NW_AWDL_TX_INFLIGHT_BURST_CAP 200u'), ('% 16u]', '% 256u]'),
     # A frame waits for the slot of the peer, which may come once a second, and goes only if the frames before it leave time for it there.
     ('#define NW_AWDL_TX_INFLIGHT_CAP       3u', 'const uint8_t *nw_awdl_burst_stale(void);\nint nw_awdl_burst_state(const uint8_t *to);   // 1: a station record, 2: and a block acknowledgement session\n#define NW_AWDL_TX_INFLIGHT_CAP       3u'),
     ('#define NW_AWDL_UC_HOLD_MAX_MS        700u', '#define NW_AWDL_UC_HOLD_MAX_MS        2000u'),
     ('                                             now_us, strict_next_8ms);\n', '                                             now_us, false) &&\n'
      '         (!strict_next_8ms || nw_awdl_proto_peer_ready_on_chan_ex(&rt->proto, slot->frame, target_freq, now_us + 2000ULL + rt->txq_count * (nw_awdl_burst_state(slot->frame) > 1 ? 280ULL : 450ULL), false));\n'),
     ('void nw_awdl_scan_event_hook(uint32_t freq_mhz,', 'int nw_awdl_bridge_moving(void) { const struct nw_awdl_runtime *rt = READ_ONCE(g_awdl_rt); return rt && rt->proto.xfer_lock_until_ms > lx_now_ms(); }\nvoid nw_awdl_scan_event_hook(uint32_t freq_mhz,'),
     ('+ 1u) % 16u)', '+ 1u) % 256u)'), ('txq_count == 16u', 'txq_count == 255u'), ('for (unsigned n = 0; n < 16u; n++) {\n          uint64_t step_ms', 'for (unsigned n = 0; n < 200u; n++) {\n          uint64_t step_ms'))
