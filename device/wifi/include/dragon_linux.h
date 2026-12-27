// What the shim lacks for mt76. devm memory lives until power-off: the module is started once.
#ifndef DRAGON_LINUX_H
#define DRAGON_LINUX_H
#include "lx_pci.h"
#include <linux/ieee80211.h>
typedef unsigned long kernel_ulong_t;
#define PCI_VENDOR_ID_MEDIATEK 0x14c3
#define PCI_VENDOR_ID_ITTIM 0x0b48
#define PCI_COMMAND_MEMORY 2
#define KBUILD_MODNAME "mt7921e"
#ifndef ECONNRESET
#define ECONNRESET 104
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN 108
#endif
#define S8_MAX 127
#define ETH_SS_STATS 1
#define ETH_GSTRING_LEN 32
#define L1_CACHE_ALIGN(x) ALIGN(x, 64)
#define round_up(x, y) ((((x) - 1) | ((__typeof__(x))((y) - 1))) + 1)
#define round_down(x, y) ((x) & ~((__typeof__(x))((y) - 1)))
#define PTR_ERR_OR_ZERO(p) (IS_ERR(p) ? PTR_ERR(p) : 0)
#define struct_group_tagged(tag, name, ...) __struct_group(tag, name, , __VA_ARGS__)
#define rcu_replace_pointer(p, v, c) ({ __typeof__(p) _old = (p); rcu_assign_pointer(p, v); _old; })
#define time_after32(a, b) ((s32)((u32)(b) - (u32)(a)) < 0)
#define ktime_to_us(k) ((k) / 1000)
#define le16_add_cpu(p, v) (*(p) = (u16)(*(p) + (v)))
#undef strscpy
#define DRAGON_STRSCPY(d, s, n, ...) ({ size_t _n = (n); strncpy(d, s, _n); if (_n) (d)[_n - 1] = 0; strlen(d); })
#define strscpy(d, ...) DRAGON_STRSCPY(d, __VA_ARGS__, sizeof(d))
#define sprintf(b, ...) snprintf(b, 64, __VA_ARGS__)
#define add_timer(t) mod_timer(t, (t)->expires)
#define cancel_work(w) lx_cancel_work(w)
#define system_percpu_wq system_wq
#define idr_is_empty(i) ({ bool _e = true; for (unsigned _i = 0; _i < (i)->cap; _i++) if ((i)->slot[_i]) { _e = false; break; } _e; })

#define __skb_put(s, n) skb_put(s, n)
#define __skb_push(s, n) skb_push(s, n)
#define skb_walk_frags(s, i) for (i = skb_shinfo(s)->frag_list; i; i = i->next)
#define napi_consume_skb(s, b) kfree_skb(s)
#define napi_complete(n) napi_complete_done(n, 0)
#define netif_napi_add_tx(d, n, p) netif_napi_add(d, n, p)
int dragon_skb_pad(struct sk_buff *skb, int pad);
#define skb_pad(s, n) dragon_skb_pad(s, n)

#define devm_kzalloc(d, n, f) lx_alloc(n, 1)
#define devm_kmalloc(d, n, f) lx_alloc(n, 0)
#define devm_kcalloc(d, n, s, f) lx_alloc((n) * (s), 1)
#define devm_kmemdup(d, p, n, f) lx_memdup(p, n)
#define devm_kfree(d, p) lx_free(p)
#define devm_request_irq(d, i, h, f, n, p) request_irq(i, h, f, n, p)
#define devm_free_irq(d, i, p) lx_free_irq(i, p)
#define dmam_alloc_coherent(d, n, h, f) dma_alloc_coherent(d, n, h, f)
#define pcim_enable_device(d) 0
#define pcim_iomap_regions(d, m, n) 0
void **dragon_iomap_table(void);
#define pcim_iomap_table(d) dragon_iomap_table()
#define device_init_wakeup(d, e) ((void)0)
#define device_set_wakeup_enable(d, e) ((void)0)

struct ethtool_stats;
int strcasecmp(const char *, const char *);
struct nla_policy { int type; };
struct debugfs_blob_wrapper { void *data; unsigned long size; };
struct led_classdev { const char *name; int brightness; const char *default_trigger; int (*brightness_set)(struct led_classdev *, int); int (*blink_set)(struct led_classdev *, unsigned long *, unsigned long *); };
#define led_classdev_register(d, c) 0
#define led_classdev_unregister(c) ((void)0)

struct urb { int status; };
struct usb_interface; struct usb_device;
#define to_usb_interface(d) ((struct usb_interface *)0)
#define interface_to_usbdev(i) ((struct usb_device *)0)
#define usb_rcvbulkpipe(u, e) 0
#define usb_sndbulkpipe(u, e) 0
#define usb_bulk_msg(...) (-ENODEV)

struct property { void *value; int length; };
struct nvmem_cell;
#define for_each_child_of_node(np, c) for ((c) = NULL; (c);)
#define of_prop_next_string(p, c) ((const char *)0)
#define of_nvmem_cell_get(np, n) ((struct nvmem_cell *)ERR_PTR(-ENOENT))
#define nvmem_cell_read(c, l) ERR_PTR(-ENOENT)
#define nvmem_cell_put(c) ((void)0)
#define of_get_mac_address(np, a) (-ENOENT)
#define of_device_is_available(np) 0
#endif
