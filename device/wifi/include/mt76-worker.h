// mt76 worker threads: jobs of the shim's common executor instead of kthread.
#ifndef DRAGON_MT76_WORKER_H
#define DRAGON_MT76_WORKER_H
struct mt76_worker { struct work_struct work; void (*fn)(struct mt76_worker *); unsigned long state; int disabled; };
static inline void mt76_worker_run(struct work_struct *work) {
  struct mt76_worker *w = container_of(work, struct mt76_worker, work);
  if (!w->disabled) w->fn(w);
}
static inline int mt76_worker_setup(struct ieee80211_hw *hw, struct mt76_worker *w, void (*fn)(struct mt76_worker *), const char *name) {
  (void)hw; (void)name;
  if (fn) w->fn = fn;
  w->disabled = 0; INIT_WORK(&w->work, mt76_worker_run);
  return 0;
}
static inline void mt76_worker_schedule(struct mt76_worker *w) { if (w->fn && w->work.func && !w->disabled) queue_work(system_bh_wq, &w->work); }
static inline void mt76_worker_disable(struct mt76_worker *w) { w->disabled = 1; if (w->work.func) cancel_work_sync(&w->work); }
static inline void mt76_worker_enable(struct mt76_worker *w) { w->disabled = 0; mt76_worker_schedule(w); }
static inline void mt76_worker_teardown(struct mt76_worker *w) { mt76_worker_disable(w); }
#endif
