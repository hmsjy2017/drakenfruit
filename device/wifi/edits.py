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
# AWDL frame rate: OFDM 6 Mbit/s for management, 24 for data; otherwise the home channel rate would be used on 5 GHz.
edit('mt76_connac_mac.c', ('\tif (txwi[2] & cpu_to_le32(MT_TXD2_FIX_RATE)) {\n', '\tif (vif && vif->type == NL80211_IFTYPE_P2P_DEVICE) txwi[2] |= cpu_to_le32(MT_TXD2_FIX_RATE);\n\tif (txwi[2] & cpu_to_le32(MT_TXD2_FIX_RATE)) {\n'),
     ('\t\tu32 val = MT_TXD6_FIXED_BW;\n', '\t\tu32 val = MT_TXD6_FIXED_BW;\n\n\t\tif (vif && vif->type == NL80211_IFTYPE_P2P_DEVICE)\n\t\t\trate = FIELD_PREP(MT_TX_RATE_MODE, MT_PHY_TYPE_OFDM) | (ieee80211_is_data(hdr->frame_control) ? 9 : 11);\n'))
with (mt76 / 'mt76.h').open('a') as f: f.write('bool dragon_awdl_rx(struct sk_buff *skb);\nvoid dragon_awdl_window(u32 mhz);\nvoid dragon_awdl_sent(struct sk_buff *skb);\n')
