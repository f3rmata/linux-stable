/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_JOINT_CTL_H
#define MM_JOINT_CTL_H

#if defined(CONFIG_HERMIT) && defined(CONFIG_MEMCG) && defined(CONFIG_TRANSPARENT_HUGEPAGE)
extern u32 residency_probe_mode, probe_shift;
extern unsigned int joint_ctl_enable;
extern u64 joint_enabled_since_ns;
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
static inline void joint_cancel(struct folio *folio)
{
	if (joint_tagged(folio))
		clear_bit(PG_joint_sample, &folio_page(folio, 1)->flags.f);
}
void joint_harvest(struct folio *folio, struct vm_area_struct *vma,
		   unsigned long addr, pte_t *ptep);
void joint_explored(struct folio *folio);
int joint_stats_show(struct seq_file *m, void *unused);
void joint_record(struct folio *folio, unsigned int nr, unsigned int young);
unsigned long joint_orders(struct vm_fault *vmf, swp_entry_t entry,
			   unsigned long orders, unsigned long reserve,
			   unsigned int *explore);
static inline void joint_before_clear(struct folio *folio, struct vm_area_struct *vma,
				      unsigned long addr, pte_t *ptep)
{
	if (unlikely(joint_sampling()) && joint_tagged(folio))
		joint_harvest(folio, vma, addr, ptep);
}
#else
static inline bool joint_enabled(void) { return false; }
static inline void joint_explored(struct folio *folio) {}
static inline void joint_cancel(struct folio *folio) {}
static inline void joint_before_clear(struct folio *folio, struct vm_area_struct *vma,
				      unsigned long addr, pte_t *ptep) {}
#endif
#endif
