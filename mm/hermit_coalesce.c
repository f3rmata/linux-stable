// SPDX-License-Identifier: GPL-2.0
/* Partial-resident swap-in into an exclusively owned, PTE-mapped folio. */
#include <linux/debugfs.h>
#include "hermit_mthp.h"
#include <linux/hermit_backend.h>
#include <linux/highmem.h>
#include <linux/huge_mm.h>
#include <linux/hugetlb.h>
#include <linux/ksm.h>
#include <linux/memcontrol.h>
#include <linux/mm_inline.h>
#include <linux/mmu_notifier.h>
#include <linux/pagemap.h>
#include <linux/rmap.h>
#include <linux/sort.h>
#include <linux/swap_cgroup.h>
#include <linux/swapops.h>
#include <linux/userfaultfd_k.h>
#include <linux/zswap.h>
#include <asm/tlbflush.h>
#include "internal.h"
#include "swap.h"
#include "joint_ctl.h"
#include "hermit_residency.h"
#include "hermit_coalesce.h"
#include "hermit_targeted.h"

#if defined(CONFIG_HERMIT) && defined(CONFIG_THP_SWAP) && defined(CONFIG_MEMCG)
#define CREATE_TRACE_POINTS
#include <trace/events/hermit_mthp.h>

static u32 coalesce_mode __read_mostly = 1, coalesce_max_order __read_mostly = 4;
static u32 stride_min_run __read_mostly = 12, stride_max_gap __read_mostly = 16;

enum co_event {
	ATTEMPT, OK2, OK4, OK6, OK9, PRESENT_PAGES, SWAP_PAGES, GATE, SHAPE, SLOT,
	OWNER, DUP, RESERVE, ALLOC, CHARGE, IO, RACE, BUSY, PIN, NATIVE, NR_EVENTS
};
static const char *const event_names[] = {
	"attempts", "success_order2", "success_order4", "success_order6", "success_order9",
	"present_pages", "swap_pages", "gate", "shape", "swap_slot", "owner",
	"duplicate", "reserve", "allocation", "charge", "io", "pte_race",
	"folio_busy", "external_reference", "native_extent"
};
static DEFINE_PER_CPU(unsigned long[NR_EVENTS], co_stats);

static int stats_show(struct seq_file *m, void *v)
{
	int i, cpu;

	for (i = 0; i < NR_EVENTS; i++) {
		unsigned long sum = 0;

		for_each_possible_cpu(cpu)
			sum += READ_ONCE(per_cpu(co_stats, cpu)[i]);
		seq_printf(m, "%s %lu\n", event_names[i], sum);
	}
	return 0;
}

static int stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, stats_show, NULL);
}

static ssize_t stats_reset(struct file *file, const char __user *buf,
			   size_t len, loff_t *pos)
{
	unsigned int val;
	int cpu, i;

	if (kstrtouint_from_user(buf, len, 0, &val) || val)
		return -EINVAL;
	for_each_possible_cpu(cpu)
		for (i = 0; i < NR_EVENTS; i++)
			xchg(&per_cpu(co_stats, cpu)[i], 0);
	return len;
}

static const struct file_operations stats_fops = {
	.open = stats_open, .read = seq_read, .write = stats_reset,
	.llseek = seq_lseek, .release = single_release,
};

static int knob_set(void *data, u64 value)
{
	u32 *knob = data;

	if ((knob == &coalesce_mode && value > 1) ||
	    (knob == &coalesce_max_order && value != 2 && value != 4 && value != 6 && value != 9) ||
	    (knob == &stride_min_run && (value < 2 || value > HPAGE_PMD_NR)) ||
	    (knob == &stride_max_gap && (!value || value > HPAGE_PMD_NR)))
		return -EINVAL;
	WRITE_ONCE(*knob, value);
	return 0;
}

static int knob_get(void *data, u64 *value)
{
	*value = READ_ONCE(*(u32 *)data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(knob_fops, knob_get, knob_set, "%llu\n");

void hermit_coalesce_init(struct dentry *root)
{
	targeted_init(root);
	debugfs_create_file("coalesce_mode", 0600, root, &coalesce_mode, &knob_fops);
	debugfs_create_file("coalesce_max_order", 0600, root, &coalesce_max_order, &knob_fops);
	debugfs_create_file("coalesce_stride_min_run", 0600, root, &stride_min_run, &knob_fops);
	debugfs_create_file("coalesce_stride_max_gap", 0600, root, &stride_max_gap, &knob_fops);
	debugfs_create_file("coalesce_stats", 0600, root, NULL, &stats_fops);
}

/* CPU-local stream state is advisory. Migration or a different task starts
 * cold. Bound the forward stride to skip a few resident pages during a scan.
 */
struct fault_stream {
	u64 mm_id, birth;
	unsigned long last;
	unsigned int run;
};
static DEFINE_PER_CPU(struct fault_stream, streams);

static bool sequential(struct vm_fault *vmf)
{
	struct fault_stream *s = get_cpu_ptr(&streams);
	u64 mm_id = vmf->vma->vm_mm->context.ctx_id;
	unsigned long addr = vmf->address;
	unsigned long prev = s->last & HPAGE_PMD_MASK;
	unsigned int min_run = READ_ONCE(stride_min_run);
	bool match = s->mm_id == mm_id && s->birth == current->start_boottime &&
		addr > s->last && addr - s->last <= READ_ONCE(stride_max_gap) * PAGE_SIZE;
	bool crossed = prev != (addr & HPAGE_PMD_MASK);

	s->run = match ? min(s->run + 1, min_run) : 1;
	s->birth = current->start_boottime;
	s->mm_id = mm_id;
	s->last = addr;
	match = s->run == min_run;
	put_cpu_ptr(s);
	if (match && crossed)
		targeted_offer(vmf->vma->vm_mm, prev);
	return match;
}

struct member {
	pte_t pte;
	struct folio *locked;
	bool lock_owner;
};

struct slot {
	swp_entry_t entry;
	unsigned long remote;
	unsigned int index;
};

struct window {
	struct vm_fault *vmf;
	struct swap_info_struct *si;
	struct folio *new;
	struct slot *slots;
	unsigned long start;
	unsigned int nr, swapped, reserved;
	bool resident_only;
	unsigned short id;
	struct member members[];
};

static int slot_cmp(const void *a, const void *b)
{
	const struct slot *x = a, *y = b;

	return cmp_int(x->entry.val, y->entry.val);
}

static int remote_cmp(const void *a, const void *b)
{
	const struct slot *x = a, *y = b;

	return cmp_int(x->remote, y->remote);
}

static enum co_event slot_check(struct window *w, pte_t pte, bool reserved)
{
	swp_entry_t e;
	unsigned long off;

	if (!is_swap_pte(pte) || !pte_swp_exclusive(pte) || pte_swp_uffd_wp(pte))
		return SHAPE;
	e = pte_to_swp_entry(pte);
	if (non_swap_entry(e) || swp_type(e) != w->si->type)
		return SLOT;
	off = swp_offset(e);
	if (READ_ONCE(w->si->swap_map[off]) != (1 | (reserved ? SWAP_HAS_CACHE : 0)) ||
	    test_bit(off, w->si->zeromap) || !hermit_backend_readable_extent(e, 0))
		return SLOT;
	return lookup_swap_cgroup_id(e) == w->id ? 0 : OWNER;
}

static struct folio *resident(struct window *w, unsigned int i, pte_t pte)
{
	struct vm_area_struct *vma = w->vmf->vma;
	struct folio *old;
	struct page *page;

	if (pte_protnone(pte) || pte_special(pte) || pte_uffd_wp(pte))
		return NULL;
	page = vm_normal_page(vma, w->start + i * PAGE_SIZE, pte);
	if (!page || is_zero_pfn(page_to_pfn(page)) || is_zone_device_page(page))
		return NULL;
	old = page_folio(page);
	if ((folio_test_large(old) && (!w->resident_only ||
	    folio_nr_pages(old) >= w->nr ||
	    folio_page_idx(old, page) != i % folio_nr_pages(old))) ||
	    !folio_test_anon(old) || folio_test_ksm(old) ||
	    folio_test_swapcache(old) || folio_test_writeback(old) ||
	    !folio_test_swapbacked(old) || PageHWPoison(page) ||
	    folio_mapcount(old) != folio_nr_pages(old) || !PageAnonExclusive(page) ||
	    mem_cgroup_id(folio_memcg(old)) != w->id)
		return NULL;
	return old;
}

static enum co_event snapshot_check(struct window *w, unsigned int i, pte_t p)
{
	if (pte_present(p))
		return resident(w, i, p) ? 0 : SHAPE;
	return slot_check(w, p, false);
}

static enum co_event snapshot(struct window *w, unsigned int *viable_order)
{
	struct vm_fault *vmf = w->vmf;
	spinlock_t *ptl;
	pte_t *pt = pte_offset_map_lock(vmf->vma->vm_mm, vmf->pmd, w->start, &ptl);
	unsigned int i, demand = (vmf->address - w->start) >> PAGE_SHIFT;
	unsigned int base4 = ALIGN_DOWN(demand, 4);
	enum co_event err = RACE;

	*viable_order = PMD_ORDER;
	if (!pt)
		return err;
	if (!pte_same(ptep_get(pt + demand), vmf->orig_pte))
		goto unlock;
	/* Every candidate contains the aligned order-2 demand block. */
	for (i = base4; i < base4 + 4; i++) {
		err = snapshot_check(w, i, ptep_get(pt + i));
		if (err) {
			*viable_order = 0;
			goto unlock;
		}
	}
	for (i = 0; i < w->nr; i++) {
		pte_t p = ptep_get(pt + i);

		err = snapshot_check(w, i, p);
		if (err) {
			/* Larger aligned windows would include the same bad PTE. */
			*viable_order = (i == demand) ? 0 : __fls(demand ^ i);
			goto unlock;
		}
		w->members[i].pte = p;
		if (pte_present(p))
			continue;
		w->slots[w->swapped++] = (struct slot) {
			.entry = pte_to_swp_entry(p), .index = i,
		};
	}
	/* Sub-PMD native swap-in also accepts contiguous order-0 slots.
	 * PMD_ORDER requires the original extent tag in alloc_swap_folio().
	 */
	if (w->swapped == w->nr && w->nr < HPAGE_PMD_NR &&
	    IS_ALIGNED(swp_offset(w->slots[0].entry), w->nr) &&
	    swap_pte_batch(pt, w->nr, w->members[0].pte) == w->nr &&
	    hermit_backend_readable_extent(w->slots[0].entry, ilog2(w->nr))) {
		err = NATIVE;
		goto unlock;
	}
	err = 0;
unlock:
	pte_unmap_unlock(pt, ptl);
	return err;
}

/* At most one live backend context per fault, including under memory
 * pressure. A failing submission drains partial posts inside the backend.
 */
static enum co_event gather(struct window *w)
{
	unsigned int i, j;
	int ret;

	sort(w->slots, w->swapped, sizeof(*w->slots), slot_cmp, NULL);
	for (i = 0; i < w->swapped; i++) {
		struct slot *s = &w->slots[i];

		if (i && w->slots[i - 1].entry.val == s->entry.val)
			return DUP;
		if (swapcache_prepare(s->entry, 1))
			return RESERVE;
		w->reserved++;
		if (hermit_backend_offset(s->entry, &s->remote))
			return SLOT;
	}
	/* All slots are reserved before changing their order. */
	sort(w->slots, w->swapped, sizeof(*w->slots), remote_cmp, NULL);
	for (i = 0; i < w->swapped; i += HERMIT_BATCH_MAX) {
		struct hermit_batch b = {
			.nr = min_t(unsigned int, HERMIT_BATCH_MAX, w->swapped - i),
			.cpu = raw_smp_processor_id(),
		};

		for (j = 0; j < b.nr; j++) {
			const struct slot *s = &w->slots[i + j];

			b.entries[j] = s->entry;
			b.folios[j] = w->new;
			b.subpages[j] = s->index;
			b.addresses[j] = w->start + s->index * PAGE_SIZE;
		}
		if (hermit_backend_submit_batch(&b))
			return IO;
		do {
			ret = hermit_backend_poll_batch(&b, true);
		} while (ret == -EAGAIN);
		if (ret)
			return IO;
		for (j = 0; j < b.nr; j++)
			if (b.status[j])
				return IO;
	}
	return 0;
}

static enum co_event revalidate(struct window *w, pte_t *pt)
{
	unsigned int i;
	for (i = 0; i < w->nr; i++) {
		struct member *m = &w->members[i];
		pte_t p = ptep_get(pt + i);
		struct folio *old;
		enum co_event err;

		if (!pte_present(m->pte)) {
			if (!pte_same(m->pte, p))
				return RACE;
			err = slot_check(w, p, true);
			if (err)
				return err;
			continue;
		}
		if (!pte_present(p) || pte_pfn(p) != pte_pfn(m->pte))
			return RACE;
		old = resident(w, i, p);
		if (!old)
			return BUSY;
		if (!i || old != w->members[i - 1].locked) {
			if (!folio_trylock(old))
				return BUSY;
			m->lock_owner = true;
		}
		m->locked = old;
		if (resident(w, i, p) != old)
			return BUSY;
		if (folio_expected_ref_count(old) != folio_ref_count(old))
			return PIN;
	}
	return 0;
}

static enum co_event install(struct window *w, void *shadow)
{
	struct vm_fault *vmf = w->vmf;
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct mmu_notifier_range range;
	struct folio *new = w->new;
	unsigned long end = w->start + w->nr * PAGE_SIZE;
	spinlock_t *ptl;
	pte_t *pt;
	unsigned int i;
	bool dirty = false;
	bool write_fault = vmf->flags & FAULT_FLAG_WRITE;
	enum co_event err = RACE;

	mmu_notifier_range_init(&range, MMU_NOTIFY_CLEAR, 0, mm, w->start, end);
	mmu_notifier_invalidate_range_start(&range);
	pt = pte_offset_map_lock(mm, vmf->pmd, w->start, &ptl);
	if (!pt)
		goto notify;
	err = revalidate(w, pt);
	if (err)
		goto unlock;
	if (w->nr != w->swapped) {
		for (i = 0; i < w->nr; i++)
			if (w->members[i].locked)
				w->members[i].pte = ptep_get_and_clear(mm,
					w->start + i * PAGE_SIZE, pt + i);
		flush_tlb_range(vma, w->start, end);
		/* GUP-fast can grab a reference without PTL. Its PTE recheck
		 * pairs with clear -> barrier -> refcount check. Keep every
		 * rmap and mapping reference intact until this test passes.
		 */
		smp_mb();
		for (i = 0; i < w->nr; i++) {
			struct folio *old = w->members[i].locked;

			if (old && folio_ref_count(old) != folio_expected_ref_count(old)) {
				unsigned int j;

				for (j = 0; j < w->nr; j++)
					if (w->members[j].locked)
						set_pte_at(mm, w->start + j * PAGE_SIZE,
							   pt + j, w->members[j].pte);
				err = PIN;
				goto unlock;
			}
		}
	}
	for (i = 0; i < w->nr; i++) {
		struct member *m = &w->members[i];
		if (!m->locked)
			continue;
		if (copy_mc_user_highpage(folio_page(new, i), pte_page(m->pte),
					  w->start + i * PAGE_SIZE, vma) > 0) {
			for (unsigned int j = 0; j < w->nr; j++)
				if (w->members[j].locked)
					set_pte_at(mm, w->start + j * PAGE_SIZE, pt + j,
						   w->members[j].pte);
			err = IO;
			goto unlock;
		}
	}
	for (i = 0; i < w->nr; i++) {
		struct member *m = &w->members[i];

		if (!m->locked)
			continue;
		dirty |= pte_dirty(m->pte) || folio_test_dirty(m->locked);
		folio_remove_rmap_pte(m->locked, pte_page(m->pte), vma);
	}
	folio_mark_uptodate(new);
	if (dirty || write_fault)
		folio_set_dirty(new);
	/* Keep the allocation reference across PTL release and slot cleanup. */
	folio_ref_add(new, w->nr);
	folio_add_new_anon_rmap_ptes(new, vma, w->start, RMAP_EXCLUSIVE);
	if (shadow)
		workingset_refault(new, shadow);
	folio_add_lru_vma(new, vma);
	add_mm_counter(mm, MM_ANONPAGES, w->swapped);
	add_mm_counter(mm, MM_SWAPENTS, -(long)w->swapped);
	for (i = 0; i < w->nr; i++) {
		struct member *m = &w->members[i];
		struct page *page = folio_page(new, i);
		unsigned long addr = w->start + i * PAGE_SIZE;
		pte_t p;

		if (m->locked) {
			p = mk_pte(page, pte_pgprot(m->pte));
		} else {
			p = mk_pte(page, vma->vm_page_prot);
			if (pte_swp_soft_dirty(m->pte))
				p = pte_mksoft_dirty(p);
			if ((vma->vm_flags & VM_WRITE) && !pte_needs_soft_dirty_wp(vma, p))
				p = pte_mkwrite(p, vma);
			if (addr == vmf->address && write_fault)
				p = pte_mkdirty(pte_mkwrite(p, vma));
			if (addr != vmf->address)
				p = pte_mkold(p);
			if (addr != vmf->address && hermit_mthp_tracking() &&
			    hermit_mthp_feedback_enabled())
				hermit_mthp_prefetched(mm, addr, page_to_pfn(page));
		}
		set_pte_at(mm, addr, pt + i, p);
	}
	update_mmu_cache_range(vmf, vma, w->start, pt, w->nr);
unlock:
	for (i = 0; i < w->nr; i++) {
		if (!w->members[i].locked)
			continue;
		/* On abort PTL is our only lifetime protection. On success
		 * we still own the old PTE's reference outside the lock.
		 */
		if (err && w->members[i].lock_owner)
			folio_unlock(w->members[i].locked);
	}
	pte_unmap_unlock(pt, ptl);
notify:
	mmu_notifier_invalidate_range_end(&range);
	return err;
}

static void release_old(struct window *w)
{
	for (unsigned int i = 0; i < w->nr; i++) {
		struct member *m = &w->members[i];

		if (!m->locked)
			continue;
		if (m->lock_owner)
			folio_unlock(m->locked);
		folio_put(m->locked);
	}
}

/* Called under mmap_read_lock. Snapshot and consume the young bits under
 * PTL. The second walk in install() revalidates PFNs, ownership and pins.
 */
enum hermit_collapse_result
hermit_mthp_collapse(struct vm_area_struct *vma, unsigned long addr,
		     unsigned int order, bool recheck, unsigned long since_jiffies)
{
	struct mm_struct *mm = vma->vm_mm;
	unsigned int n = BIT(order), i;
	struct vm_fault vmf = { .vma = vma, .address = addr };
	struct window *w;
	struct mem_cgroup *cg;
	unsigned long young = 0;
	spinlock_t *ptl;
	pte_t *pt;
	enum hermit_collapse_result collapse = HERMIT_COLLAPSE_NONE;
	enum hermit_recheck_miss miss = HERMIT_MISS_OTHER;
	bool checked_density = false;
	enum hermit_density density;
	const char *result = "vma";
	gfp_t gfp = GFP_TRANSHUGE_LIGHT | __GFP_NOWARN;

	if (!vma_is_anonymous(vma) || !vma->anon_vma ||
	    vma->vm_flags & (VM_SHARED | VM_LOCKED_MASK | VM_SPECIAL | VM_MERGEABLE |
			     VM_DROPPABLE | VM_HUGETLB) || userfaultfd_armed(vma) ||
	    mem_cgroup_disabled() || mm_has_notifiers(mm))
		goto report;
	vmf.pmd = mm_find_pmd(mm, addr);
	if (!vmf.pmd || pmd_trans_huge(pmdp_get_lockless(vmf.pmd))) {
		result = vmf.pmd ? "huge_pmd" : "no_pmd";
		goto report;
	}
	w = kzalloc(struct_size(w, members, n), GFP_NOWAIT);
	if (!w) {
		result = "metadata_alloc";
		goto report;
	}
	w->vmf = &vmf;
	w->start = addr;
	w->nr = n;
	w->resident_only = true;
	cg = get_mem_cgroup_from_mm(mm);
	w->id = mem_cgroup_id(cg);
	pt = pte_offset_map_lock(mm, vmf.pmd, addr, &ptl);
	if (!pt) {
		result = "no_ptl";
		goto out;
	}
	for (i = 0; i < n; i++) {
		pte_t p = ptep_get(pt + i);

		if (!pte_present(p)) {
			miss = HERMIT_MISS_PTE;
			result = "pte_missing";
			break;
		}
		if (!resident(w, i, p)) {
			if (recheck || trace_hermit_mthp_scan_enabled()) {
				struct page *page = pte_special(p) ? NULL :
					vm_normal_page(vma, addr + i * PAGE_SIZE, p);
				unsigned int j;

				result = "present_other";
				if (page && folio_nr_pages(page_folio(page)) >= n) {
					miss = HERMIT_MISS_LARGE;
					result = "present_large";
				}
				for (j = i + 1; j < n; j++) {
					if (!pte_present(ptep_get(pt + j))) {
						miss = HERMIT_MISS_PTE;
						result = "pte_missing";
						break;
					}
				}
			}
			break;
		}
		w->members[i].pte = p;
	}
	if (i == n) {
		struct folio *last = NULL;

		for (i = 0; i < n; i++) {
			struct folio *folio = page_folio(pte_page(w->members[i].pte));
			unsigned long va = addr + i * PAGE_SIZE;

			if (folio != last) {
				joint_before_clear(folio, vma, va, pt + i);
				last = folio;
			}
			if (ptep_test_and_clear_young(vma, va, pt + i)) {
				hermit_mthp_young(mm, va, pte_pfn(w->members[i].pte));
				young |= BIT(i);
			}
		}
	}
	pte_unmap_unlock(pt, ptl);
	if (i != n)
		goto out;
	checked_density = true;
	density = hermit_mthp_dense(mm, addr, order, young, recheck, since_jiffies);
	if (density != HERMIT_CONFIRMED) {
		if (density == HERMIT_FIRST_DENSE)
			collapse = HERMIT_COLLAPSE_FIRST_DENSE;
		result = density == HERMIT_SPARSE ? "sparse" :
			 density == HERMIT_COOLDOWN ? "cooldown" : "first_dense";
		goto out;
	}
	result = "folio_alloc";
	w->new = vma_alloc_folio(gfp, order, vma, addr);
	if (!w->new)
		goto out;
	__folio_set_locked(w->new);
	__folio_set_swapbacked(w->new);
	if (mem_cgroup_charge(w->new, mm, gfp) || folio_memcg(w->new) != cg) {
		result = "charge";
	} else if (install(w, NULL)) {
		result = "install";
	} else {
		result = "merged";
		release_old(w);
		hermit_mthp_merged(mm, addr, order, young != 0);
		collapse = HERMIT_COLLAPSE_MERGED;
	}
	folio_unlock(w->new);
	folio_put(w->new);
out:
	/* A successful install already invalidated every old translation. */
	if (young && collapse != HERMIT_COLLAPSE_MERGED)
		flush_tlb_range(vma, addr, addr + n * PAGE_SIZE);
	mem_cgroup_put(cg);
	kfree(w);
report:
	if (recheck && !checked_density)
		hermit_mthp_recheck_miss(mm, addr, order, miss);
	if (trace_hermit_mthp_scan_enabled()) {
		char buf[HERMIT_MTHP_SCAN_RESULT_LEN];

		if (recheck) {
			snprintf(buf, sizeof(buf), "recheck_%s", result);
			result = buf;
		}
		trace_hermit_mthp_scan(mm, addr, order, result);
	}
	return collapse;
}

static int try_order(struct vm_fault *vmf, struct swap_info_struct *si,
		     unsigned int order, wait_queue_head_t *wait,
		     bool allow_charge_reclaim, unsigned int *viable_order)
{
	static const enum co_event success[] = {
		[2] = OK2, [4] = OK4, [6] = OK6, [9] = OK9,
	};
	unsigned int nr = 1U << order, i;
	swp_entry_t demand = pte_to_swp_entry(vmf->orig_pte);
	struct vm_area_struct *vma = vmf->vma;
	unsigned long start = ALIGN_DOWN(vmf->address, nr * PAGE_SIZE);
	gfp_t alloc_gfp = (vma_thp_gfp_mask(vma) & ~__GFP_DIRECT_RECLAIM) |
			  __GFP_NORETRY | __GFP_NOWARN;
	gfp_t charge_gfp = allow_charge_reclaim ?
		(GFP_HIGHUSER_MOVABLE | __GFP_NORETRY | __GFP_NOWARN) : alloc_gfp;
	gfp_t meta_gfp = allow_charge_reclaim ?
		(GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN) : (GFP_NOWAIT | __GFP_NOWARN);
	struct window *w;
	enum co_event err = ALLOC;

	this_cpu_inc(co_stats[ATTEMPT]);
	w = kvzalloc(struct_size(w, members, nr) + nr * sizeof(struct slot), meta_gfp);
	if (!w)
		goto count;
	w->slots = (void *)&w->members[nr];
	w->vmf = vmf;
	w->si = si;
	w->start = start;
	w->nr = nr;
	w->id = lookup_swap_cgroup_id(demand);
	err = snapshot(w, viable_order);
	if (err)
		goto free_window;
	w->new = vma_alloc_folio(alloc_gfp, order, vma, start);
	if (!w->new) {
		err = ALLOC;
		goto free_window;
	}
	if (mem_cgroup_swapin_charge_folio(w->new, vma->vm_mm, charge_gfp, demand)) {
		err = CHARGE;
		goto out_unlocked;
	}
	__folio_set_locked(w->new);
	__folio_set_swapbacked(w->new);
	if (!w->id || mem_cgroup_id(folio_memcg(w->new)) != w->id) {
		err = OWNER;
		goto out;
	}
	err = gather(w);
	if (!err)
		err = install(w, swap_cache_get_shadow(demand));
	for (i = 0; i < w->reserved; i++) {
		swp_entry_t e = w->slots[i].entry;
		if (!err)
			swap_free(e);
		swapcache_clear(si, e, 1);
	}
	if (w->reserved)
		wake_up(wait);
	if (!err) {
		release_old(w);
		this_cpu_add(co_stats[PRESENT_PAGES], nr - w->swapped);
		this_cpu_add(co_stats[SWAP_PAGES], w->swapped);
		this_cpu_inc(co_stats[success[order]]);
	}
out:
	folio_unlock(w->new);
out_unlocked:
	folio_put(w->new);
free_window:
	kvfree(w);
count:
	if (err)
		this_cpu_inc(co_stats[err]);
	if (err == NATIVE)
		return -EALREADY;
	return err ? 0 : nr;
}

int hermit_coalesce(struct vm_fault *vmf, struct swap_info_struct *si,
		    wait_queue_head_t *wait, bool stream_admitted, unsigned int stream_max_order)
{
	struct vm_area_struct *vma = vmf->vma;
	unsigned int mode = READ_ONCE(coalesce_mode);
	unsigned int top = READ_ONCE(coalesce_max_order), eff_top, order;
	unsigned long orders = BIT(2) | BIT(4) | BIT(6) | BIT(9), reserve;
	swp_entry_t e = pte_to_swp_entry(vmf->orig_pte);

	if ((!mode && !targeted_enabled()) ||
	    (vmf->flags & FAULT_FLAG_UNSHARE) ||
	    ((vmf->flags & FAULT_FLAG_WRITE) &&
	     (!stream_admitted || !(vma->vm_flags & VM_WRITE) ||
	      pte_swp_uffd_wp(vmf->orig_pte) || vma_soft_dirty_enabled(vma))) ||
	    !vma_is_anonymous(vma) || (vma->vm_flags & (VM_SHARED | VM_LOCKED_MASK |
	    VM_SPECIAL | VM_MERGEABLE | VM_DROPPABLE | VM_HUGETLB)) ||
	    userfaultfd_armed(vma) || !zswap_never_enabled() ||
	    mem_cgroup_disabled() || !cgroup_subsys_on_dfl(memory_cgrp_subsys) ||
	    !pte_swp_exclusive(vmf->orig_pte))
		return 0;
	/* A sequential boundary can still queue a PMD with Route A off. */
	if ((!stream_admitted && !sequential(vmf)) || !mode)
		return 0;
	/* Preserve the native extent fast path and its B1 retention. */
	if (hermit_backend_entry_order(e) > 0)
		return 0;
	eff_top = stream_admitted ? min(top, stream_max_order) : top;
	orders &= (BIT(eff_top + 1) - 1) & hermit_backend_effective_order_mask();
	orders = thp_vma_allowable_orders(vma, vma->vm_flags, TVA_PAGEFAULT, orders);
	orders = thp_vma_suitable_orders(vma, vmf->address, orders);
	reserve = READ_ONCE(reserve_gate_pages);
	if (joint_enabled()) {
		if (!stream_admitted) {
			struct mem_cgroup *cg;

			rcu_read_lock();
			cg = mem_cgroup_from_id(lookup_swap_cgroup_id(e));
			if (cg)
				orders &= BIT(READ_ONCE(cg->hermit_order_cap) + 1) - 1;
			rcu_read_unlock();
		}
		reserve = reserve ?: 512;
	}
	if (!orders)
		this_cpu_inc(co_stats[GATE]);
	while (orders) {
		unsigned int viable_order = PMD_ORDER;
		int nr;

		order = __fls(orders);
		orders &= ~BIT(order);
		if (hermit_reserve_reject(vma->vm_mm, e, order, reserve)) {
			this_cpu_inc(co_stats[GATE]);
			continue;
		}
		nr = try_order(vmf, si, order, wait, stream_admitted, &viable_order);
		if (nr)
			return max(nr, 0);
		if (viable_order < order)
			orders &= viable_order >= 2 ? (BIT(viable_order + 1) - 1) : 0;
	}
	return 0;
}
#endif
