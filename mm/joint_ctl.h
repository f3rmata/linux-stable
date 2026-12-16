/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_JOINT_CTL_H
#define MM_JOINT_CTL_H

#include <linux/jump_label.h>

enum cold_ro_stat {
	COLD_RO_TO_CACHE, COLD_WR_DIRECT_O0, COLD_STREAM_DIRECT,
	COLD_CACHE_HITS, COLD_CLEAN_RECLAIM_PAGES, COLD_OUT_OF_SCOPE,
	COLD_STREAM_STAGE2, COLD_STREAM_O0_CACHE,
	COLD_CACHE_WAIT, COLD_DIRECT_WAIT, COLD_RO_NR_STATS,
};

struct joint_stream_decision {
	unsigned long vma_start;
	unsigned long vma_end;
	u32 stream_pages;
	u8 run;
	u8 max_order;
	bool valid;
	bool admitted;
	bool coalesce_admitted;
};

#if defined(CONFIG_HERMIT) && defined(CONFIG_MEMCG) && defined(CONFIG_TRANSPARENT_HUGEPAGE)
DECLARE_STATIC_KEY_FALSE(joint_cold_ro_key);
DECLARE_STATIC_KEY_FALSE(joint_ctl_key);
DECLARE_STATIC_KEY_FALSE(joint_anon_cap_key);
extern u32 joint_cold_ro_swapcache;
static inline u32 joint_cold_ro_mode(void)
{
	if (!static_branch_unlikely(&joint_cold_ro_key))
		return 0;
	return READ_ONCE(joint_cold_ro_swapcache);
}

void joint_cold_ro_count(enum cold_ro_stat stat, unsigned long n);
bool joint_task_stream_eval(struct vm_fault *vmf, struct joint_stream_decision *d);
void joint_task_stream_commit(struct vm_fault *vmf, const struct joint_stream_decision *d,
			      unsigned long start, unsigned int nr);
bool joint_task_stream_check(struct mm_struct *mm, unsigned long addr);
void joint_task_stream_reset(void);
void joint_task_stream_record_order(unsigned int order);
unsigned int joint_memcg_cap(struct mm_struct *mm, swp_entry_t entry);
void joint_observe_fault(struct vm_fault *vmf, swp_entry_t entry);

extern u32 residency_probe_mode, probe_shift;
extern unsigned int joint_ctl_enable;
extern u32 joint_stream_relax_mode;
extern u32 joint_task_stream_runs;
extern u32 joint_coalesce_min_run;
extern u32 joint_stream_max_gap;
extern u32 joint_stream_stage1_order;
extern u32 joint_stream_stage2_pages;
extern u32 joint_stream_hit_advance;
static inline bool joint_stream_advance_hits(void)
{
	return READ_ONCE(joint_stream_hit_advance);
}
extern u32 joint_anon_cap_enable;
extern u64 joint_enabled_since_ns;
bool joint_folio_dense_stream(struct folio *folio);
u64 joint_cap9_since_ns(struct mem_cgroup *memcg);
static inline bool joint_enabled(void)
{
	return static_branch_unlikely(&joint_ctl_key);
}
static inline bool joint_sampling(void)
{
	return joint_enabled() || READ_ONCE(residency_probe_mode) == 4;
}

/* Set only on a fully installed PTE mapping. Its first rmap removal
 * cancels the sample, including COW, migration, split and process exit.
 * Always drop outstanding marks, even after the knob is turned off.
 */
#define PG_joint_sample PG_dropbehind
static_assert(PG_joint_sample >= 8 && !(PAGE_FLAGS_SECOND & BIT(PG_joint_sample)));
static inline bool joint_tagged(struct folio *folio)
{
	return folio_test_large(folio) && folio_test_anon(folio) &&
	       test_bit(PG_joint_sample, &folio_page(folio, 1)->flags.f);
}
enum joint_event {
	J_TAGGED, J_OK, J_RANGE, J_MAPCOUNT, J_PFN, J_NOTAG, J_UNCERTAIN,
	J_CANCELLED, J_QUEUED, J_DELAY_OK, J_NR_EVENTS,
};

void joint_count(struct folio *folio, enum joint_event event);
static inline void joint_cancel(struct folio *folio)
{
	if (joint_tagged(folio) && test_and_clear_bit(PG_joint_sample,
					&folio_page(folio, 1)->flags.f))
		joint_count(folio, J_CANCELLED);
}
void joint_sample_init(void);
void joint_sample_install(struct folio *folio, unsigned int demand);
extern u64 joint_predict_since_ns;

static inline u64 joint_predict_epoch(void)
{
	u64 predict = smp_load_acquire(&joint_predict_since_ns);
	u64 joint = smp_load_acquire(&joint_enabled_since_ns);

	return predict && joint ? max(predict, joint) : 0;
}

bool joint_predict_ready(struct mem_cgroup *cg, unsigned int order, u64 epoch);
void joint_predict_observe(struct folio *folio, u64 epoch, bool predicted,
			   bool single);

int joint_harvest(struct folio *folio, struct vm_area_struct *vma,
		   unsigned long addr, pte_t *ptep, int demand);
void joint_explored(struct folio *folio);
int joint_stats_show(struct seq_file *m, void *unused);
void joint_record(struct folio *folio, unsigned int nr, unsigned int young);
unsigned long joint_anon_orders(struct vm_area_struct *vma, unsigned long orders);
unsigned long joint_orders(struct vm_fault *vmf, swp_entry_t entry,
			   unsigned long orders, unsigned long reserve,
			   unsigned int *explore);
unsigned long joint_orders_with_stream(struct vm_fault *vmf, swp_entry_t entry,
				      unsigned long orders, unsigned long reserve,
				      unsigned int *explore,
				      const struct joint_stream_decision *stream_dec);
static inline void joint_before_clear(struct folio *folio, struct vm_area_struct *vma,
				      unsigned long addr, pte_t *ptep)
{
	if (unlikely(joint_sampling()) && joint_tagged(folio))
		joint_harvest(folio, vma, addr, ptep, -1);
}
#else
static inline u32 joint_cold_ro_mode(void) { return 0; }
static inline bool joint_stream_advance_hits(void) { return false; }
static inline void joint_cold_ro_count(enum cold_ro_stat stat, unsigned long n) {}
static inline bool joint_task_stream_eval(struct vm_fault *vmf, struct joint_stream_decision *d)
{
	return false;
}
static inline void joint_task_stream_commit(struct vm_fault *vmf,
					    const struct joint_stream_decision *d,
					    unsigned long start, unsigned int nr) {}
static inline bool joint_task_stream_check(struct mm_struct *mm,
					   unsigned long addr)
{
	return false;
}

static inline void joint_task_stream_reset(void) {}
static inline void joint_task_stream_record_order(unsigned int order) {}
static inline unsigned int joint_memcg_cap(struct mm_struct *mm,
					   swp_entry_t entry)
{
	return 0;
}

static inline void joint_observe_fault(struct vm_fault *vmf, swp_entry_t entry) {}

static inline unsigned long joint_anon_orders(struct vm_area_struct *vma,
					      unsigned long orders)
{
	return orders;
}

static inline bool joint_folio_dense_stream(struct folio *folio)
{
	return false;
}

static inline bool joint_enabled(void) { return false; }
static inline void joint_explored(struct folio *folio) {}
static inline void joint_cancel(struct folio *folio) {}
static inline void joint_before_clear(struct folio *folio, struct vm_area_struct *vma,
				      unsigned long addr, pte_t *ptep) {}
#endif
#endif
