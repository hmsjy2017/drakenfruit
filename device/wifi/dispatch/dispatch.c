// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "nw_abi.h"
#include "nw_control_endpoint.h"
#include "dispatch.h"

// Only one M.2 slot. Select once before enabling interrupts or publishing the control socket.
static int qualcomm;
int dragon_wifi_select(uint32_t id, uint32_t subsystem)
{
    if (id == 0x061614c3 || id == 0x792214c3) qualcomm = 0;
    else if (id == 0x110317cb && subsystem == 0xe0ce105b) qualcomm = 1;
    else return DRAGON_WIFI_UNKNOWN;
    return qualcomm ? DRAGON_WIFI_NFA765 : DRAGON_WIFI_MT7922;
}

unsigned dragon_wifi_stage(void)
{
    extern struct nw_wifi_stats mt76_nw_wifi_stats, ath11k_nw_wifi_stats;
    return qualcomm ? ath11k_nw_wifi_stats.stage : mt76_nw_wifi_stats.stage;
}

// WifiNet uses this private name to postpone a scan during a channel change.
int nwk_nw_awdl_bridge_moving(void)
{
    extern int mt76_nw_awdl_bridge_moving(void);
    return qualcomm ? 0 : mt76_nw_awdl_bridge_moving();
}

// Use the pinned ABI declarations for both private entry points.
#define FORWARD(type, name, params, args) \
    extern __typeof__(nw_wifi_##name) mt76_nw_wifi_##name, ath11k_nw_wifi_##name; \
    type nw_wifi_##name params { \
        if (qualcomm) return ath11k_nw_wifi_##name args; \
        return mt76_nw_wifi_##name args; \
    }

FORWARD(void, buffer_stats_get, (struct nw_buffer_stats *out), (out))
FORWARD(void, buffer_pool_trim, (void), ())
FORWARD(void, set_events, (const struct nw_wifi_events *ev), (ev))
FORWARD(int, scan, (const uint8_t *ssid, size_t len), (ssid, len))
FORWARD(int, scan_frequencies, (const uint8_t *ssid, size_t len, const uint32_t *mhz, size_t count), (ssid, len, mhz, count))
FORWARD(int, bss_count, (void), ())
FORWARD(int, bss_get, (int i, struct nw_bss_info *out), (i, out))
FORWARD(int, connect, (const uint8_t *ssid, size_t len, const uint8_t *bssid, const char *pass, size_t plen), (ssid, len, bssid, pass, plen))
FORWARD(void, disconnect, (void), ())
FORWARD(int, teardown_pending, (void), ())
FORWARD(void, power, (int enabled), (enabled))
FORWARD(int, m3_request, (int enter), (enter))
FORWARD(int, m3_state, (void), ())
FORWARD(int, tx_packet, (void *context, size_t length, nw_packet_reader reader, void (*release)(void *)), (context, length, reader, release))
FORWARD(int, tx_packet_ex, (void *context, size_t length, nw_packet_reader reader, void (*release)(void *), uint32_t csum_flags, int *wake_needed), (context, length, reader, release, csum_flags, wake_needed))
FORWARD(void, status_get, (struct nw_wifi_status *st), (st))
FORWARD(void, tx_reasons, (char *text, int size), (text, size))
FORWARD(void, country_get, (char cc[3]), (cc))
FORWARD(int, start, (const struct lx_platform *p, const struct nw_board *b), (p, b))
FORWARD(void, set_platform, (const struct lx_platform *p), (p))
FORWARD(int, step, (void), ())
FORWARD(void, irq_mode, (int delivered), (delivered))
FORWARD(void, irq_pending, (uint32_t vectors), (vectors))
FORWARD(void, poll, (void), ())
FORWARD(unsigned, wait_ms, (unsigned maximum), (maximum))
FORWARD(void, awdl_set_events, (const struct nw_wifi_awdl_events *ev), (ev))
FORWARD(int, awdl_configure, (int enable, uint32_t oper_mode, const uint8_t *mac_override), (enable, oper_mode, mac_override))
FORWARD(int, awdl_tx, (const uint8_t *eth, size_t len), (eth, len))
FORWARD(void, awdl_status_get, (struct nw_wifi_awdl_status *out), (out))
FORWARD(int, awdl_set_chanseq, (const uint16_t *freqs_mhz, size_t count), (freqs_mhz, count))
FORWARD(void, awdl_sleep_quiesce, (void), ())
FORWARD(int, awdl_tx_action, (const uint8_t *dst_mac, uint32_t freq_mhz, const uint8_t *action_body, size_t len), (dst_mac, freq_mhz, action_body, len))
FORWARD(int, awdl_set_service_tlvs, (const uint8_t *tlvs, size_t len), (tlvs, len))
FORWARD(int, control_transport_set, (const struct nw_control_transport *transport), (transport))
FORWARD(int, control_attach, (uint64_t *session), (session))
FORWARD(void, control_detach, (uint64_t session), (session))
FORWARD(int, control_receive, (uint64_t session, size_t length, int (*reader)(void *, void *, size_t), void *context), (session, length, reader, context))
FORWARD(void, control_writable, (uint64_t session), (session))
FORWARD(void, control_stats_get, (struct nw_control_stats *stats), (stats))
