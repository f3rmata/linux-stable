// SPDX-License-Identifier: GPL-2.0
/* Admission of sequential private demand faults to the Hermit direct path. */
#include <linux/debugfs.h>
#include <linux/hermit.h>
#include <linux/hermit_backend.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/userfaultfd_k.h>
#include "hermit_stream.h"

#if defined(CONFIG_MEMCG) && defined(CONFIG_THP_SWAP)
DEFINE_STATIC_KEY_FALSE(hermit_stream_key);
static DEFINE_MUTEX(stream_mutex);
/* The low two bits select the policy. A change invalidates old runs. */
static u64 stream_generation;

static unsigned int stream_mode(u64 generation)
{
	return generation & 3;
}

static int stream_get(void *unused, u64 *val)
{
	*val = stream_mode(READ_ONCE(stream_generation));
	return 0;
}

static int stream_set(void *unused, u64 val)
{
	int err = 0;

	if (val > 2)
		return -EINVAL;
	mutex_lock(&stream_mutex);
	if (val && (!hermit_backend_ready() || !hmt_ctl_flag(HMT_BPS_SCACHE)))
		err = -ENODEV;
	else if (val != stream_mode(stream_generation)) {
		WRITE_ONCE(stream_generation, ((stream_generation & ~3ULL) + 4) | val);
		if (val && !stream_enabled())
			static_branch_enable(&hermit_stream_key);
		else if (!val)
			static_branch_disable(&hermit_stream_key);
	}
	mutex_unlock(&stream_mutex);
	return err;
}
DEFINE_DEBUGFS_ATTRIBUTE(stream_fops, stream_get, stream_set, "%llu\n");

void hermit_stream_init(struct dentry *root)
{
	debugfs_create_file("stream_swapin", 0600, root, NULL, &stream_fops);
}

bool stream_scope(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;

	return current->mm == vma->vm_mm && !(vmf->flags & FAULT_FLAG_REMOTE) &&
	       vma_is_anonymous(vma) && !userfaultfd_armed(vma) &&
	       !(vma->vm_flags & (VM_SHARED | VM_LOCKED_MASK | VM_SPECIAL |
				   VM_HUGETLB | VM_MERGEABLE | VM_DROPPABLE)) &&
	       !mem_cgroup_disabled() && cgroup_subsys_on_dfl(memory_cgrp_subsys);
}

bool stream_first_touch(struct vm_fault *vmf)
{
	struct mem_cgroup *cg;
	bool allowed = true;

	if (!stream_scope(vmf) || !hmt_ctl_flag(HMT_BPS_SCACHE) ||
	    !hermit_backend_ready() || !READ_ONCE(total_swap_pages))
		return false;
	rcu_read_lock();
	for (cg = mem_cgroup_from_task(current); cg; cg = parent_mem_cgroup(cg)) {
		if (!READ_ONCE(cg->swap.max)) {
			allowed = false;
			break;
		}
	}
	rcu_read_unlock();
	return allowed;
}

static bool stream_exclusive(struct vm_fault *vmf)
{
	return pte_swp_exclusive(vmf->orig_pte) &&
	       __swap_count(pte_to_swp_entry(vmf->orig_pte)) == 1;
}

bool stream_route(struct vm_fault *vmf, struct stream_decision *d, bool remote)
{
	typeof(current->hermit_stream) *s = &current->hermit_stream;
	struct vm_area_struct *vma = vmf->vma;
	unsigned long page = vmf->address >> PAGE_SHIFT;
	enum stream_event reason;
	bool write = vmf->flags & FAULT_FLAG_WRITE;
	bool tiered;

	d->generation = READ_ONCE(stream_generation);
	tiered = stream_mode(d->generation) == 2;
	if (!remote || !stream_scope(vmf)) {
		if (tiered)
			s->run = 0;
		return !tiered;
	}
	d->tracked = true;
	stream_count(STREAM_MISS, 1);
	/* In mode 2 write is an attribute, independent of the routing reason. */
	if (tiered && write)
		stream_count(STREAM_WRITE, 1);
	if (!tiered && write)
		reason = STREAM_WRITE;
	else if (vmf->flags & FAULT_FLAG_UNSHARE)
		reason = STREAM_UNSHARE;
	else if (!stream_exclusive(vmf))
		reason = STREAM_NONEXCL;
	else if (pte_swp_uffd_wp(vmf->orig_pte))
		reason = STREAM_UNSUPPORTED;
	else {
		d->run = 1;
		if (s->run && s->generation == d->generation &&
		    s->mm_id == vma->vm_mm->context.ctx_id &&
		    s->vma_start == vma->vm_start && s->vma_end == vma->vm_end &&
		    page > s->last_page && page - s->last_page <= 16)
			d->run = min(s->run + 1, 12U);
		else if (s->run)
			stream_count(STREAM_RESET, 1);
		stream_count(d->run == 1 ? STREAM_RUN1 :
			     d->run == 12 ? STREAM_RUN12 : STREAM_RUN2_11, 1);
		reason = d->run == 12 ? STREAM_ADMIT : STREAM_COLD;
		d->order0 = tiered && write && d->run < 12;
	}
	if (!d->run)
		s->run = 0;
	stream_count(reason, 1);
	return reason == STREAM_ADMIT || d->order0;
}

void stream_hit(struct vm_fault *vmf)
{
	stream_count(STREAM_HIT, 1);
	if ((vmf->flags & FAULT_FLAG_UNSHARE) ||
	    (stream_mode(READ_ONCE(stream_generation)) == 2 ?
	     !stream_exclusive(vmf) : (vmf->flags & FAULT_FLAG_WRITE)))
		current->hermit_stream.run = 0;
}

void stream_commit(struct vm_fault *vmf, struct stream_decision *d,
		   unsigned long start, unsigned int nr)
{
	typeof(current->hermit_stream) *s = &current->hermit_stream;

	if (d->run) {
		s->generation = d->generation;
		s->mm_id = vmf->vma->vm_mm->context.ctx_id;
		s->vma_start = vmf->vma->vm_start;
		s->vma_end = vmf->vma->vm_end;
		s->last_page = (start >> PAGE_SHIFT) + nr - 1;
		s->run = d->run;
	}
	d->tracked = false;
}
#endif
