/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_JOINT_CTL_H
#define MM_JOINT_CTL_H

enum cold_ro_stat {
	COLD_RO_TO_CACHE, COLD_WR_DIRECT_O0, COLD_STREAM_DIRECT,
	COLD_CACHE_HITS, COLD_CLEAN_RECLAIM_PAGES, COLD_OUT_OF_SCOPE,
	COLD_RO_NR_STATS,
};

#if defined(CONFIG_HERMIT) && defined(CONFIG_MEMCG) && defined(CONFIG_TRANSPARENT_HUGEPAGE)
extern u32 joint_cold_ro_swapcache;
static inline u32 joint_cold_ro_mode(void)
{
	return READ_ONCE(joint_cold_ro_swapcache);
}

void joint_cold_ro_count(enum cold_ro_stat stat, unsigned long n);
bool joint_task_stream_check(struct mm_struct *mm, unsigned long addr);
void joint_task_stream_reset(void);
void joint_task_stream_record_order(unsigned int order);
unsigned int joint_memcg_cap(struct mm_struct *mm, swp_entry_t entry);
void joint_observe_fault(struct vm_fault *vmf, swp_entry_t entry);

extern u32 residency_probe_mode, probe_shift;
extern unsigned int joint_ctl_enable;
extern u32 joint_stream_relax_mode;
extern u32 joint_task_stream_runs;
extern u32 joint_anon_cap_enable;
extern u64 joint_enabled_since_ns;
bool joint_folio_dense_stream(struct folio *folio);
u64 joint_cap9_since_ns(struct mem_cgroup *memcg);
static inline bool joint_enabled(void)
{
	return READ_ONCE(joint_ctl_enable);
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
static inline void joint_before_clear(struct folio *folio, struct vm_area_struct *vma,
				      unsigned long addr, pte_t *ptep)
{
	if (unlikely(joint_sampling()) && joint_tagged(folio))
		joint_harvest(folio, vma, addr, ptep, -1);
}
#else
static inline u32 joint_cold_ro_mode(void) { return 0; }
static inline void joint_cold_ro_count(enum cold_ro_stat stat, unsigned long n) {}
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
