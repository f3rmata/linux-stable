// SPDX-License-Identifier: GPL-2.0
#include <linux/debugfs.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/hash.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/huge_mm.h>
#include <linux/khugepaged.h>
#include <linux/kthread.h>
#include <linux/memcontrol.h>
#include <linux/mm_inline.h>
#include <linux/mmu_notifier.h>
#include <linux/pagemap.h>
#include <linux/pagewalk.h>
#include <linux/percpu.h>
#include <linux/perf_event.h>
#include <linux/pid_namespace.h>
#include <linux/sched/mm.h>
#include <linux/rmap.h>
#include <linux/swap.h>
#include <linux/userfaultfd_k.h>
#include "hermit_mthp.h"
#include "joint_ctl.h"

#if defined(CONFIG_HERMIT) && defined(CONFIG_MEMCG) && defined(CONFIG_THP_SWAP)
/*
 * Advisory, bounded VA history. ctx_id never repeats. An unmap or mremap
 * changes the mm epoch. No pointer outlives its caller's mm reference.
 * An NMI can interrupt a holder of its bucket; drop that sample on contention.
 */
#define REGION_ORDER 4
#define REGION_PAGES BIT(REGION_ORDER)
#define HASH_BITS_MTHP 17
#define HISTORY_LIFE (2 * HZ)
struct heat_region {
	u64 ctx, epoch;
	unsigned long base;
	unsigned long pending_pfn[REGION_PAGES];
	u32 activity[REGION_PAGES], feedback[REGION_PAGES];
	u32 sample_time[REGION_PAGES];
	u8 samples[REGION_PAGES];
	u32 split, merged, observed[5];
	u32 sample_epoch;
};

static_assert(sizeof(struct heat_region) <= 400);

DEFINE_STATIC_KEY_FALSE(hermit_history_allocated);
DEFINE_STATIC_KEY_FALSE(hermit_mthp_tracking_key);
DEFINE_STATIC_KEY_FALSE(hermit_mthp_collapse_key);
static struct heat_region *history;
static raw_spinlock_t locks[256];
static DEFINE_MUTEX(config_lock);
bool hermit_split_enabled, hermit_prefetch_feedback;
bool hermit_age_split_enabled;
unsigned int hermit_collapse_orders;
static bool pebs_enabled;
static bool mthp_split_stream_exempt = true;
static u32 density_pct = 75, cooldown_ms = 1000;
static u32 split_min_order;
/* Retained for debugfs compatibility. PMD splits use per-folio evidence. */
static u32 pmd_split_max_cap = 2;
static u32 pmd_min_samples = 4;
static u32 pmd_collision_pct = 200;
static u32 pmd_local_span = 16;
static bool pmd_collapse_guard = false;
static u32 split_min_samples = 4, split_max_hot_pct = 50, split_min_cold_pct = 50;
static atomic64_t splits[5], merges[5], split_after_merge, merge_after_split;
static atomic64_t protected_pages;
static DEFINE_PER_CPU(u64, sampled);
static DEFINE_PER_CPU(u64, offered);
static DEFINE_PER_CPU(u64, neighbour_hits);
static DEFINE_PER_CPU(u64, ra_hits);
static DEFINE_PER_CPU(u64, split_stream_skip);
static atomic64_t collapse_flush_saved;
DEFINE_PER_CPU(u64, hermit_epoch_bumps);
static atomic64_t split_contended, split_reject, split_unmapped;
static atomic64_t split_all_cold, split_too_hot, split_cooldown, split_low_samples;
static atomic64_t split_no_order, split_alloc_fail, split_cold_pages;
static atomic64_t region_evictions;
static atomic64_t split_pmd_splits, split_pmd_nosample;
static atomic64_t split_pmd_no_collision, pmd_collapse_blocked;
static DEFINE_PER_CPU(u64, age_pte_large);
static DEFINE_PER_CPU(u64, age_pte_sparse);
static DEFINE_PER_CPU(u64, age_pmd_young);
static atomic64_t age_split_enqueued, age_split_dedup, age_split_full;
static atomic64_t age_split_processed, age_split_succeeded;
static unsigned int load_event = 0x1d3, store_event = 0x82d0;
static u32 pebs_load_period = 499;

#define MTHP_RECHECK_CAP 512

struct mthp_recheck_item {
	struct mm_struct *mm;
	u64 ctx_id;
	u64 epoch;
	unsigned long addr;
	unsigned int order;
	unsigned long enqueued_jiffies;
	unsigned long ready_jiffies;
};

static DEFINE_SPINLOCK(recheck_lock);
static struct mthp_recheck_item recheck_queue[MTHP_RECHECK_CAP];
static unsigned int recheck_head, recheck_count;
static bool mthp_recheck_enable;
static u32 mthp_recheck_delay_ms = 200, mthp_recheck_budget_pct = 25;
static struct {
	atomic64_t enqueued, dedup, full, expired, stale_epoch, exit;
	atomic64_t trylock_fail, vma_gone, rechecked, confirmed, merged;
	atomic64_t sparse, cooldown, pte_missing, present_large, observed_lost;
	atomic64_t delay_lt200ms, delay_200_400ms, delay_400_1000ms, delay_ge1000ms;
} recheck_stats;

static void enqueue_recheck(struct mm_struct *mm, unsigned long addr,
			    unsigned int order, u64 epoch)
{
	struct mthp_recheck_item *item;
	unsigned int i, pos;
	unsigned long now;

	mmap_assert_locked(mm);
	spin_lock(&recheck_lock);
	if (!mthp_recheck_enable)
		goto out;

	pos = recheck_head;
	for (i = 0; i < recheck_count; i++) {
		item = &recheck_queue[pos];
		if (item->ctx_id == mm->context.ctx_id && item->epoch == epoch &&
		    item->order >= order &&
		    item->addr == ALIGN_DOWN(addr, PAGE_SIZE << item->order)) {
			atomic64_inc(&recheck_stats.dedup);
			goto out;
		}
		pos = (pos + 1) % MTHP_RECHECK_CAP;
	}
	if (recheck_count == MTHP_RECHECK_CAP) {
		atomic64_inc(&recheck_stats.full);
		goto out;
	}
	now = jiffies;
	mmgrab(mm);
	recheck_queue[pos] = (struct mthp_recheck_item) {
		.mm = mm,
		.ctx_id = mm->context.ctx_id,
		.epoch = epoch,
		.addr = addr,
		.order = order,
		.enqueued_jiffies = now,
		.ready_jiffies = now + msecs_to_jiffies(READ_ONCE(mthp_recheck_delay_ms)),
	};
	recheck_count++;
	atomic64_inc(&recheck_stats.enqueued);
out:
	spin_unlock(&recheck_lock);
}

/* Only the sequential scan can supply a first observation for the queue. */
bool hermit_mthp_scan(struct vm_area_struct *vma, unsigned long addr,
		      unsigned int order)
{
	struct mm_struct *mm = vma->vm_mm;
	u64 epoch = atomic64_read(&mm->hermit_mapping_epoch);
	enum hermit_collapse_result result;

	result = hermit_mthp_collapse(vma, addr, order, false, 0);
	if (result == HERMIT_COLLAPSE_FIRST_DENSE && READ_ONCE(mthp_recheck_enable))
		enqueue_recheck(mm, addr, order, epoch);
	return result == HERMIT_COLLAPSE_MERGED;
}

/* Stop and debugfs disable may drain concurrently. Keep the array off-stack. */
void hermit_mthp_drain_recheck(void)
{
	static DEFINE_MUTEX(drain_lock);
	static struct mm_struct *mms[MTHP_RECHECK_CAP];
	unsigned int i, count;

	mutex_lock(&drain_lock);
	spin_lock(&recheck_lock);
	count = recheck_count;
	for (i = 0; i < count; i++) {
		struct mthp_recheck_item *item;

		item = &recheck_queue[(recheck_head + i) % MTHP_RECHECK_CAP];
		mms[i] = item->mm;
		item->mm = NULL;
	}
	recheck_head = 0;
	recheck_count = 0;
	spin_unlock(&recheck_lock);
	for (i = 0; i < count; i++) {
		mmdrop(mms[i]);
		mms[i] = NULL;
	}
	mutex_unlock(&drain_lock);
}

bool hermit_mthp_recheck_pending(void)
{
	bool pending;

	if (!READ_ONCE(mthp_recheck_enable))
		return false;
	spin_lock(&recheck_lock);
	pending = recheck_count != 0;
	spin_unlock(&recheck_lock);
	return pending;
}

unsigned int hermit_mthp_recheck_budget(unsigned int pages)
{
	unsigned int budget;

	if (!READ_ONCE(mthp_recheck_enable) && !hermit_mthp_age_split_enabled())
		return 0;
	budget = (u64)pages * READ_ONCE(mthp_recheck_budget_pct) / 100;
	return min(pages, max(16U, budget));
}

static bool dequeue_recheck(struct mthp_recheck_item *item, unsigned int budget)
{
	struct mthp_recheck_item *head;
	unsigned long now;
	bool ready = false;

	spin_lock(&recheck_lock);
	head = &recheck_queue[recheck_head];
	now = jiffies;
	if (recheck_count && mthp_recheck_enable &&
	    time_after_eq(now, head->ready_jiffies) &&
	    ((1U << head->order) <= budget ||
	     time_after(now, head->enqueued_jiffies + HISTORY_LIFE))) {
		*item = *head;
		head->mm = NULL;
		recheck_head = (recheck_head + 1) % MTHP_RECHECK_CAP;
		recheck_count--;
		ready = true;
	}
	spin_unlock(&recheck_lock);
	return ready;
}

static unsigned int recheck_one(const struct mthp_recheck_item *item)
{
	struct mm_struct *mm = item->mm;
	unsigned long size = PAGE_SIZE << item->order;
	unsigned long now = jiffies;
	unsigned int delay = jiffies_to_msecs(now - item->enqueued_jiffies);
	struct vm_area_struct *vma;
	unsigned int used = 0;

	if (delay < 200)
		atomic64_inc(&recheck_stats.delay_lt200ms);
	else if (delay < 400)
		atomic64_inc(&recheck_stats.delay_200_400ms);
	else if (delay < 1000)
		atomic64_inc(&recheck_stats.delay_400_1000ms);
	else
		atomic64_inc(&recheck_stats.delay_ge1000ms);

	if (time_after(now, item->enqueued_jiffies + HISTORY_LIFE)) {
		atomic64_inc(&recheck_stats.expired);
		return 0;
	}
	if (!mmget_not_zero(mm)) {
		atomic64_inc(&recheck_stats.exit);
		return 0;
	}
	if (!mmap_read_trylock(mm)) {
		atomic64_inc(&recheck_stats.trylock_fail);
		goto put;
	}
	if (hpage_collapse_test_exit_or_disable(mm)) {
		atomic64_inc(&recheck_stats.exit);
		goto unlock;
	}
	if (atomic64_read(&mm->hermit_mapping_epoch) != item->epoch) {
		atomic64_inc(&recheck_stats.stale_epoch);
		goto unlock;
	}
	if (!(hermit_mthp_orders() & BIT(item->order)))
		goto unlock;
	vma = vma_lookup(mm, item->addr);
	if (!vma || !vma_is_anonymous(vma) || !IS_ALIGNED(item->addr, size) ||
	    vma->vm_end - item->addr < size ||
	    !thp_vma_allowable_order(vma, vma->vm_flags, TVA_KHUGEPAGED, item->order)) {
		atomic64_inc(&recheck_stats.vma_gone);
		goto unlock;
	}

	used = 1U << item->order;
	atomic64_inc(&recheck_stats.rechecked);
	if (hermit_mthp_collapse(vma, item->addr, item->order, true,
				 item->enqueued_jiffies) == HERMIT_COLLAPSE_MERGED)
		atomic64_inc(&recheck_stats.merged);
unlock:
	mmap_read_unlock(mm);
put:
	mmput(mm);
	return used;
}

unsigned int hermit_mthp_process_recheck(unsigned int budget)
{
	struct mthp_recheck_item item;
	unsigned int used = 0;

	while (used < budget && !kthread_should_stop() &&
	       dequeue_recheck(&item, budget - used)) {
		used += recheck_one(&item);
		mmdrop(item.mm);
		cond_resched();
	}
	return used;
}

static unsigned int bucket(struct mm_struct *mm, unsigned long addr)
{
	return hash_64(mm->context.ctx_id ^ (addr >> (PAGE_SHIFT + REGION_ORDER)),
		       HASH_BITS_MTHP);
}

/* Called under the raw bucket lock. A grace period after disabling the key
 * drains any table access that could overlap the next bulk reset.
 */
static struct heat_region *history_bucket(unsigned int b)
{
	if (!static_branch_unlikely(&hermit_history_allocated))
		return NULL;
	return smp_load_acquire(&history) + b;
}

static const struct heat_region *lookup_readonly(struct mm_struct *mm,
						 unsigned long addr, unsigned int b)
{
	const struct heat_region *r = history_bucket(b);
	unsigned long base = ALIGN_DOWN(addr, REGION_PAGES * PAGE_SIZE);
	u64 epoch = atomic64_read(&mm->hermit_mapping_epoch);

	if (r && r->ctx == mm->context.ctx_id && r->epoch == epoch && r->base == base)
		return r;
	return NULL;
}

static struct heat_region *lookup(struct mm_struct *mm, unsigned long addr, unsigned int b)
{
	struct heat_region *r = history_bucket(b);
	u64 epoch = atomic64_read(&mm->hermit_mapping_epoch);
	unsigned long base = ALIGN_DOWN(addr, REGION_PAGES * PAGE_SIZE);

	if (!r)
		return NULL;
	if (r->ctx != mm->context.ctx_id || r->epoch != epoch || r->base != base) {
		if (r->ctx && (r->ctx != mm->context.ctx_id || r->base != base))
			atomic64_inc(&region_evictions);
		memset(r, 0, sizeof(*r));
		r->ctx = mm->context.ctx_id;
		r->base = base;
		r->epoch = epoch;
	}
	return r;
}

static inline u32 stamp_now(void)
{
	return (u32)jiffies ?: 1U;
}

static inline bool recent32(u32 stamp, unsigned long lifetime)
{
	u32 now32 = stamp_now();

	return stamp && (u32)(now32 - stamp) < (u32)lifetime;
}

bool hermit_mthp_pmd_collapse_strict(void)
{
	return READ_ONCE(hermit_split_enabled) && READ_ONCE(pmd_collapse_guard);
}

unsigned int hermit_mthp_density_pct(void)
{
	return READ_ONCE(density_pct);
}

void hermit_mthp_note_pmd_collapse_blocked(void)
{
	atomic64_inc(&pmd_collapse_blocked);
}

bool hermit_mthp_allow_pmd_collapse(struct mm_struct *mm, unsigned long addr)
{
	unsigned long cooldown;
	unsigned int page;

	if (!hermit_mthp_pmd_collapse_strict() || !smp_load_acquire(&history))
		return true;
	cooldown = msecs_to_jiffies(READ_ONCE(cooldown_ms));
	if (!cooldown)
		return true;
	for (page = 0; page < HPAGE_PMD_NR; page += REGION_PAGES) {
		unsigned long base = addr + page * PAGE_SIZE;
		unsigned int b = bucket(mm, base);
		raw_spinlock_t *lock = &locks[b % ARRAY_SIZE(locks)];
		const struct heat_region *r;
		unsigned long flags;
		u32 split;

		raw_spin_lock_irqsave(lock, flags);
		r = lookup_readonly(mm, base, b);
		split = r ? r->split : 0;
		raw_spin_unlock_irqrestore(lock, flags);
		if (recent32(split, cooldown)) {
			hermit_mthp_note_pmd_collapse_blocked();
			return false;
		}
	}
	return true;
}

static unsigned int observed_group(unsigned long addr, unsigned int order)
{
	return order == REGION_ORDER ? 4 : ((addr >> PAGE_SHIFT) % REGION_PAGES) / 4;
}

/* A recheck can fail before the density walk, e.g. if a PTE disappeared. */
void hermit_mthp_recheck_miss(struct mm_struct *mm, unsigned long addr,
			      unsigned int order, enum hermit_recheck_miss miss)
{
	unsigned int b = bucket(mm, addr);
	raw_spinlock_t *lock = &locks[b % ARRAY_SIZE(locks)];
	struct heat_region *r;
	unsigned long flags;

	raw_spin_lock_irqsave(lock, flags);
	r = history_bucket(b);
	if (r && r->ctx == mm->context.ctx_id &&
	    r->epoch == atomic64_read(&mm->hermit_mapping_epoch) &&
	    r->base == ALIGN_DOWN(addr, REGION_PAGES * PAGE_SIZE))
		r->observed[observed_group(addr, order)] = 0;
	raw_spin_unlock_irqrestore(lock, flags);

	if (miss == HERMIT_MISS_PTE)
		atomic64_inc(&recheck_stats.pte_missing);
	else if (miss == HERMIT_MISS_LARGE)
		atomic64_inc(&recheck_stats.present_large);
}

enum observation { ACCESSED, NATIVE_HIT, SPECULATIVE, SAMPLE };

static void record(struct mm_struct *mm, unsigned long addr, enum observation kind,
		   unsigned long pfn)
{
	unsigned int b = bucket(mm, addr), i = (addr >> PAGE_SHIFT) % REGION_PAGES;
	raw_spinlock_t *lock = &locks[b % ARRAY_SIZE(locks)];
	unsigned long flags;
	struct heat_region *r;

	if (!raw_spin_trylock_irqsave(lock, flags))
		return;
	r = lookup(mm, addr, b);
	if (!r)
		goto unlock;
	switch (kind) {
	case SAMPLE: {
		u32 now32 = stamp_now();

		if (!recent32(r->sample_epoch, HISTORY_LIFE)) {
			memset(r->samples, 0, sizeof(r->samples));
			r->sample_epoch = now32;
		}
		if (r->samples[i] < U8_MAX)
			r->samples[i]++;
		r->sample_time[i] = now32;
		this_cpu_inc(sampled);
		break;
	}
	case ACCESSED:
		r->activity[i] = stamp_now();
		if (r->pending_pfn[i] && r->pending_pfn[i] == pfn) {
			r->feedback[i] = stamp_now();
			this_cpu_inc(neighbour_hits);
		}
		r->pending_pfn[i] = 0;
		break;
	case SPECULATIVE:
		r->pending_pfn[i] = pfn;
		r->activity[i] = r->feedback[i] = r->sample_time[i] = 0;
		r->samples[i] = 0;
		this_cpu_inc(offered);
		break;
	case NATIVE_HIT:
		r->feedback[i] = stamp_now();
		this_cpu_inc(ra_hits);
		break;
	}
unlock:
	raw_spin_unlock_irqrestore(lock, flags);
}

void hermit_mthp_young(struct mm_struct *mm, unsigned long addr, unsigned long pfn)
{
	record(mm, addr, ACCESSED, pfn);
}

void hermit_mthp_prefetched(struct mm_struct *mm, unsigned long addr, unsigned long pfn)
{
	record(mm, addr, SPECULATIVE, pfn);
}

void hermit_mthp_ra_hit(struct mm_struct *mm, unsigned long addr)
{
	record(mm, addr, NATIVE_HIT, 0);
}

static bool new_evidence(u32 stamp, u32 now, unsigned long ref_age)
{
	return recent32(stamp, HISTORY_LIFE) && (u32)(now - stamp) < ref_age;
}

/* Consume evidence between scans so a single reference cannot vote twice. */
enum hermit_density hermit_mthp_dense(struct mm_struct *mm, unsigned long addr,
				      unsigned int order, unsigned long young,
				      bool recheck, unsigned long since_jiffies)
{
	unsigned int b = bucket(mm, addr), off = (addr >> PAGE_SHIFT) % REGION_PAGES;
	raw_spinlock_t *lock = &locks[b % ARRAY_SIZE(locks)];
	unsigned long flags, now, ref_age;
	unsigned int i, n = BIT(order), group = observed_group(addr, order);
	struct heat_region *r;
	bool dense, cooling, first, lost;
	u32 now32;

	raw_spin_lock_irqsave(lock, flags);
	r = lookup(mm, addr, b);
	if (!r) {
		raw_spin_unlock_irqrestore(lock, flags);
		return HERMIT_SPARSE;
	}
	now = jiffies;
	now32 = stamp_now();
	lost = !r->observed[group];
	first = !recheck && !recent32(r->observed[group], HISTORY_LIFE);
	if (recheck) {
		ref_age = now - since_jiffies;
		if (recent32(r->split, HISTORY_LIFE))
			ref_age = min_t(unsigned long, ref_age, (u32)(now32 - r->split));
	} else {
		ref_age = first ? ULONG_MAX : (u32)(now32 - r->observed[group]);
	}
	for (i = 0; i < n; i++) {
		unsigned int j = off + i;

		if (new_evidence(r->activity[j], now32, ref_age) ||
		    (READ_ONCE(pebs_enabled) && new_evidence(r->sample_time[j], now32, ref_age)) ||
		    (READ_ONCE(hermit_prefetch_feedback) &&
		     new_evidence(r->feedback[j], now32, ref_age)))
			young |= BIT(i);
	}
	cooling = recent32(r->split, msecs_to_jiffies(READ_ONCE(cooldown_ms)));
	dense = hweight_long(young) * 100 >= n * READ_ONCE(density_pct);
	r->observed[group] = !recheck && dense && !cooling ? stamp_now() : 0;
	raw_spin_unlock_irqrestore(lock, flags);
	if (!dense) {
		if (recheck)
			atomic64_inc(&recheck_stats.sparse);
		return HERMIT_SPARSE;
	}
	if (cooling) {
		if (recheck)
			atomic64_inc(&recheck_stats.cooldown);
		return HERMIT_COOLDOWN;
	}
	if (recheck) {
		atomic64_inc(&recheck_stats.confirmed);
		if (lost)
			atomic64_inc(&recheck_stats.observed_lost);
		return HERMIT_CONFIRMED;
	}
	return !first && ref_age ? HERMIT_CONFIRMED : HERMIT_FIRST_DENSE;
}

static void resized(struct mm_struct *mm, unsigned long addr, bool merge)
{
	unsigned int b = bucket(mm, addr);
	raw_spinlock_t *lock = &locks[b % ARRAY_SIZE(locks)];
	unsigned long flags;
	struct heat_region *r;

	raw_spin_lock_irqsave(lock, flags);
	r = lookup(mm, addr, b);
	if (!r)
		goto unlock;
	if (recent32(merge ? r->split : r->merged, 5 * HZ))
		atomic64_inc(merge ? &merge_after_split : &split_after_merge);
	if (merge)
		r->merged = stamp_now();
	else
		r->split = stamp_now();
	memset(r->observed, 0, sizeof(r->observed));
unlock:
	raw_spin_unlock_irqrestore(lock, flags);
}

void hermit_mthp_merged(struct mm_struct *mm, unsigned long addr,
		       unsigned int order, bool saved_flush)
{
	resized(mm, addr, true);
	atomic64_inc(&merges[order]);
	if (saved_flush)
		atomic64_inc(&collapse_flush_saved);
}

struct age_split_item {
	struct mm_struct *mm;
	u64 ctx_id, epoch;
	unsigned long addr;
	unsigned int order;
	bool from_pte;
};

struct split_probe {
	struct mm_struct *mm;
	unsigned long addr;
	unsigned int samples, mapped;
	unsigned int pebs_samples, pebs_hot;
	unsigned int pebs_first, pebs_last;
	bool reject, merged_cooling, use_pebs;
	bool pmd_mapped, pmd_young;
	DECLARE_BITMAP(hot, HPAGE_PMD_NR);
};

static bool probe_mapping(struct folio *f, struct vm_area_struct *vma,
			  unsigned long addr, void *arg)
{
	struct split_probe *p = arg;
	DEFINE_FOLIO_VMA_WALK(walk, f, vma, addr, 0);

	/* Fork can leave an anon_vma chain without a mapping of this folio. */
	if (!page_vma_mapped_walk(&walk))
		return true;
	if (p->mm || (vma->vm_flags & VM_LOCKED_MASK) || mm_has_notifiers(vma->vm_mm) ||
	    userfaultfd_armed(vma) || !IS_ALIGNED(addr, folio_size(f)))
		goto reject;
	p->mm = vma->vm_mm;
	mmgrab(p->mm);
	p->addr = addr;
	do {
		unsigned int page = (walk.address - addr) >> PAGE_SHIFT;
		pte_t pte;

		if (!walk.pte) {
			pmd_t pmd;

			if (!walk.pmd)
				goto reject;
			pmd = pmdp_get(walk.pmd);
			if (folio_nr_pages(f) != HPAGE_PMD_NR || p->mapped ||
			    walk.address != addr || addr + HPAGE_PMD_SIZE > vma->vm_end ||
			    !pmd_present(pmd) || !pmd_trans_huge(pmd) ||
			    pmd_pfn(pmd) != folio_pfn(f) || !PageAnonExclusive(&f->page))
				goto reject;
			p->mapped = HPAGE_PMD_NR;
			p->pmd_mapped = true;
			p->pmd_young = !!pmd_young(pmd);
			continue;
		}
		pte = ptep_get(walk.pte);
		if (page >= folio_nr_pages(f) || !pte_present(pte) ||
		    pte_pfn(pte) != folio_pfn(f) + page || !PageAnonExclusive(folio_page(f, page)))
			goto reject;
		p->mapped++;
		if (pte_young(pte))
			__set_bit(page, p->hot);
	} while (page_vma_mapped_walk(&walk));
	return true;
reject:
	p->reject = true;
	page_vma_mapped_walk_done(&walk);
	return false;
}

/* Read one region at a time, after dropping the rmap and page table locks. */
static void read_split_heat(struct split_probe *p, unsigned int n)
{
	unsigned long cooldown = msecs_to_jiffies(READ_ONCE(cooldown_ms));
	bool use_feedback = READ_ONCE(hermit_prefetch_feedback);
	unsigned int page;

	p->pebs_first = HPAGE_PMD_NR;
	p->pebs_last = 0;
	for (page = 0; page < n; page += REGION_PAGES) {
		unsigned long addr = p->addr + page * PAGE_SIZE;
		unsigned long base = ALIGN_DOWN(addr, REGION_PAGES * PAGE_SIZE);
		unsigned int b = bucket(p->mm, base), off = (addr - base) >> PAGE_SHIFT;
		raw_spinlock_t *lock = &locks[b % ARRAY_SIZE(locks)];
		const struct heat_region *r;
		struct heat_region snapshot;
		unsigned long flags;
		unsigned int i;
		bool pebs_recent;

		raw_spin_lock_irqsave(lock, flags);
		r = lookup_readonly(p->mm, base, b);
		if (r) {
			snapshot.merged = r->merged;
			memcpy(snapshot.activity, r->activity, sizeof(snapshot.activity));
			if (use_feedback)
				memcpy(snapshot.feedback, r->feedback, sizeof(snapshot.feedback));
			if (p->use_pebs) {
				snapshot.sample_epoch = r->sample_epoch;
				memcpy(snapshot.sample_time, r->sample_time,
				       sizeof(snapshot.sample_time));
				memcpy(snapshot.samples, r->samples, sizeof(snapshot.samples));
			}
		}
		raw_spin_unlock_irqrestore(lock, flags);
		if (!r)
			continue;
		p->merged_cooling |= recent32(snapshot.merged, cooldown);
		pebs_recent = p->use_pebs && recent32(snapshot.sample_epoch, HISTORY_LIFE);
		for (i = 0; i < min_t(unsigned int, n, REGION_PAGES); i++) {
			unsigned int j = off + i;

			if (pebs_recent && snapshot.samples[j]) {
				unsigned int idx = page + i;

				if (idx < p->pebs_first)
					p->pebs_first = idx;
				if (idx > p->pebs_last)
					p->pebs_last = idx;
				p->pebs_samples += snapshot.samples[j];
				p->pebs_hot++;
			}
			if (p->use_pebs && recent32(snapshot.sample_time[j], HISTORY_LIFE)) {
				p->samples += snapshot.samples[j];
				__set_bit(page + i, p->hot);
			}
			if (recent32(snapshot.activity[j], HISTORY_LIFE) ||
			    (use_feedback && recent32(snapshot.feedback[j], HISTORY_LIFE)))
				__set_bit(page + i, p->hot);
		}
	}
}

static int split_target_order(struct split_probe *p, unsigned int n, bool from_pte,
			      unsigned int min_s)
{
	int order, min_ord = READ_ONCE(split_min_order);
	unsigned int hot_pages = bitmap_weight(p->hot, n);
	u32 min_cold_pct = READ_ONCE(split_min_cold_pct);
	bool sampled_enough = p->samples >= max(min_s, 1U);
	bool allow_order0 = sampled_enough || from_pte || n < REGION_PAGES;
	int floor_ord = max_t(int, min_ord, allow_order0 ? 0 : 2);

	if (!hot_pages) {
		if (p->pmd_mapped && p->pmd_young)
			atomic64_inc(&split_pmd_nosample);
		atomic64_inc(&split_all_cold);
		return -1;
	}
	if (hot_pages * 100 > n * READ_ONCE(split_max_hot_pct)) {
		atomic64_inc(&split_too_hot);
		return -1;
	}
	if (p->merged_cooling) {
		atomic64_inc(&split_cooldown);
		return -1;
	}
	if (p->pmd_mapped) {
		unsigned int pmd_min = max(READ_ONCE(pmd_min_samples), 1U);
		unsigned int col_pct = READ_ONCE(pmd_collision_pct);
		unsigned int local_span = READ_ONCE(pmd_local_span);
		unsigned long m = p->pebs_samples, d = p->pebs_hot;
		unsigned long h_max = max_t(unsigned long, 1UL,
				(unsigned long)n * READ_ONCE(split_max_hot_pct) / 100);
		bool local_cluster = local_span && m >= 3 && d &&
				     p->pebs_last >= p->pebs_first &&
				     (p->pebs_last - p->pebs_first + 1) <= local_span;

		if (!local_cluster) {
			if (m < pmd_min) {
				atomic64_inc(&split_low_samples);
				return -1;
			}
			if (col_pct && (!d || m * 100 < d * col_pct ||
					d * (h_max + m) > h_max * m)) {
				atomic64_inc(&split_pmd_no_collision);
				return -1;
			}
		}
	} else if (!from_pte && p->samples < min_s) {
		atomic64_inc(&split_low_samples);
		return -1;
	}

	for (order = REGION_ORDER; order >= floor_ord; order -= 2) {
		unsigned int i, cold_pages = 0, len = BIT(order);
		bool has_dense = false;

		if (len >= n)
			continue;
		for (i = 0; i < n; i += len) {
			unsigned int hits = hweight_long(bitmap_read(p->hot, i, len));

			if (!hits)
				cold_pages += len;
			has_dense |= hits * 2 >= len;
		}
		if (cold_pages * 100 >= n * min_cold_pct && (has_dense || order == floor_ord))
			return order;
	}
	atomic64_inc(&split_no_order);
	return -1;
}

static int split_by_heat(struct folio *f, struct split_probe *p, struct list_head *children,
			 const struct age_split_item *item)
{
	struct rmap_walk_control walk = {
		.rmap_one = probe_mapping, .arg = p, .try_lock = true,
		.anon_lock = folio_lock_anon_vma_read,
	};
	unsigned int i, n = folio_nr_pages(f), min_s = READ_ONCE(split_min_samples);
	int entire, maps, order, result = -1;
	bool pte_excl, pmd_excl;
	u64 epoch;

	p->use_pebs = READ_ONCE(pebs_enabled);
	if ((!item && min_s && !p->use_pebs) || n < 4 || n > HPAGE_PMD_NR ||
	    !folio_test_anon(f) || folio_test_ksm(f) || !folio_test_swapbacked(f) ||
	    folio_test_swapcache(f) || folio_test_writeback(f) || folio_maybe_dma_pinned(f))
		return -1;
	entire = folio_entire_mapcount(f);
	maps = folio_mapcount(f);
	pte_excl = !entire && maps == n;
	pmd_excl = n == HPAGE_PMD_NR && entire == 1 && maps == 1;
	if ((!pte_excl && !pmd_excl) || (pmd_excl && !p->use_pebs))
		return -1;
	if ((item || READ_ONCE(mthp_split_stream_exempt)) && joint_folio_dense_stream(f)) {
		this_cpu_inc(split_stream_skip);
		return -1;
	}

	rmap_walk(f, &walk);
	if (walk.contended) {
		atomic64_inc(&split_contended);
		goto out;
	}
	if (p->reject) {
		atomic64_inc(&split_reject);
		goto out;
	}
	if (p->mapped != n || p->pmd_mapped != pmd_excl)
		goto unmapped;

	epoch = atomic64_read(&p->mm->hermit_mapping_epoch);
	if (item && (item->mm != p->mm || item->addr != p->addr ||
		     item->epoch != epoch || item->order != folio_order(f)))
		goto unmapped;
	read_split_heat(p, n);
	if (epoch != atomic64_read(&p->mm->hermit_mapping_epoch))
		goto unmapped;
	/* A PMD hint still needs a sample if only the page table was split. */
	if (item && !item->from_pte)
		min_s = max(min_s, 1U);
	order = split_target_order(p, n, item && item->from_pte, min_s);
	if (order < 0)
		goto out;
	if (item ? split_folio_to_order(f, order) :
		   split_folio_to_list_to_order(f, children, order)) {
		atomic64_inc(&split_alloc_fail);
		goto out;
	}
	atomic64_inc(&splits[order]);
	if (p->pmd_mapped)
		atomic64_inc(&split_pmd_splits);
	for (i = 0; i < n; i += REGION_PAGES)
		resized(p->mm, p->addr + i * PAGE_SIZE, false);
	result = order;
out:
	if (p->mm)
		mmdrop(p->mm);
	return result;
unmapped:
	atomic64_inc(&split_unmapped);
	goto out;
}

/* Return 2 to protect the original (head) child, 1 to reclaim it. */
int hermit_mthp_split(struct folio *f, struct list_head *cold,
		      struct list_head *hot, unsigned int *requeued_cold)
{
	struct split_probe p = {};
	unsigned long start = folio_pfn(f);
	struct folio *child, *tmp;
	LIST_HEAD(children);
	int order, result;
	unsigned int i;

	*requeued_cold = 0;
	if (!READ_ONCE(hermit_split_enabled))
		return 0;
	order = split_by_heat(f, &p, &children, NULL);
	if (order < 0)
		return 0;
	list_for_each_entry_safe(child, tmp, &children, lru) {
		i = folio_pfn(child) - start;
		if (find_next_bit(p.hot, i + BIT(order), i) < i + BIT(order)) {
			folio_set_active(child);
			list_move_tail(&child->lru, hot);
			atomic64_add(BIT(order), &protected_pages);
		} else {
			*requeued_cold += BIT(order);
		}
	}
	list_splice_tail(&children, cold);
	result = find_first_bit(p.hot, BIT(order)) < BIT(order) ? 2 : 1;
	if (result == 2)
		atomic64_add(BIT(order), &protected_pages);
	atomic64_add(*requeued_cold + (result == 1 ? BIT(order) : 0),
		     &split_cold_pages);
	return result;
}

#define AGE_SPLIT_CAP 512
static DEFINE_SPINLOCK(age_split_lock);
static struct age_split_item age_split_queue[AGE_SPLIT_CAP];
static unsigned int age_split_head, age_split_count, age_split_reserved;

bool hermit_mthp_age_split_pending(void)
{
	return hermit_mthp_age_split_enabled() && READ_ONCE(age_split_count);
}

/* The aging walk holds a page table lock. Drop the hint on contention. */
static bool enqueue_age_split(struct mm_struct *mm, unsigned long addr, unsigned int order,
			      bool from_pte)
{
	u64 epoch = atomic64_read(&mm->hermit_mapping_epoch);
	u64 ctx_id = mm->context.ctx_id;
	struct age_split_item *item;
	unsigned int i, pos;
	unsigned long flags;
	bool wake = false;

	if (!spin_trylock_irqsave(&age_split_lock, flags))
		return false;
	if (!hermit_mthp_age_split_enabled())
		goto out;
	pos = age_split_head;
	for (i = 0; i < age_split_count; i++) {
		item = &age_split_queue[pos];
		if (item->ctx_id == ctx_id && item->epoch == epoch && item->addr == addr) {
			item->from_pte |= from_pte;
			atomic64_inc(&age_split_dedup);
			goto out;
		}
		pos = (pos + 1) % AGE_SPLIT_CAP;
	}
	if (age_split_count == AGE_SPLIT_CAP) {
		atomic64_inc(&age_split_full);
		goto out;
	}
	mmgrab(mm);
	age_split_queue[pos] = (struct age_split_item) {
		.mm = mm, .ctx_id = ctx_id, .epoch = epoch, .addr = addr, .order = order,
		.from_pte = from_pte,
	};
	wake = !age_split_count;
	WRITE_ONCE(age_split_count, age_split_count + 1);
	atomic64_inc(&age_split_enqueued);
out:
	spin_unlock_irqrestore(&age_split_lock, flags);
	return wake;
}

bool hermit_mthp_observe_pte_age(struct mm_struct *mm, struct folio *folio,
				 unsigned long folio_va, bool full_covered,
				 unsigned int folio_young)
{
	if (!full_covered)
		return false;
	this_cpu_inc(age_pte_large);
	if (!folio_young ||
	    folio_young * 100 > folio_nr_pages(folio) * READ_ONCE(split_max_hot_pct) ||
	    joint_folio_dense_stream(folio))
		return false;
	this_cpu_inc(age_pte_sparse);
	return hermit_mthp_age_split_enabled() &&
	       enqueue_age_split(mm, folio_va, folio_order(folio), true);
}

bool hermit_mthp_observe_pmd_age(struct mm_struct *mm, struct folio *folio,
				 unsigned long pmd_va)
{
	this_cpu_inc(age_pmd_young);
	/* Only the worker can establish subpage sparsity for a young PMD. */
	return hermit_mthp_age_split_enabled() && READ_ONCE(pebs_enabled) &&
	       !joint_folio_dense_stream(folio) &&
	       enqueue_age_split(mm, pmd_va, folio_order(folio), false);
}

/* A NULL budget drains the queue even when processing has been disabled. */
static bool dequeue_age_split(struct age_split_item *item, unsigned int *budget)
{
	struct age_split_item *head;
	bool found = false;

	spin_lock_irq(&age_split_lock);
	if (!age_split_count)
		goto out;
	head = &age_split_queue[age_split_head];
	if (budget) {
		unsigned int pages = 1U << head->order;
		unsigned int charge = min(pages - age_split_reserved, *budget);

		if (!hermit_mthp_age_split_enabled())
			goto out;
		/* A PMD can span several scan budgets. Charge each page once. */
		*budget -= charge;
		age_split_reserved += charge;
		if (age_split_reserved < pages)
			goto out;
	}
	*item = *head;
	head->mm = NULL;
	age_split_reserved = 0;
	age_split_head = (age_split_head + 1) % AGE_SPLIT_CAP;
	WRITE_ONCE(age_split_count, age_split_count - 1);
	found = true;
out:
	spin_unlock_irq(&age_split_lock);
	return found;
}

void hermit_mthp_drain_age_split(void)
{
	struct age_split_item item;

	while (dequeue_age_split(&item, NULL))
		mmdrop(item.mm);
}

static void hermit_mthp_age_split_folio(const struct age_split_item *item)
{
	struct mm_struct *mm = item->mm;
	struct folio *f, *target = NULL;
	struct vm_area_struct *vma;
	struct folio_walk fw;

	if (!mmget_not_zero(mm))
		return;
	if (!mmap_read_trylock(mm))
		goto put_mm;
	if (hpage_collapse_test_exit_or_disable(mm) ||
	    atomic64_read(&mm->hermit_mapping_epoch) != item->epoch)
		goto unlock_mm;
	vma = vma_lookup(mm, item->addr);
	if (!vma || !vma_is_anonymous(vma) ||
	    vma->vm_end - item->addr < (PAGE_SIZE << item->order))
		goto unlock_mm;
	f = folio_walk_start(&fw, vma, item->addr, 0);
	if (f) {
		if (folio_test_anon(f) && folio_order(f) == item->order &&
		    !folio_test_swapcache(f) && folio_try_get(f))
			target = f;
		folio_walk_end(&fw, vma);
	}
unlock_mm:
	mmap_read_unlock(mm);
	if (!target)
		goto put_mm;
	if (folio_test_lru(target) && folio_trylock(target)) {
		struct split_probe p = {};

		if (folio_test_lru(target) && !folio_test_swapcache(target) &&
		    hermit_mthp_age_split_enabled() && split_by_heat(target, &p, NULL, item) >= 0)
			atomic64_inc(&age_split_succeeded);
		folio_unlock(target);
	}
	folio_put(target);
put_mm:
	mmput(mm);
}

unsigned int hermit_mthp_process_age_split(unsigned int budget)
{
	unsigned int remaining = budget;
	struct age_split_item item;

	while (remaining && !kthread_should_stop() && hermit_mthp_age_split_pending() &&
	       dequeue_age_split(&item, &remaining)) {
		atomic64_inc(&age_split_processed);
		hermit_mthp_age_split_folio(&item);
		mmdrop(item.mm);
		cond_resched();
	}
	return budget - remaining;
}

#ifdef CONFIG_PERF_EVENTS
static DEFINE_PER_CPU(struct perf_event *[2], pebs_events);
static int hp_state;
static void sample(struct perf_event *ev, struct perf_sample_data *data,
		   struct pt_regs *regs)
{
	struct mm_struct *mm = current->mm;

	if (READ_ONCE(pebs_enabled) && mm && user_mode(regs) &&
	    (data->sample_flags & PERF_SAMPLE_ADDR) && data->addr &&
	    data->addr < TASK_SIZE_MAX)
		record(mm, data->addr, SAMPLE, 0);
}

static int stop_cpu(unsigned int cpu)
{
	for (int i = 0; i < 2; i++) {
		struct perf_event **ev = &per_cpu(pebs_events, cpu)[i];

		if (*ev) {
			perf_event_release_kernel(*ev);
			*ev = NULL;
		}
	}
	return 0;
}

static int start_cpu(unsigned int cpu)
{
	struct perf_event_attr attr = {
		.size = sizeof(attr), .type = PERF_TYPE_RAW, .precise_ip = 1,
		.sample_type = PERF_SAMPLE_ADDR, .wakeup_events = 1, .exclude_kernel = 1,
		.exclude_hv = 1, .exclude_guest = 1,
	};

	for (int i = 0; i < 2; i++) {
		struct perf_event *ev;

		attr.config = i ? store_event : load_event;
		attr.sample_period = i ? 100003 : READ_ONCE(pebs_load_period);
		ev = perf_event_create_kernel_counter(&attr, cpu, NULL, sample, NULL);
		if (IS_ERR(ev)) {
			stop_cpu(cpu);
			/* Failure during initial setup rolls back the events. */
			return READ_ONCE(pebs_enabled) ? 0 : PTR_ERR(ev);
		}
		per_cpu(pebs_events, cpu)[i] = ev;
	}
	return 0;
}

static int configure_pebs(bool on)
{
	int ret;

	if (on == pebs_enabled)
		return 0;
	if (on) {
		if (boot_cpu_data.x86_vendor != X86_VENDOR_INTEL)
			return -EOPNOTSUPP;
		ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "mm/hermit:pebs",
					start_cpu, stop_cpu);
		if (ret < 0)
			return ret;
		hp_state = ret;
		WRITE_ONCE(pebs_enabled, true);
	} else {
		WRITE_ONCE(pebs_enabled, false);
		cpuhp_remove_state(hp_state);
	}
	return 0;
}
#else
static int configure_pebs(bool on) { return on ? -EOPNOTSUPP : 0; }
#endif

/* Enroll resident address spaces when a new order is enabled at runtime. */
static void enroll_existing_mms(void)
{
	int nr = 1;

	for (;;) {
		struct task_struct *task;
		struct mm_struct *mm;
		struct pid *pid;

		rcu_read_lock();
		pid = find_ge_pid(nr, &init_pid_ns);
		if (!pid) {
			rcu_read_unlock();
			break;
		}
		nr = pid_nr(pid) + 1;
		task = pid_task(pid, PIDTYPE_TGID);
		mm = task ? get_task_mm(task) : NULL;
		rcu_read_unlock();
		if (!mm)
			continue;
		if (!mm_flags_test(MMF_VM_HUGEPAGE, mm)) {
			struct vm_area_struct *vma;
			VMA_ITERATOR(vmi, mm, 0);

			mmap_read_lock(mm);
			for_each_vma(vmi, vma) {
				if (vma_is_anonymous(vma) && vma->anon_vma) {
					khugepaged_enter_vma(vma, vma->vm_flags);
					if (mm_flags_test(MMF_VM_HUGEPAGE, mm))
						break;
				}
			}
			mmap_read_unlock(mm);
		}
		mmput(mm);
		cond_resched();
	}
}

enum control {
	SPLIT, ORDERS, PEBS, DENSITY, LOAD_EVENT, STORE_EVENT,
	RECHECK_ENABLE, RECHECK_DELAY, RECHECK_BUDGET,
	SPLIT_MIN_SAMPLES, SPLIT_MAX_HOT_PCT, SPLIT_MIN_COLD_PCT,
	LOAD_PERIOD, SPLIT_MIN_ORDER, AGE_SPLIT_ENABLE, PMD_SPLIT_MAX_CAP,
	PMD_MIN_SAMPLES, PMD_COLLISION_PCT, PMD_LOCAL_SPAN,
};

static void sync_mthp_static_keys(void)
{
	bool tracking = hermit_split_enabled || hermit_collapse_orders || hermit_age_split_enabled;
	bool any_active = tracking || pebs_enabled;

	lockdep_assert_held(&config_lock);
	if (tracking)
		static_branch_enable(&hermit_mthp_tracking_key);
	else
		static_branch_disable(&hermit_mthp_tracking_key);
	if (hermit_collapse_orders)
		static_branch_enable(&hermit_mthp_collapse_key);
	else
		static_branch_disable(&hermit_mthp_collapse_key);
	if (history && any_active)
		static_branch_enable(&hermit_history_allocated);
	else
		static_branch_disable(&hermit_history_allocated);
}

static int control_set(void *data, u64 value)
{
	unsigned long knob = (unsigned long)data;
	int ret = 0;

	if ((knob == ORDERS && (value & ~(u64)(BIT(2) | BIT(4)))) ||
	    ((knob == SPLIT || knob == PEBS || knob == RECHECK_ENABLE ||
	      knob == AGE_SPLIT_ENABLE) && value > 1) ||
	    (knob == SPLIT_MIN_ORDER && value != 0 && value != 2 && value != 4) ||
	    (knob == PMD_SPLIT_MAX_CAP && value > 9) ||
	    (knob == PMD_MIN_SAMPLES && (!value || value > 64)) ||
	    (knob == PMD_COLLISION_PCT && value > 1000) ||
	    (knob == PMD_LOCAL_SPAN && value > 256) ||
	    (knob == RECHECK_DELAY && (value < 50 || value > 1000)) ||
	    (knob == RECHECK_BUDGET && (!value || value > 50)) ||
	    (knob == SPLIT_MIN_SAMPLES && value > 64) ||
	    (knob == SPLIT_MAX_HOT_PCT && (value < 10 || value > 75)) ||
	    (knob == SPLIT_MIN_COLD_PCT && (value < 25 || value > 90)) ||
	    (knob == LOAD_PERIOD && (value < 99 || value > 1000003)) ||
	    (knob == DENSITY && (!value || value > 100)) || value > U32_MAX)
		return -EINVAL;
	mutex_lock(&config_lock);
	if (value && (knob <= PEBS || knob == AGE_SPLIT_ENABLE) &&
	    !static_key_enabled(&hermit_history_allocated)) {
		struct heat_region *table = history;
		size_t bytes = array_size(BIT(HASH_BITS_MTHP), sizeof(*history));

		if (table) {
			synchronize_rcu();
			memset(history, 0, bytes);
		} else {
			table = vzalloc(bytes);
			if (!table) {
				ret = -ENOMEM;
				goto out;
			}
		}
		smp_store_release(&history, table);
		static_branch_enable(&hermit_history_allocated);
	}
	switch (knob) {
	case SPLIT:
		WRITE_ONCE(hermit_split_enabled, value);
		break;
	case ORDERS: {
		unsigned int old = hermit_collapse_orders;

		WRITE_ONCE(hermit_collapse_orders, value);
		/* start_stop_khugepaged() and enrollment consult hermit_mthp_orders(). */
		if (value)
			sync_mthp_static_keys();
		ret = start_stop_khugepaged();
		if (ret)
			WRITE_ONCE(hermit_collapse_orders, old);
		else if (value & ~old)
			enroll_existing_mms();
		break;
	}
	case PEBS:
		ret = configure_pebs(value);
		break;
	case AGE_SPLIT_ENABLE:
		if (value == hermit_mthp_age_split_enabled())
			break;
		WRITE_ONCE(hermit_age_split_enabled, value);
		if (!value)
			hermit_mthp_drain_age_split();
		ret = start_stop_khugepaged();
		if (ret) {
			WRITE_ONCE(hermit_age_split_enabled, !value);
			if (value)
				hermit_mthp_drain_age_split();
		} else if (value) {
			enroll_existing_mms();
		}
		break;
	case SPLIT_MIN_ORDER:
		WRITE_ONCE(split_min_order, value);
		break;
	case PMD_SPLIT_MAX_CAP:
		WRITE_ONCE(pmd_split_max_cap, value);
		break;
	case PMD_MIN_SAMPLES:
		WRITE_ONCE(pmd_min_samples, value);
		break;
	case PMD_COLLISION_PCT:
		WRITE_ONCE(pmd_collision_pct, value);
		break;
	case PMD_LOCAL_SPAN:
		WRITE_ONCE(pmd_local_span, value);
		break;
	case DENSITY:
		WRITE_ONCE(density_pct, value);
		break;
	case SPLIT_MIN_SAMPLES:
		WRITE_ONCE(split_min_samples, value);
		break;
	case SPLIT_MAX_HOT_PCT:
		WRITE_ONCE(split_max_hot_pct, value);
		break;
	case SPLIT_MIN_COLD_PCT:
		WRITE_ONCE(split_min_cold_pct, value);
		break;
	case RECHECK_ENABLE:
		spin_lock(&recheck_lock);
		WRITE_ONCE(mthp_recheck_enable, value);
		spin_unlock(&recheck_lock);
		if (!value)
			hermit_mthp_drain_recheck();
		break;
	case RECHECK_DELAY:
		WRITE_ONCE(mthp_recheck_delay_ms, value);
		break;
	case RECHECK_BUDGET:
		WRITE_ONCE(mthp_recheck_budget_pct, value);
		break;
	default:
		if (pebs_enabled)
			ret = -EBUSY;
		else if (knob == LOAD_PERIOD)
			WRITE_ONCE(pebs_load_period, value);
		else if (knob == LOAD_EVENT)
			load_event = value;
		else
			store_event = value;
	}
out:
	sync_mthp_static_keys();
	mutex_unlock(&config_lock);
	return ret;
}
static int control_get(void *data, u64 *value)
{
	switch ((unsigned long)data) {
	case SPLIT: *value = READ_ONCE(hermit_split_enabled); break;
	case ORDERS: *value = READ_ONCE(hermit_collapse_orders); break;
	case PEBS: *value = READ_ONCE(pebs_enabled); break;
	case DENSITY: *value = READ_ONCE(density_pct); break;
	case LOAD_EVENT: *value = READ_ONCE(load_event); break;
	case LOAD_PERIOD:
		*value = READ_ONCE(pebs_load_period);
		break;
	case AGE_SPLIT_ENABLE:
		*value = hermit_mthp_age_split_enabled();
		break;
	case SPLIT_MIN_ORDER:
		*value = READ_ONCE(split_min_order);
		break;
	case PMD_SPLIT_MAX_CAP:
		*value = READ_ONCE(pmd_split_max_cap);
		break;
	case PMD_MIN_SAMPLES:
		*value = READ_ONCE(pmd_min_samples);
		break;
	case PMD_COLLISION_PCT:
		*value = READ_ONCE(pmd_collision_pct);
		break;
	case PMD_LOCAL_SPAN:
		*value = READ_ONCE(pmd_local_span);
		break;
	case SPLIT_MIN_SAMPLES:
		*value = READ_ONCE(split_min_samples);
		break;
	case SPLIT_MAX_HOT_PCT:
		*value = READ_ONCE(split_max_hot_pct);
		break;
	case SPLIT_MIN_COLD_PCT:
		*value = READ_ONCE(split_min_cold_pct);
		break;
	case RECHECK_ENABLE:
		*value = READ_ONCE(mthp_recheck_enable);
		break;
	case RECHECK_DELAY:
		*value = READ_ONCE(mthp_recheck_delay_ms);
		break;
	case RECHECK_BUDGET:
		*value = READ_ONCE(mthp_recheck_budget_pct);
		break;
	default: *value = READ_ONCE(store_event); break;
	}
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(control_fops, control_get, control_set, "%llu\n");

static int mthp_stats_show(struct seq_file *s, void *v)
{
	s64 total_sampled = 0, total_offered = 0, total_neighbour_hits = 0;
	s64 total_ra_hits = 0, total_split_stream_skip = 0;
	u64 total_pte_large = 0, total_pte_sparse = 0, total_pmd_young = 0;
	u64 epoch_bumps = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		epoch_bumps += READ_ONCE(per_cpu(hermit_epoch_bumps, cpu));
		total_sampled += READ_ONCE(per_cpu(sampled, cpu));
		total_offered += READ_ONCE(per_cpu(offered, cpu));
		total_neighbour_hits += READ_ONCE(per_cpu(neighbour_hits, cpu));
		total_ra_hits += READ_ONCE(per_cpu(ra_hits, cpu));
		total_split_stream_skip += READ_ONCE(per_cpu(split_stream_skip, cpu));
		total_pte_large += READ_ONCE(per_cpu(age_pte_large, cpu));
		total_pte_sparse += READ_ONCE(per_cpu(age_pte_sparse, cpu));
		total_pmd_young += READ_ONCE(per_cpu(age_pmd_young, cpu));
	}

	seq_puts(s, "order splits merges\n");
	for (int i = 0; i <= 4; i += 2)
		seq_printf(s, "%d %lld %lld\n", i, atomic64_read(&splits[i]), atomic64_read(&merges[i]));
	seq_printf(s, "samples %lld\nprotected_pages %lld\nsplit_after_merge_5s %lld\nmerge_after_split_5s %lld\n"
		   "ra_hits %lld\nneighbours_offered %lld\nneighbours_used %lld\n",
		   total_sampled, atomic64_read(&protected_pages),
		   atomic64_read(&split_after_merge), atomic64_read(&merge_after_split),
		   total_ra_hits, total_offered, total_neighbour_hits);
	seq_printf(s, "collapse_flush_saved %lld\n",
		   atomic64_read(&collapse_flush_saved));
	seq_printf(s, "epoch_bumps %llu\n", epoch_bumps);
	seq_printf(s, "region_evictions %lld\n", atomic64_read(&region_evictions));
	seq_printf(s, "split_contended %lld\n", atomic64_read(&split_contended));
	seq_printf(s, "split_reject %lld\n", atomic64_read(&split_reject));
	seq_printf(s, "split_unmapped %lld\n", atomic64_read(&split_unmapped));
	seq_printf(s, "split_all_cold %lld\n", atomic64_read(&split_all_cold));
	seq_printf(s, "split_low_samples %lld\n", atomic64_read(&split_low_samples));
	seq_printf(s, "split_too_hot %lld\n", atomic64_read(&split_too_hot));
	seq_printf(s, "split_cooldown %lld\n", atomic64_read(&split_cooldown));
	seq_printf(s, "split_no_order %lld\n", atomic64_read(&split_no_order));
	seq_printf(s, "split_alloc_fail %lld\n", atomic64_read(&split_alloc_fail));
	seq_printf(s, "split_cold_pages %lld\n", atomic64_read(&split_cold_pages));
	seq_printf(s, "split_stream_skip %lld\n", total_split_stream_skip);
	seq_printf(s, "split_pmd_splits %lld\n", atomic64_read(&split_pmd_splits));
	seq_printf(s, "split_pmd_nosample %lld\n", atomic64_read(&split_pmd_nosample));
	seq_printf(s, "age_pte_large %llu\n", total_pte_large);
	seq_printf(s, "age_pte_sparse %llu\n", total_pte_sparse);
	seq_printf(s, "age_pmd_young %llu\n", total_pmd_young);
	seq_printf(s, "age_split_enqueued %lld\n", atomic64_read(&age_split_enqueued));
	seq_printf(s, "age_split_dedup %lld\n", atomic64_read(&age_split_dedup));
	seq_printf(s, "age_split_full %lld\n", atomic64_read(&age_split_full));
	seq_printf(s, "age_split_processed %lld\n", atomic64_read(&age_split_processed));
	seq_printf(s, "age_split_succeeded %lld\n", atomic64_read(&age_split_succeeded));
	seq_puts(s, "split_pmd_cap_skip 0\n");
	seq_printf(s, "split_pmd_no_collision %lld\npmd_collapse_blocked %lld\n",
		   atomic64_read(&split_pmd_no_collision), atomic64_read(&pmd_collapse_blocked));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mthp_stats);

static int mthp_recheck_stats_show(struct seq_file *s, void *v)
{
#define show_stat(name) seq_printf(s, #name " %lld\n", atomic64_read(&recheck_stats.name))
	show_stat(enqueued);
	show_stat(dedup);
	show_stat(full);
	show_stat(expired);
	show_stat(stale_epoch);
	show_stat(exit);
	show_stat(trylock_fail);
	show_stat(vma_gone);
	show_stat(rechecked);
	show_stat(confirmed);
	show_stat(merged);
	show_stat(sparse);
	show_stat(cooldown);
	show_stat(pte_missing);
	show_stat(present_large);
	show_stat(observed_lost);
	show_stat(delay_lt200ms);
	show_stat(delay_200_400ms);
	show_stat(delay_400_1000ms);
	show_stat(delay_ge1000ms);
#undef show_stat
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mthp_recheck_stats);

void hermit_mthp_init(struct dentry *root)
{
	static const char *const names[] = {
		"mthp_split_enable", "mthp_collapse_orders", "mthp_pebs_enable",
		"mthp_density_pct", "mthp_pebs_load_event", "mthp_pebs_store_event",
		"mthp_recheck_enable", "mthp_recheck_delay_ms", "mthp_recheck_budget_pct",
		"mthp_split_min_samples", "mthp_split_max_hot_pct", "mthp_split_min_cold_pct",
		"mthp_pebs_load_period", "mthp_split_min_order", "mthp_age_split_enable",
		"mthp_pmd_split_max_cap", "mthp_pmd_min_samples", "mthp_pmd_collision_pct",
		"mthp_pmd_local_span",
	};

	for (int i = 0; i < ARRAY_SIZE(locks); i++)
		raw_spin_lock_init(&locks[i]);
	for (unsigned long i = 0; i < ARRAY_SIZE(names); i++)
		debugfs_create_file(names[i], 0600, root, (void *)i, &control_fops);
	debugfs_create_u32("mthp_cooldown_ms", 0600, root, &cooldown_ms);
	debugfs_create_bool("mthp_pmd_collapse_guard", 0600, root, &pmd_collapse_guard);
	debugfs_create_bool("mthp_split_stream_exempt", 0600, root,
			    &mthp_split_stream_exempt);
	debugfs_create_bool("mthp_prefetch_feedback", 0600, root, &hermit_prefetch_feedback);
	debugfs_create_file("mthp_stats", 0400, root, NULL, &mthp_stats_fops);
	debugfs_create_file("mthp_recheck_stats", 0400, root, NULL, &mthp_recheck_stats_fops);
}
#endif
