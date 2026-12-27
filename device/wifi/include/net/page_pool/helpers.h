// mt76 receive buffers: each is a ready shim skb in the DMA window, its address is kept in a free field of the page descriptor.
#ifndef DRAGON_PAGE_POOL_H
#define DRAGON_PAGE_POOL_H
struct page_pool { int unused; };
struct page_pool_params { unsigned order, flags, pool_size; int nid; struct device *dev; int dma_dir; unsigned max_len, offset; struct napi_struct *napi; };
struct page_pool_stats { int unused; };
#define PP_FLAG_DMA_MAP 1
#define PP_FLAG_DMA_SYNC_DEV 2
#define NUMA_NO_NODE (-1)
#define SKB_WITH_OVERHEAD(size) (size)
struct page *dragon_buffer_get(unsigned size);
struct sk_buff *dragon_buffer_skb(const void *data);
void dragon_buffer_frag(struct sk_buff *skb, int index, struct page *page, int offset, int size, unsigned truesize);
#define skb_add_rx_frag(...) dragon_buffer_frag(__VA_ARGS__)
static inline struct page_pool *page_pool_create(const struct page_pool_params *p) { (void)p; return lx_alloc(sizeof(struct page_pool), 1); }
static inline void page_pool_destroy(struct page_pool *pool) { lx_free(pool); }
static inline struct page *page_pool_alloc_frag(struct page_pool *pool, unsigned *offset, unsigned size, gfp_t flags) { (void)pool; (void)flags; *offset = 0; return dragon_buffer_get(size); }
#define page_pool_put_full_page(pool, page, direct) kfree_skb(dragon_buffer_skb(page_address(page)))
#define page_pool_get_dma_addr(page) ((page)->bus)
#define page_pool_get_dma_dir(pool) DMA_FROM_DEVICE
#define page_pool_get_stats(pool, stats) ((void)0)
#define page_pool_ethtool_stats_get(data, stats) (data)
#define page_pool_ethtool_stats_get_strings(data) (data)
#define page_pool_ethtool_stats_get_count() 0
#define napi_build_skb(data, size) dragon_buffer_skb(data)
#define skb_mark_for_recycle(skb) ((void)0)
#endif
