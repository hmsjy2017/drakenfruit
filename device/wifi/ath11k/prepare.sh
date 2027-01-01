#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$1"
A=out/ath11k
mkdir -p "$A"
cp --remove-destination deps/linux/drivers/net/wireless/ath/ath11k/*.[ch] "$A/"
grep -ohE 'trace_ath11k_[a-z_0-9]+' "$A"/*.[ch] | sort -u | sed 's/.*/#define &(... ) ((void)0)/' > "$A/trace.h"
# XNU does not implement Linux's %pV. Keep the message template without dumping pointers.
sed -i 's/"%pV", \&vaf/"ath11k: %s", fmt/g' "$A/debug.c"
# Cooperative dispatcher: never sleep on a scan inside channel_update_work.
python3 - <<'PY'
from pathlib import Path
def change(file, old, new, count=1):
    p = Path('out/ath11k') / file
    s = p.read_text()
    if s.count(old) != count: raise SystemExit(f'{file}: expected {count} occurrences of {old}')
    p.write_text(s.replace(old, new))
change('core.h', 'struct work_struct channel_update_work;', 'struct delayed_work channel_update_work;\n\tu64 channel_wait_until;')
for name, n in [('mac.c',2), ('core.c',1)]:
    change(name, 'cancel_work_sync(&ar->channel_update_work);', 'cancel_delayed_work_sync(&ar->channel_update_work);\n\tar->channel_wait_until = 0;', n)
change('mac.c', 'INIT_WORK(&ar->channel_update_work,', 'INIT_DELAYED_WORK(&ar->channel_update_work,')
change('mac.c', 'time_left = wait_event_timeout(ar->txmgmt_empty_waitq,', '''/* dev_close holds RTNL. The cooperative dispatcher defers ordinary work
	 * under a mutex unless explicitly flushed. Submit queued management
	 * frames before waiting for their WMI completions. */
	if (!skb_queue_empty(&ar->wmi_mgmt_tx_queue) && !mutex_is_locked(&ar->conf_mutex))
		flush_work(&ar->wmi_mgmt_tx_work);

	time_left = wait_event_timeout(ar->txmgmt_empty_waitq,''')
change('reg.c', 'queue_work(ar->ab->workqueue, &ar->channel_update_work);', 'queue_delayed_work(ar->ab->workqueue, &ar->channel_update_work, 0);')
p = Path('out/ath11k/reg.c')
s = p.read_text()
i = s.index('void ath11k_regd_update_chan_list_work(')
j = s.index('channel_update_work);', i)
k = s.index('INIT_LIST_HEAD(&local_update_list);', j)
a = s.index('if (ar->state_11d !=', k)
b = s.index('ath11k_wmi_send_scan_chan_list_cmd(ar, params);', a)
s = s[:j] + """channel_update_work.work);
	struct scan_chan_list_params *params;
	struct list_head local_update_list;

	/* Leave parameters on the shared list so stop can cancel and free them. */
	/* The 11d deadline must never override an active or aborting hardware scan.
	 * The scan timeout worker owns recovery if firmware stops responding. */
	if (ar->scan.state != ATH11K_SCAN_IDLE) {
		queue_delayed_work(ar->ab->workqueue, &ar->channel_update_work, msecs_to_jiffies(50));
		return;
	}
	if (ar->state_11d != ATH11K_11D_IDLE) {
		u64 now = lx_now_ms();
		if (!ar->channel_wait_until) {
			ar->channel_wait_until = now + jiffies_to_msecs(ATH11K_SCAN_TIMEOUT_HZ);
			lx_log(6, "q8b11: defer channels 11d=%d scan=%d", ar->state_11d, ar->scan.state);
		}
		if (now < ar->channel_wait_until) {
			queue_delayed_work(ar->ab->workqueue, &ar->channel_update_work, msecs_to_jiffies(50));
			return;
		}
		lx_log(4, "q8b11: channel wait expired 11d=%d scan=%d", ar->state_11d, ar->scan.state);
		ar->state_11d = ATH11K_11D_IDLE;
	}
	ar->channel_wait_until = 0;
	""" + s[k:a] + s[b:]
p.write_text(s)
PY
mkdir -p "$A/linux/soc/qcom"
for h in hwmon hwmon-sysfs iommu of_irq property relay soc/qcom/smem suspend sysfs thermal; do touch "$A/linux/$h.h"; done
cp --remove-destination deps/linux/drivers/net/wireless/ath/{spectral_common,testmode_i}.h out/
sed -i '/_enabled(/s/((void)0)/0/' "$A/trace.h"
cat > "$A/q8b.h" <<'HEADER'
/* Q8B PCI only. XNU has no Linux DT reserved memory, DMI or PM chain. */
#include "lx_pci.h"
#define swab32 __builtin_bswap32
#define prefetch(p) __builtin_prefetch(p)
static inline u32 *memset32(u32 *p,u32 v,size_t n) {
    for(size_t i=0;i<n;i++) p[i]=v;
    return p;
}
#define dma_alloc_noncoherent(dev,n,bus,dir,gfp) dma_alloc_coherent(dev,n,bus,gfp)
#define dma_free_noncoherent(dev,n,p,bus,dir) dma_free_coherent(dev,n,p,bus)
#define device_get_mac_address(dev,addr) (-ENOENT)
#define of_find_node_by_type(from,type) NULL
#define of_machine_is_compatible(s) 0
#define of_property_present(node,key) 0
#define of_reserved_mem_region_to_resource(...) (-ENOENT)
#define resource_size(r) ((r)->end-(r)->start+1)
#define devm_ioremap(dev,addr,n) NULL
#define PM_SUSPEND_PREPARE 3
#define PM_HIBERNATION_PREPARE 1
#define unregister_pm_notifier(n) 0
typedef unsigned long kernel_ulong_t;
struct dmi_system_id { void *driver_data; int matches[4]; };
#define DMI_MATCH(k,v) 0
#define dmi_first_match(table) NULL
HEADER
echo 'int nw_ath11k_init(void) { return ath11k_pci_init(); }' >> "$A/pci.c"
L=$PWD/deps/linux
test -f "$L/drivers/bus/mhi/host/boot.c"
mkdir -p out/mhi-src
cp --remove-destination "$L"/drivers/bus/mhi/host/*.[ch] out/mhi-src/
cp --remove-destination shim/mhi/trace.h out/mhi-src/
cp --remove-destination "$L"/drivers/bus/mhi/common.h out/common.h
# Keep the pinned checkout and the MediaTek build untouched.
cp --remove-destination src/nw_{pci,control,cfg80211_control}.c "$A/"
git apply --directory="$A" "$(dirname "$0")/shim.patch"
