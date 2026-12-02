/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MM_HERMIT_RESIDENCY_H
#define _MM_HERMIT_RESIDENCY_H

enum residency_stat {
	CANDIDATES, REJECTED, CHARGED, INSTALLED,
	SAMPLED, HARVESTED, LOST_FREE, LOST_SPLIT, LOST_MIGRATE, LOST_MAPPING,
	WRITE_FAULT_SKIPPED, TOTAL_SUBPAGES, YOUNG_SUBPAGES, UTIL_0, UTIL_1,
	UTIL_2, UTIL_3, UTIL_4, ALL_CLEAN, CLEAN_BYTES, PARTIAL_DIRTY,
	PARTIAL_CLEAN_BYTES, DIRTY_RUNS, FULL_DIRTY, NR_RESIDENCY_STATS
};

#ifdef CONFIG_HERMIT
extern unsigned long reserve_gate_pages;
extern u32 residency_probe_mode;
static inline bool hermit_legacy_probe_enabled(void)
{
	u32 mode = READ_ONCE(residency_probe_mode);

	return mode >= 1 && mode <= 3;
}
void hermit_residency_init(struct dentry *root);
void hermit_residency_count(unsigned int order, enum residency_stat stat);
#ifdef CONFIG_MEMCG
bool hermit_reserve_reject(struct mm_struct *mm, swp_entry_t entry,
			   unsigned int order, unsigned long reserve);
#else
static inline bool hermit_reserve_reject(struct mm_struct *mm, swp_entry_t entry,
					 unsigned int order, unsigned long reserve)
{
	return false;
}
#endif
bool hermit_probe_install(struct folio *folio, struct mm_struct *mm,
			  unsigned long addr, pte_t *ptep, pte_t pte, unsigned int idx,
			  unsigned int nr, bool write_fault);
void hermit_probe_harvest(struct folio *folio, struct vm_area_struct *vma,
			  unsigned long address, pte_t *ptep);

/* PG_swapbacked is head-only; the first eight tail bits hold the order. */
enum { PG_hermit_residency = PG_swapbacked };
static inline bool hermit_probe_tagged(struct folio *folio)
{
	return folio_test_large(folio) && folio_test_anon(folio) &&
		test_bit(PG_hermit_residency, &folio_page(folio, 1)->flags.f);
}

static inline void hermit_probe_lost(struct folio *folio, enum residency_stat why)
{
	if (hermit_probe_tagged(folio) &&
	    test_and_clear_bit(PG_hermit_residency, &folio_page(folio, 1)->flags.f))
		hermit_residency_count(folio_order(folio), why);
}
#else
static inline void hermit_probe_lost(struct folio *folio, enum residency_stat why) {}
#endif
#endif
