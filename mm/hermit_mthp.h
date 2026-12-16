/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_HERMIT_MTHP_H
#define MM_HERMIT_MTHP_H
#include <linux/types.h>
#include <linux/compiler.h>
#include <linux/jump_label.h>
#include <linux/percpu.h>
#include <linux/mm_types.h>
struct folio;
struct mm_struct;
struct vm_area_struct;
struct dentry;
struct list_head;

enum hermit_collapse_result {
	HERMIT_COLLAPSE_NONE,
	HERMIT_COLLAPSE_FIRST_DENSE,
	HERMIT_COLLAPSE_MERGED,
};

enum hermit_density {
	HERMIT_SPARSE, HERMIT_COOLDOWN, HERMIT_FIRST_DENSE, HERMIT_CONFIRMED
};

enum hermit_recheck_miss {
	HERMIT_MISS_OTHER, HERMIT_MISS_PTE, HERMIT_MISS_LARGE,
};

#if defined(CONFIG_HERMIT) && defined(CONFIG_MEMCG) && defined(CONFIG_THP_SWAP)
DECLARE_STATIC_KEY_FALSE(hermit_history_allocated);
DECLARE_STATIC_KEY_FALSE(hermit_mthp_tracking_key);
DECLARE_STATIC_KEY_FALSE(hermit_mthp_collapse_key);
DECLARE_PER_CPU(u64, hermit_epoch_bumps);
/* PEBS can collect while resizing is off. VA reuse must discard such samples
 * even across a disable/enable cycle in the same address space.
 */
static inline void hermit_mthp_invalidate(struct mm_struct *mm)
{
	if (static_branch_unlikely(&hermit_history_allocated)) {
		atomic64_inc(&mm->hermit_mapping_epoch);
		this_cpu_inc(hermit_epoch_bumps);
	}
}
extern bool hermit_split_enabled;
extern bool hermit_age_split_enabled;
extern unsigned int hermit_collapse_orders;
extern bool hermit_prefetch_feedback;
static inline unsigned int hermit_mthp_orders(void)
{
	return static_branch_unlikely(&hermit_mthp_collapse_key) ?
		READ_ONCE(hermit_collapse_orders) : 0U;
}
static inline bool hermit_mthp_tracking(void)
{
	return static_branch_unlikely(&hermit_mthp_tracking_key);
}

static inline bool hermit_mthp_age_split_enabled(void)
{
	return READ_ONCE(hermit_age_split_enabled);
}

bool hermit_mthp_age_split_pending(void);
bool hermit_mthp_observe_pte_age(struct mm_struct *mm, struct folio *folio,
				 unsigned long folio_va, bool full_covered,
				 unsigned int folio_young);
bool hermit_mthp_observe_pmd_age(struct mm_struct *mm, struct folio *folio,
				 unsigned long pmd_va);
unsigned int hermit_mthp_process_age_split(unsigned int budget);
void hermit_mthp_drain_age_split(void);
void hermit_mthp_wake_khugepaged(void);

static inline bool hermit_mthp_feedback_enabled(void)
{
	return READ_ONCE(hermit_prefetch_feedback);
}

void hermit_mthp_init(struct dentry *root);
void hermit_mthp_young(struct mm_struct *mm, unsigned long addr, unsigned long pfn);
void hermit_mthp_prefetched(struct mm_struct *mm, unsigned long addr, unsigned long pfn);
void hermit_mthp_ra_hit(struct mm_struct *mm, unsigned long addr);
bool hermit_mthp_pmd_collapse_strict(void);
unsigned int hermit_mthp_density_pct(void);
bool hermit_mthp_allow_pmd_collapse(struct mm_struct *mm, unsigned long addr);
void hermit_mthp_note_pmd_collapse_blocked(void);
int hermit_mthp_split(struct folio *f, struct list_head *cold,
		      struct list_head *hot, unsigned int *requeued_cold);
enum hermit_density hermit_mthp_dense(struct mm_struct *mm, unsigned long addr,
				      unsigned int order, unsigned long young,
				      bool recheck, unsigned long since_jiffies);
void hermit_mthp_merged(struct mm_struct *mm, unsigned long addr,
		       unsigned int order, bool saved_flush);
enum hermit_collapse_result
hermit_mthp_collapse(struct vm_area_struct *vma, unsigned long addr,
		     unsigned int order, bool recheck, unsigned long since_jiffies);
void hermit_mthp_recheck_miss(struct mm_struct *mm, unsigned long addr,
			      unsigned int order, enum hermit_recheck_miss miss);
bool hermit_mthp_scan(struct vm_area_struct *vma, unsigned long addr,
		      unsigned int order);
unsigned int hermit_mthp_process_recheck(unsigned int budget);
void hermit_mthp_drain_recheck(void);
bool hermit_mthp_recheck_pending(void);
unsigned int hermit_mthp_recheck_budget(unsigned int pages);
#else
#define hermit_mthp_invalidate(mm) do {} while (0)
#define hermit_split_enabled false
#define hermit_collapse_orders 0U
#define hermit_prefetch_feedback false
#define hermit_mthp_orders() 0U
#define hermit_mthp_tracking() false
#define hermit_mthp_init(root) do {} while (0)
#define hermit_mthp_young(mm, addr, pfn) do {} while (0)
#define hermit_mthp_prefetched(mm, addr, pfn) do {} while (0)
#define hermit_mthp_ra_hit(mm, addr) do {} while (0)
static inline bool hermit_mthp_pmd_collapse_strict(void)
{
	return false;
}

static inline unsigned int hermit_mthp_density_pct(void)
{
	return 0;
}

static inline bool hermit_mthp_allow_pmd_collapse(struct mm_struct *mm, unsigned long addr)
{
	return true;
}

static inline void hermit_mthp_note_pmd_collapse_blocked(void)
{
}

static inline bool hermit_mthp_age_split_enabled(void)
{
	return false;
}

static inline bool hermit_mthp_age_split_pending(void)
{
	return false;
}

static inline bool hermit_mthp_observe_pte_age(struct mm_struct *mm, struct folio *folio,
					       unsigned long folio_va, bool full_covered,
					       unsigned int folio_young)
{
	return false;
}

static inline bool hermit_mthp_observe_pmd_age(struct mm_struct *mm, struct folio *folio,
					       unsigned long pmd_va)
{
	return false;
}

static inline unsigned int hermit_mthp_process_age_split(unsigned int budget)
{
	return 0;
}

static inline void hermit_mthp_drain_age_split(void)
{
}

static inline void hermit_mthp_wake_khugepaged(void)
{
}

static inline bool hermit_mthp_feedback_enabled(void)
{
	return false;
}

static inline int hermit_mthp_split(struct folio *f, struct list_head *cold,
				    struct list_head *hot, unsigned int *requeued_cold)
{
	*requeued_cold = 0;
	return 0;
}

static inline enum hermit_density
hermit_mthp_dense(struct mm_struct *mm, unsigned long addr, unsigned int order,
		  unsigned long young, bool recheck, unsigned long since_jiffies)
{
	return HERMIT_SPARSE;
}

static inline enum hermit_collapse_result
hermit_mthp_collapse(struct vm_area_struct *vma, unsigned long addr,
		     unsigned int order, bool recheck, unsigned long since_jiffies)
{
	return HERMIT_COLLAPSE_NONE;
}

static inline void hermit_mthp_merged(struct mm_struct *mm, unsigned long addr,
				      unsigned int order, bool saved_flush)
{
}

static inline void hermit_mthp_recheck_miss(struct mm_struct *mm,
					    unsigned long addr, unsigned int order,
					    enum hermit_recheck_miss miss)
{
}

static inline bool hermit_mthp_scan(struct vm_area_struct *vma, unsigned long addr,
				    unsigned int order)
{
	return false;
}

static inline unsigned int hermit_mthp_process_recheck(unsigned int budget)
{
	return 0;
}

static inline void hermit_mthp_drain_recheck(void)
{
}

static inline bool hermit_mthp_recheck_pending(void)
{
	return false;
}

static inline unsigned int hermit_mthp_recheck_budget(unsigned int pages)
{
	return 0;
}
#endif
#endif
