/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_HERMIT_STREAM_H
#define MM_HERMIT_STREAM_H

#include <linux/jump_label.h>

struct vm_fault;
struct mem_cgroup;
struct dentry;

enum stream_event {
	STREAM_FIRST_LIMITED,
	STREAM_HIT,
	STREAM_MISS,
	STREAM_WRITE,
	STREAM_UNSHARE,
	STREAM_NONEXCL,
	STREAM_UNSUPPORTED,
	STREAM_COLD,
	STREAM_ADMIT,
	STREAM_RUN1,
	STREAM_RUN2_11,
	STREAM_RUN12,
	STREAM_RESET,
	STREAM_CACHE_MAP,
	STREAM_BACKED_PAGES,
	STREAM_CLEAN_RECLAIM_PAGES,
	STREAM_RETRY,
	STREAM_ERROR,
	STREAM_ALLOC_FAIL,
	STREAM_SHAPE_FAIL,
	STREAM_CACHE_MEMBER,
	STREAM_SLOT_FAIL,
	STREAM_IO_FAIL,
	STREAM_PTE_RACE,
	/* Consecutive event indices for orders 0..9; each counts mappings. */
	STREAM_FIRST_ORDER,
	STREAM_DIRECT_ORDER = STREAM_FIRST_ORDER + 10,
	STREAM_MERGE_ORDER = STREAM_DIRECT_ORDER + 10,
	STREAM_NR = STREAM_MERGE_ORDER + 10
};

struct stream_decision {
	u64 generation;
	unsigned int run;
	bool tracked;
	bool order0;
};

#if defined(CONFIG_HERMIT) && defined(CONFIG_MEMCG) && defined(CONFIG_THP_SWAP)
DECLARE_STATIC_KEY_FALSE(hermit_stream_key);
static inline bool stream_enabled(void)
{
	return static_branch_unlikely(&hermit_stream_key);
}

bool stream_scope(struct vm_fault *vmf);
bool stream_first_touch(struct vm_fault *vmf);
void stream_hit(struct vm_fault *vmf);
bool stream_route(struct vm_fault *vmf, struct stream_decision *decision, bool remote);
void stream_commit(struct vm_fault *vmf, struct stream_decision *decision,
		   unsigned long start, unsigned int nr);
void stream_count(enum stream_event event, unsigned long count);
void stream_count_memcg(struct mem_cgroup *memcg, enum stream_event event,
			unsigned long count);
void hermit_stream_init(struct dentry *root);
#else
static inline bool stream_enabled(void) { return false; }
static inline bool stream_scope(struct vm_fault *vmf) { return false; }
static inline bool stream_first_touch(struct vm_fault *vmf) { return false; }
static inline void stream_hit(struct vm_fault *vmf) {}
static inline bool stream_route(struct vm_fault *vmf, struct stream_decision *d, bool remote) { return true; }
static inline void stream_commit(struct vm_fault *vmf, struct stream_decision *d,
				 unsigned long start, unsigned int nr) {}
static inline void stream_count(enum stream_event event, unsigned long count) {}
static inline void stream_count_memcg(struct mem_cgroup *cg, enum stream_event event,
				      unsigned long count) {}
static inline void hermit_stream_init(struct dentry *root) {}
#endif
#endif
