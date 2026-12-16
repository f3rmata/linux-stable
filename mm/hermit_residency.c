// SPDX-License-Identifier: GPL-2.0
#include <linux/debugfs.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include "hermit_residency.h"
#include "joint_ctl.h"

#ifdef CONFIG_HERMIT
unsigned long reserve_gate_pages;
u32 residency_probe_mode;
u32 probe_shift;
static atomic64_t counts[10][NR_RESIDENCY_STATS];
static const char * const names[] = {
	"candidates", "rejected", "charged", "installed", "sampled", "harvested",
	"lost_free", "lost_split", "lost_migrate", "lost_mapping", "write_fault_skipped",
	"total_subpages", "young_subpages", "util_lt_12_5", "util_12_5_25",
	"util_25_50", "util_50_75", "util_ge_75", "all_clean_folios", "all_clean_bytes",
	"partial_dirty_folios", "partial_dirty_clean_bytes", "partial_dirty_runs",
	"full_dirty_folios"
};
static_assert(ARRAY_SIZE(names) == NR_RESIDENCY_STATS);
static_assert(PG_hermit_residency >= 8 && !(PAGE_FLAGS_SECOND & BIT(PG_hermit_residency)));

void hermit_residency_count(unsigned int order, enum residency_stat stat)
{
	if (order < ARRAY_SIZE(counts))
		atomic64_inc(&counts[order][stat]);
}

static int residency_show(struct seq_file *s, void *unused)
{
	bool probe = !!s->private;
	int first = probe ? SAMPLED : CANDIDATES, end = probe ? NR_RESIDENCY_STATS : SAMPLED;
	int k, i;

	seq_puts(s, "order");
	for (i = first; i < end; i++)
		seq_printf(s, " %s", names[i]);
	seq_putc(s, '\n');
	for (k = probe ? 2 : 0; k < ARRAY_SIZE(counts); k++) {
		seq_printf(s, "%d", k);
		for (i = first; i < end; i++)
			seq_printf(s, " %lld", atomic64_read(&counts[k][i]));
		seq_putc(s, '\n');
	}
	return 0;
}

static ssize_t residency_write(struct file *file, const char __user *buf,
			       size_t len, loff_t *ppos)
{
	bool probe = !!file_inode(file)->i_private;
	unsigned int value;
	int k, i;

	if (kstrtouint_from_user(buf, len, 0, &value) || value)
		return -EINVAL;
	for (k = 0; k < ARRAY_SIZE(counts); k++)
		for (i = probe ? SAMPLED : CANDIDATES; i < (probe ? NR_RESIDENCY_STATS : SAMPLED); i++)
			atomic64_set(&counts[k][i], 0);
	return len;
}
DEFINE_SHOW_STORE_ATTRIBUTE(residency);

#if defined(CONFIG_MEMCG) && defined(CONFIG_TRANSPARENT_HUGEPAGE)
/* Serialize debugfs writers so repeated nonzero writes preserve the epoch. */
static DEFINE_MUTEX(joint_enable_lock);
DEFINE_STATIC_KEY_FALSE(joint_cold_ro_key);
DEFINE_STATIC_KEY_FALSE(joint_ctl_key);
DEFINE_STATIC_KEY_FALSE(joint_anon_cap_key);
u64 joint_enabled_since_ns __read_mostly;
u32 joint_stream_relax_mode __read_mostly = 2;
u32 joint_task_stream_runs __read_mostly = 12;
u32 joint_coalesce_min_run __read_mostly = 24;
u32 joint_stream_max_gap __read_mostly = 4;
u32 joint_stream_stage1_order __read_mostly = 6;
u32 joint_stream_stage2_pages __read_mostly = 1024;
u32 joint_stream_hit_advance __read_mostly;
u32 joint_anon_cap_enable __read_mostly;
u32 joint_cold_ro_swapcache __read_mostly;

static DEFINE_PER_CPU(u64 [COLD_RO_NR_STATS], cold_ro_counts);
static const char * const cold_ro_names[] = {
	[COLD_RO_TO_CACHE] = "ro_to_cache",
	[COLD_WR_DIRECT_O0] = "wr_direct_o0",
	[COLD_STREAM_DIRECT] = "stream_direct",
	[COLD_CACHE_HITS] = "cache_hits",
	[COLD_CLEAN_RECLAIM_PAGES] = "clean_reclaim_pages",
	[COLD_OUT_OF_SCOPE] = "out_of_scope",
	[COLD_STREAM_STAGE2] = "stream_stage2",
	[COLD_STREAM_O0_CACHE] = "stream_o0_to_cache",
	[COLD_CACHE_WAIT] = "cache_wait",
	[COLD_DIRECT_WAIT] = "direct_wait",
};

static_assert(ARRAY_SIZE(cold_ro_names) == COLD_RO_NR_STATS);

void joint_cold_ro_count(enum cold_ro_stat stat, unsigned long n)
{
	this_cpu_add(cold_ro_counts[stat], n);
}

static int cold_ro_mode_get(void *unused, u64 *value)
{
	*value = joint_cold_ro_mode();
	return 0;
}

static int cold_ro_mode_set(void *unused, u64 value)
{
	if (value > 2)
		return -EINVAL;
	guard(mutex)(&joint_enable_lock);
	WRITE_ONCE(joint_cold_ro_swapcache, value);
	if (value)
		static_branch_enable(&joint_cold_ro_key);
	else
		static_branch_disable(&joint_cold_ro_key);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(cold_ro_mode_fops, cold_ro_mode_get, cold_ro_mode_set,
			 "%llu\n");

static int cold_ro_stats_show(struct seq_file *s, void *unused)
{
	int cpu, i;

	for (i = 0; i < COLD_RO_NR_STATS; i++) {
		u64 total = 0;

		for_each_possible_cpu(cpu)
			total += READ_ONCE(per_cpu(cold_ro_counts, cpu)[i]);
		seq_printf(s, "%s %llu\n", cold_ro_names[i], total);
	}
	return 0;
}

static ssize_t cold_ro_stats_write(struct file *file, const char __user *buf,
				   size_t len, loff_t *ppos)
{
	unsigned int value;
	int cpu, i;

	if (kstrtouint_from_user(buf, len, 0, &value) || value)
		return -EINVAL;
	for_each_possible_cpu(cpu)
		for (i = 0; i < COLD_RO_NR_STATS; i++)
			WRITE_ONCE(per_cpu(cold_ro_counts, cpu)[i], 0);
	return len;
}
DEFINE_SHOW_STORE_ATTRIBUTE(cold_ro_stats);

static int anon_cap_get(void *unused, u64 *value)
{
	*value = READ_ONCE(joint_anon_cap_enable);
	return 0;
}

static int anon_cap_set(void *unused, u64 value)
{
	if (value > 2)
		return -EINVAL;
	guard(mutex)(&joint_enable_lock);
	WRITE_ONCE(joint_anon_cap_enable, value);
	if (value)
		static_branch_enable(&joint_anon_cap_key);
	else
		static_branch_disable(&joint_anon_cap_key);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(anon_cap_fops, anon_cap_get, anon_cap_set, "%llu\n");

static int stream_relax_mode_get(void *unused, u64 *value)
{
	*value = READ_ONCE(joint_stream_relax_mode);
	return 0;
}

static int stream_relax_mode_set(void *unused, u64 value)
{
	if (value > 2)
		return -EINVAL;
	WRITE_ONCE(joint_stream_relax_mode, value);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(stream_relax_mode_fops, stream_relax_mode_get,
			 stream_relax_mode_set, "%llu\n");

static int stream_knob_get(void *data, u64 *value)
{
	*value = READ_ONCE(*(u32 *)data);
	return 0;
}

static int stream_knob_set(void *data, u64 value)
{
	u32 *knob = data;

	if ((knob == &joint_task_stream_runs && value > 64) ||
	    (knob == &joint_coalesce_min_run && (value < 1 || value > 255)) ||
	    (knob == &joint_stream_max_gap && (value < 1 || value > 512)) ||
	    (knob == &joint_stream_stage1_order && (value < 2 || value > 9)) ||
	    (knob == &joint_stream_stage2_pages && value > 65536) ||
	    (knob == &joint_stream_hit_advance && value > 1))
		return -EINVAL;
	WRITE_ONCE(*knob, value);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(stream_knob_fops, stream_knob_get, stream_knob_set, "%llu\n");

static int joint_enable_get(void *unused, u64 *value)
{
	*value = READ_ONCE(joint_ctl_enable);
	return 0;
}

static int joint_enable_set(void *unused, u64 value)
{
	if (value > U32_MAX)
		return -ERANGE;
	mutex_lock(&joint_enable_lock);
	if (!!value != joint_enabled())
		smp_store_release(&joint_enabled_since_ns, value ? ktime_get_ns() : 0);
	WRITE_ONCE(joint_ctl_enable, value);
	if (value)
		static_branch_enable(&joint_ctl_key);
	else
		static_branch_disable(&joint_ctl_key);
	mutex_unlock(&joint_enable_lock);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(joint_enable_fops, joint_enable_get, joint_enable_set, "%llu\n");
/* A new enable starts a fresh training interval for all memcgs. */
u64 joint_predict_since_ns __read_mostly;

static int predict_get(void *unused, u64 *value)
{
	*value = !!READ_ONCE(joint_predict_since_ns);
	return 0;
}

static int predict_set(void *unused, u64 value)
{
	if (value > 1)
		return -EINVAL;
	mutex_lock(&joint_enable_lock);
	if (!!value != !!READ_ONCE(joint_predict_since_ns))
		smp_store_release(&joint_predict_since_ns,
				  value ? ktime_get_ns() : 0);
	mutex_unlock(&joint_enable_lock);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(predict_fops, predict_get, predict_set, "%llu\n");
DEFINE_SHOW_ATTRIBUTE(joint_stats);
#endif

void hermit_residency_init(struct dentry *root)
{
	umode_t rw = S_IRUSR | S_IWUSR;

#if defined(CONFIG_MEMCG) && defined(CONFIG_TRANSPARENT_HUGEPAGE)
	joint_sample_init();
	debugfs_create_file("joint_cold_ro_swapcache", rw, root, NULL,
			    &cold_ro_mode_fops);
	debugfs_create_file("joint_cold_ro_stats", rw, root, NULL,
			    &cold_ro_stats_fops);
	debugfs_create_file("joint_anon_cap_enable", rw, root, NULL, &anon_cap_fops);
	debugfs_create_file("joint_subpage_predict", rw, root, NULL,
			    &predict_fops);
	debugfs_create_file("joint_ctl_enable", rw, root, NULL, &joint_enable_fops);
	debugfs_create_file("joint_stream_relax_mode", rw, root, NULL,
			    &stream_relax_mode_fops);
	debugfs_create_file("joint_task_stream_runs", rw, root, &joint_task_stream_runs,
			    &stream_knob_fops);
	debugfs_create_file("joint_coalesce_min_run", rw, root, &joint_coalesce_min_run,
			    &stream_knob_fops);
	debugfs_create_file("joint_stream_max_gap", rw, root, &joint_stream_max_gap,
			    &stream_knob_fops);
	debugfs_create_file("joint_stream_stage1_order", rw, root, &joint_stream_stage1_order,
			    &stream_knob_fops);
	debugfs_create_file("joint_stream_stage2_pages", rw, root, &joint_stream_stage2_pages,
			    &stream_knob_fops);
	debugfs_create_file("joint_stream_hit_advance", rw, root, &joint_stream_hit_advance,
			    &stream_knob_fops);
	debugfs_create_file("joint_ctl_stats", 0400, root, NULL, &joint_stats_fops);
#endif
	debugfs_create_ulong("reserve_gate_pages", rw, root, &reserve_gate_pages);
	debugfs_create_file("reserve_gate_stats", rw, root, NULL, &residency_fops);
	debugfs_create_u32("residency_probe_shift", rw, root, &probe_shift);
	debugfs_create_u32("residency_probe_mode", rw, root, &residency_probe_mode);
	debugfs_create_file("residency_probe_stats", rw, root, &probe_shift, &residency_fops);
}

/* Called after the last possible installation failure, with folio and PTL locked. */
bool hermit_probe_install(struct folio *folio, struct mm_struct *mm,
			  unsigned long addr, pte_t *ptep, pte_t pte, unsigned int idx,
			  unsigned int nr, bool write_fault)
{
	unsigned int mode = READ_ONCE(residency_probe_mode), shift = READ_ONCE(probe_shift);
	unsigned int order = folio_order(folio);

	if (!mode || mode > 3 || order < 2 || order > 9 || nr != BIT(order) ||
	    !folio_test_anon(folio))
		return false;
	if (write_fault) {
		hermit_residency_count(order, WRITE_FAULT_SKIPPED);
		return false;
	}
	if ((shift && (get_random_u32() & (BIT_ULL(min(shift, 32U)) - 1))) ||
	    test_and_set_bit(PG_hermit_residency, &folio_page(folio, 1)->flags.f))
		return false;
	hermit_residency_count(order, SAMPLED);
	if (mode == 1)
		return false;
	if (idx)
		set_ptes(mm, addr, ptep, pte_mkold(pte), idx);
	set_ptes(mm, addr + idx * PAGE_SIZE, ptep + idx,
		 pte_mkyoung(pte_advance_pfn(pte, idx)), 1);
	if (++idx < nr)
		set_ptes(mm, addr + idx * PAGE_SIZE, ptep + idx,
			 pte_mkold(pte_advance_pfn(pte, idx)), nr - idx);
	return true;
}

/* A full, unaliased PTE mapping in one locked PTE table is required for
 * whole-folio dirty classifications. Discard an incomplete observation.
 */
void hermit_probe_harvest(struct folio *folio, struct vm_area_struct *vma,
			  unsigned long address, pte_t *ptep)
{
	unsigned int nr = folio_nr_pages(folio), k = folio_order(folio);
	unsigned int i, young = 0, dirty = 0, runs = 0;
	unsigned long start = ALIGN_DOWN(address, nr * PAGE_SIZE);
	unsigned long pfn = folio_pfn(folio);
	bool prev = false;

	if (!test_and_clear_bit(PG_hermit_residency, &folio_page(folio, 1)->flags.f))
		return;
	if (start < vma->vm_start || start + nr * PAGE_SIZE > pmd_addr_end(start, vma->vm_end) ||
	    folio_mapcount(folio) != nr)
		goto lost;
	ptep -= (address - start) >> PAGE_SHIFT;
	for (i = 0; i < nr; i++) {
		pte_t pte = ptep_get(ptep + i);
		bool d;

		if (!pte_present(pte) || pte_special(pte) || pte_pfn(pte) != pfn + i)
			goto lost;
		young += !!pte_young(pte);
		d = pte_dirty(pte);
		dirty += d;
		runs += d && !prev;
		prev = d;
	}
	hermit_residency_count(k, HARVESTED);
	atomic64_add(nr, &counts[k][TOTAL_SUBPAGES]);
	atomic64_add(young, &counts[k][YOUNG_SUBPAGES]);
	hermit_residency_count(k, young * 8 < nr ? UTIL_0 : young * 4 < nr ? UTIL_1 :
			       young * 2 < nr ? UTIL_2 : young * 4 < nr * 3 ? UTIL_3 : UTIL_4);
	if (!dirty) {
		hermit_residency_count(k, ALL_CLEAN);
		atomic64_add(nr * PAGE_SIZE, &counts[k][CLEAN_BYTES]);
	} else if (dirty == nr) {
		hermit_residency_count(k, FULL_DIRTY);
	} else {
		hermit_residency_count(k, PARTIAL_DIRTY);
		atomic64_add((nr - dirty) * PAGE_SIZE, &counts[k][PARTIAL_CLEAN_BYTES]);
		atomic64_add(runs, &counts[k][DIRTY_RUNS]);
	}
	return;
lost:
	hermit_residency_count(k, LOST_MAPPING);
}
#endif /* CONFIG_HERMIT */
