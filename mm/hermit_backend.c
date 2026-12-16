// SPDX-License-Identifier: GPL-2.0
#include <linux/hermit_adc.h>
#include <linux/errno.h>
#include <linux/bitmap.h>
#include <linux/slab.h>
#include <linux/debugfs.h>
#include <linux/export.h>
#include <linux/hermit_backend.h>
#include <linux/memcontrol.h>
#include <linux/huge_mm.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/srcu.h>
#include <linux/swapops.h>
#include <linux/hash.h>
#include <linux/jiffies.h>
#include <linux/local_lock.h>
#include <linux/refcount.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include "hermit_retain.h"
#include "hermit_coalesce.h"

static const struct hermit_backend_ops __rcu *hermit_backend_ops;
static DEFINE_MUTEX(hermit_backend_lock);
DEFINE_STATIC_SRCU(hermit_backend_srcu);
#define HERMIT_CLUSTER_PAGES (1U << PMD_ORDER)
#define HERMIT_SLOT_VALID BIT(7)
#define HERMIT_HASH_BITS 9

struct hermit_remote_cluster {
	struct hlist_node node;
	struct rcu_head rcu;
	unsigned long key;
	spinlock_t lock;
	/* One reference per preparer, plus one while active_count is nonzero. */
	refcount_t refs;
	unsigned int active_count;
	/* Zero is empty. Low bits encode order + 1, including while pending. */
	u8 state[HERMIT_CLUSTER_PAGES];
	unsigned long offset[HERMIT_CLUSTER_PAGES];
	u64 generation[HERMIT_CLUSTER_PAGES];
};

struct hermit_bucket {
	spinlock_t lock;
	struct hlist_head head;
} ____cacheline_aligned_in_smp;

static struct hermit_bucket hermit_directory[1 << HERMIT_HASH_BITS];

struct hermit_shard {
	spinlock_t lock;
	unsigned int pages, free_pages, cursor;
	unsigned long unavailable;
	unsigned long *used[PMD_ORDER + 1];
} ____cacheline_aligned_in_smp;

struct hermit_pool {
	u64 generation;
	unsigned long boundary;
	unsigned int shift;
	unsigned long nr_shards;
	struct hermit_shard shards[];
};

/* Pool lifetime covers non-sleeping swap-slot teardown as well as I/O. */
static struct hermit_pool __rcu *hermit_pool;
static u64 hermit_remote_generation; /* registration mutex */

/* swap_range_free() may already hold the native swap cluster lock. Keep
 * scratch for the worst case (512 disjoint offsets) off the kernel stack.
 */
static DEFINE_PER_CPU(struct hermit_release_buffer {
	local_lock_t lock;
	unsigned long offsets[HERMIT_CLUSTER_PAGES];
}, hermit_release) = { .lock = INIT_LOCAL_LOCK(lock) };

static int __init hermit_directory_init(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(hermit_directory); i++)
		spin_lock_init(&hermit_directory[i].lock);
	return 0;
}
early_initcall(hermit_directory_init);

static void hermit_free_pool(struct hermit_pool *pool)
{
	unsigned long i;

	for (i = 0; i < pool->nr_shards; i++)
		kvfree(pool->shards[i].used[0]);
	kvfree(pool);
}

static struct hermit_pool *hermit_alloc_pool(const struct hermit_backend_ops *ops)
{
	unsigned long capacity = ops->capacity_pages;
	unsigned long pages, count, i;
	struct hermit_pool *pool;

	/* Aim for >=64 shards, retaining room for one largest supported WR.
	 * Every full shard divides a backend boundary; the tail may be short.
	 */
	pages = min(ops->boundary_pages, clamp_t(unsigned long,
			rounddown_pow_of_two(max(1UL, capacity / 64)),
			HERMIT_CLUSTER_PAGES, 65536));
	count = (capacity - 1) / pages + 1;
	pool = kvzalloc(struct_size(pool, shards, count), GFP_KERNEL);
	if (!pool)
		return NULL;
	pool->shift = ilog2(pages);
	pool->boundary = ops->boundary_pages;
	for (i = 0; i < count; i++) {
		struct hermit_shard *s = &pool->shards[i];
		unsigned int order, words = 0;

		s->pages = min(capacity, pages);
		s->free_pages = s->pages;
		spin_lock_init(&s->lock);
		for (order = 0; order <= PMD_ORDER; order++)
			words += BITS_TO_LONGS(DIV_ROUND_UP(s->pages, BIT(order)));
		s->used[0] = kvcalloc(words, sizeof(unsigned long), GFP_KERNEL);
		if (!s->used[0]) {
			hermit_free_pool(pool);
			return NULL;
		}
		for (order = 1; order <= PMD_ORDER; order++)
			s->used[order] = s->used[order - 1] +
				BITS_TO_LONGS(DIV_ROUND_UP(s->pages, BIT(order - 1)));
		pool->nr_shards++;
		capacity -= s->pages;
	}
	return pool;
}

static unsigned long hermit_remote_order_mask = BIT(0);
static atomic_long_t hermit_order_stores[PMD_ORDER + 1];
static atomic_long_t hermit_order_loads[PMD_ORDER + 1];
static atomic_long_t hermit_order_fallbacks[PMD_ORDER + 1];
static atomic_long_t hermit_order_errors[PMD_ORDER + 1];

#define HERMIT_LARGE_ORDER_MASK (BIT(0) | GENMASK(PMD_ORDER, 2))

static void hermit_va_flush(void);

int hermit_register_backend(const struct hermit_backend_ops *ops)
{
	int ret = 0;

	/*
	 * ->poll is required: the speculative swapin path
	 * (hermit_swap_read_folio_poll) always polls an async load, and
	 * silently succeeding without ->poll would mark an in-flight folio
	 * uptodate.
	 */
	if (!ops || !ops->load || !ops->store || !ops->poll ||
	    !(ops->supported_order_mask & BIT(0)) || !ops->capacity_pages ||
	    !is_power_of_2(ops->boundary_pages) ||
	    !ops->submit_batch || !ops->poll_batch)
		return -EINVAL;
	mutex_lock(&hermit_backend_lock);
	if (rcu_access_pointer(hermit_backend_ops))
		ret = -EBUSY;
	else if (hermit_remote_generation == U64_MAX)
		ret = -EOVERFLOW;
	else {
		struct hermit_pool *pool = hermit_alloc_pool(ops);

		if (!pool) {
			ret = -ENOMEM;
		} else {
			pool->generation = ++hermit_remote_generation;
			rcu_assign_pointer(hermit_pool, pool);
			rcu_assign_pointer(hermit_backend_ops, ops);
		}
	}
	mutex_unlock(&hermit_backend_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(hermit_register_backend);

void hermit_unregister_backend(const struct hermit_backend_ops *ops)
{
	struct hermit_pool *pool;

	mutex_lock(&hermit_backend_lock);
	if (ops && rcu_access_pointer(hermit_backend_ops) == ops) {
		RCU_INIT_POINTER(hermit_backend_ops, NULL);
		synchronize_srcu(&hermit_backend_srcu);
		pool = rcu_replace_pointer(hermit_pool, NULL,
					  lockdep_is_held(&hermit_backend_lock));
		synchronize_rcu();
		hermit_va_flush();
		hermit_free_pool(pool);
	}
	mutex_unlock(&hermit_backend_lock);
}
EXPORT_SYMBOL_GPL(hermit_unregister_backend);

bool hermit_backend_ready(void)
{
	const struct hermit_backend_ops *ops;
	bool ready;
	int idx;

	idx = srcu_read_lock(&hermit_backend_srcu);
	ops = srcu_dereference(hermit_backend_ops, &hermit_backend_srcu);
	ready = ops && ops->load && ops->store;
	srcu_read_unlock(&hermit_backend_srcu, idx);
	return ready;
}
EXPORT_SYMBOL_GPL(hermit_backend_ready);

#define HERMIT_BACKEND_CALL(_member, _fallback, ...) ({ \
	const struct hermit_backend_ops *_ops; \
	int _ret = (_fallback); \
	int _idx = srcu_read_lock(&hermit_backend_srcu); \
	_ops = srcu_dereference(hermit_backend_ops, &hermit_backend_srcu); \
	if (_ops && _ops->_member) \
		_ret = _ops->_member(__VA_ARGS__); \
	srcu_read_unlock(&hermit_backend_srcu, _idx); \
	_ret; \
})

static int hermit_io_offset(struct hermit_io *io, bool write);

int hermit_backend_load(struct hermit_io *io, bool async)
{
	HERMIT_ADC_SCOPE(async ? ADC_READ_SUBMIT : ADC_READ_SYNC);
	const struct hermit_backend_ops *ops;
	int ret, idx = srcu_read_lock(&hermit_backend_srcu);

	ops = srcu_dereference(hermit_backend_ops, &hermit_backend_srcu);
	ret = ops ? hermit_io_offset(io, false) : -ENODEV;
	if (!ret)
		ret = ops->load(io, async);
	if (!ret && async) {
		io->backend = ops;
		io->srcu_idx = idx;
	} else {
		srcu_read_unlock(&hermit_backend_srcu, idx);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(hermit_backend_load);

int hermit_backend_store(struct hermit_io *io)
{
	HERMIT_ADC_SCOPE(ADC_WRITE_PAGE);
	const struct hermit_backend_ops *ops;
	int ret, idx = srcu_read_lock(&hermit_backend_srcu);

	ops = srcu_dereference(hermit_backend_ops, &hermit_backend_srcu);
	ret = ops ? hermit_io_offset(io, true) : -ENODEV;
	if (!ret)
		ret = ops->store(io);
	srcu_read_unlock(&hermit_backend_srcu, idx);
	return ret;
}
EXPORT_SYMBOL_GPL(hermit_backend_store);

int hermit_backend_poll(struct hermit_io *io, bool wait)
{
	HERMIT_ADC_SCOPE(ADC_POLL_LOAD);
	int ret;

	if (!io->backend)
		return -EINVAL;
	ret = io->backend->poll(io, wait);
	if (ret != -EAGAIN) {
		io->backend = NULL;
		srcu_read_unlock(&hermit_backend_srcu, io->srcu_idx);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(hermit_backend_poll);

int hermit_backend_submit_batch(struct hermit_batch *batch)
{
	HERMIT_ADC_SCOPE(batch->write ? ADC_BATCH_WRITE_SUBMIT : ADC_BATCH_READ_SUBMIT);
	const struct hermit_backend_ops *ops;
	int idx, ret = 0;
	unsigned int i;

	if (!batch->nr || batch->nr > HERMIT_BATCH_MAX)
		return -EINVAL;
	idx = srcu_read_lock(&hermit_backend_srcu);
	ops = srcu_dereference(hermit_backend_ops, &hermit_backend_srcu);
	if (!ops) {
		ret = -ENODEV;
		goto out;
	}
	for (i = 0; i < batch->nr; i++) {
		struct hermit_io io = { .entry = batch->entries[i] };

		if (batch->subpages[i] >= folio_nr_pages(batch->folios[i])) {
			ret = -EINVAL;
			goto out;
		}
		ret = hermit_io_offset(&io, batch->write);
		if (ret)
			goto out;
		batch->offsets[i] = io.remote_offset;
		batch->status[i] = -EINPROGRESS;
	}
	ret = ops->submit_batch(batch);
	if (!ret) {
		batch->backend = ops;
		batch->srcu_idx = idx;
		return 0;
	}
out:
	/* submit_batch must drain any partial submission on error. */
	for (i = 0; i < batch->nr; i++)
		batch->status[i] = ret;
	srcu_read_unlock(&hermit_backend_srcu, idx);
	return ret;
}
EXPORT_SYMBOL_GPL(hermit_backend_submit_batch);

int hermit_backend_poll_batch(struct hermit_batch *batch, bool wait)
{
	HERMIT_ADC_SCOPE(batch->write ? ADC_BATCH_WRITE_POLL : ADC_BATCH_READ_POLL);
	int ret;

	if (!batch->backend)
		return -EINVAL;
	ret = batch->backend->poll_batch(batch, wait);
	if (ret != -EAGAIN) {
		batch->backend = NULL;
		srcu_read_unlock(&hermit_backend_srcu, batch->srcu_idx);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(hermit_backend_poll_batch);

unsigned long hermit_backend_effective_order_mask(void)
{
	const struct hermit_backend_ops *ops;
	unsigned long mask = BIT(0);
	int idx;

	idx = srcu_read_lock(&hermit_backend_srcu);
	ops = srcu_dereference(hermit_backend_ops, &hermit_backend_srcu);
	if (ops)
		mask = READ_ONCE(hermit_remote_order_mask) &
			ops->supported_order_mask;
	srcu_read_unlock(&hermit_backend_srcu, idx);
	return mask | BIT(0);
}
EXPORT_SYMBOL_GPL(hermit_backend_effective_order_mask);

unsigned int hermit_backend_transfer_order(unsigned int folio_order)
{
	if (folio_order <= PMD_ORDER &&
	    (hermit_backend_effective_order_mask() & BIT(folio_order)))
		return folio_order;
	return 0;
}
EXPORT_SYMBOL_GPL(hermit_backend_transfer_order);

static swp_entry_t hermit_entry_offset(swp_entry_t entry, unsigned int index)
{
	return swp_entry(swp_type(entry), swp_offset(entry) + index);
}

static unsigned long hermit_cluster_key(swp_entry_t entry)
{
	return entry.val >> PMD_ORDER;
}

static unsigned int hermit_slot(swp_entry_t entry)
{
	return swp_offset(entry) & (HERMIT_CLUSTER_PAGES - 1);
}

static struct hermit_bucket *hermit_bucket(unsigned long key)
{
	return &hermit_directory[hash_long(key, HERMIT_HASH_BITS)];
}

static struct hermit_remote_cluster *hermit_lookup(unsigned long key)
{
	struct hermit_remote_cluster *c;

	hlist_for_each_entry_rcu(c, &hermit_bucket(key)->head, node)
		if (c->key == key)
			return c;
	return NULL;
}

static void hermit_cluster_put(struct hermit_remote_cluster *c)
{
	struct hermit_bucket *b = hermit_bucket(c->key);

	if (!refcount_dec_and_test(&c->refs))
		return;
	spin_lock(&b->lock);
	hlist_del_rcu(&c->node);
	spin_unlock(&b->lock);
	kvfree_rcu(c, rcu);
}

static struct hermit_remote_cluster *hermit_cluster_get(unsigned long key)
{
	struct hermit_bucket *b = hermit_bucket(key);
	struct hermit_remote_cluster *c, *new;

	rcu_read_lock();
	c = hermit_lookup(key);
	if (c && refcount_inc_not_zero(&c->refs)) {
		rcu_read_unlock();
		return c;
	}
	rcu_read_unlock();
	new = kvzalloc(sizeof(*new), GFP_NOIO);
	if (!new)
		return NULL;
	new->key = key;
	spin_lock_init(&new->lock);
	refcount_set(&new->refs, 1);
	spin_lock(&b->lock);
	hlist_for_each_entry(c, &b->head, node) {
		if (c->key == key && refcount_inc_not_zero(&c->refs)) {
			spin_unlock(&b->lock);
			kvfree(new);
			return c;
		}
	}
	hlist_add_head_rcu(&new->node, &b->head);
	spin_unlock(&b->lock);
	return new;
}

/* Level k marks occupied aligned 2^k-page regions. Allocation only searches
 * one bit per candidate extent. On free, propagate completely free children
 * to their parent. A partial group at the end is never an extent candidate.
 */
static void hermit_mark_allocated(struct hermit_shard *s, unsigned int pos,
				  unsigned int nr)
{
	unsigned int first = pos, last = pos + nr - 1, order;

	for (order = 0; order <= PMD_ORDER; order++) {
		bitmap_set(s->used[order], first, last - first + 1);
		first >>= 1;
		last >>= 1;
	}
	WRITE_ONCE(s->free_pages, s->free_pages - nr);
	s->cursor = pos + nr;
}

static void hermit_mark_free(struct hermit_shard *s, unsigned int pos,
			     unsigned int nr)
{
	unsigned int first = pos, end = pos + nr, order;
	unsigned long unavailable = s->unavailable;

	for (order = 0; order <= PMD_ORDER && first < end; order++) {
		unsigned long *used = s->used[order];

		bitmap_clear(used, first, end - first);
		unavailable &= ~BIT(order);
		if ((first & 1) && !test_bit(first - 1, used))
			first--;
		if ((end & 1) && end < (s->pages >> order) && !test_bit(end, used))
			end++;
		first = DIV_ROUND_UP(first, 2);
		end >>= 1;
	}
	WRITE_ONCE(s->unavailable, unavailable);
	WRITE_ONCE(s->free_pages, s->free_pages + nr);
}

static bool hermit_try_shard(struct hermit_shard *s, unsigned int nr,
			     unsigned int order, bool partial, unsigned int *pos)
{
	unsigned int size, cursor;
	unsigned long index, align = BIT(order) - 1;
	bool found = false;

	/* Hints can only skip a probe. Allocation is validated under the lock. */
	if (READ_ONCE(s->free_pages) < nr ||
	    (!partial && (READ_ONCE(s->unavailable) & BIT(order))))
		return false;
	spin_lock(&s->lock);
	if (s->free_pages < nr)
		goto out;
	if (partial) {
		/* A non-power-of-two SG batch can also use a partially free
		 * aligned block, including a short last shard.
		 */
		index = bitmap_find_next_zero_area(s->used[0], s->pages,
						  s->cursor, nr, align);
		if (index >= s->pages && s->cursor)
			index = bitmap_find_next_zero_area(s->used[0], s->pages,
							  0, nr, align);
		if (index >= s->pages)
			goto out;
		*pos = index;
	} else {
		if (s->unavailable & BIT(order))
			goto out;
		size = s->pages >> order;
		cursor = DIV_ROUND_UP(s->cursor, BIT(order));
		index = find_next_zero_bit(s->used[order], size, cursor);
		if (index >= size && cursor)
			index = find_first_zero_bit(s->used[order], size);
		if (index >= size) {
			WRITE_ONCE(s->unavailable, s->unavailable |
				   GENMASK(PMD_ORDER, order));
			goto out;
		}
		*pos = index << order;
	}
	hermit_mark_allocated(s, *pos, nr);
	found = true;
out:
	spin_unlock(&s->lock);
	return found;
}

static int hermit_alloc_extent(struct hermit_pool *pool, unsigned int nr,
			       unsigned long *start)
{
	unsigned long first, stride, lane, index, i;
	unsigned int order = order_base_2(nr), pos, pass;
	unsigned int passes = is_power_of_2(nr) ? 1 : 2;

	if (!pool || nr > pool->boundary)
		return -ENOSPC;
	first = raw_smp_processor_id() % pool->nr_shards;
	stride = min_t(unsigned long, num_possible_cpus(), pool->nr_shards);
	/* Visit this CPU's other shards before borrowing a neighbour's.
	 * This permutation visits every shard, including a short final lane.
	 */
	for (pass = 0; pass < passes; pass++) {
		index = first;
		lane = first % stride;
		for (i = 0; i < pool->nr_shards; i++) {
			if (hermit_try_shard(&pool->shards[index], nr, order,
					     pass, &pos)) {
				*start = (index << pool->shift) + pos;
				return 0;
			}
			index += stride;
			if (index >= pool->nr_shards) {
				if (++lane == stride)
					lane = 0;
				index = lane;
			}
		}
	}
	return -ENOSPC;
}

static void hermit_free_offsets(struct hermit_pool *pool, unsigned long *offsets,
				unsigned int count)
{
	unsigned int i = 0;

	while (i < count) {
		unsigned long start = offsets[i++];
		struct hermit_shard *s = &pool->shards[start >> pool->shift];
		unsigned int pos = start & ((1UL << pool->shift) - 1);
		unsigned int nr = 1;

		while (i < count && nr < s->pages - pos &&
		       offsets[i] == start + nr) {
			nr++;
			i++;
		}
		spin_lock(&s->lock);
		hermit_mark_free(s, pos, nr);
		spin_unlock(&s->lock);
	}
}

/* One contiguous run, always inside a single shard. */
static void hermit_free_run(struct hermit_pool *pool, unsigned long start,
			    unsigned int nr)
{
	struct hermit_shard *s = &pool->shards[start >> pool->shift];
	unsigned int pos = start & ((1UL << pool->shift) - 1);

	spin_lock(&s->lock);
	hermit_mark_free(s, pos, nr);
	spin_unlock(&s->lock);
}

/* Callers hold swapcache folio locks or HAS_CACHE reservations across I/O.
 * For a scattered batch, install only the entries belonging to this cluster.
 * No physical lock is taken until after the metadata update is complete.
 */
static void hermit_update_cluster(struct hermit_remote_cluster *c,
		struct hermit_pool *pool, swp_entry_t entry, unsigned int nr,
		const swp_entry_t *batch, unsigned long start, u8 state)
{
	unsigned int first = hermit_slot(entry), old_count, count = 0, i;
	unsigned long *offsets;
	bool drop;

	local_lock(&hermit_release.lock);
	offsets = this_cpu_ptr(&hermit_release)->offsets;
	spin_lock(&c->lock);
	old_count = c->active_count;
	for (i = 0; i < nr; i++) {
		unsigned int slot = first + i;

		if (batch) {
			if (hermit_cluster_key(batch[i]) != c->key)
				continue;
			slot = hermit_slot(batch[i]);
		}
		if (c->state[slot]) {
			if (pool && c->generation[slot] == pool->generation)
				offsets[count++] = c->offset[slot];
			c->active_count--;
		}
		c->state[slot] = state;
		if (state) {
			c->offset[slot] = start + i;
			c->generation[slot] = pool->generation;
			c->active_count++;
		}
	}
	if (!old_count && c->active_count)
		refcount_inc(&c->refs);
	drop = old_count && !c->active_count;
	spin_unlock(&c->lock);
	hermit_free_offsets(pool, offsets, count);
	local_unlock(&hermit_release.lock);
	if (drop)
		hermit_cluster_put(c);
}

/*
 * VA-window remote reservation.
 *
 * Pages of one VA window are usually swapped out in several reclaim passes.
 * Every pass allocates its own remote extent, so a later gather read of that
 * window sees scattered remote offsets and issues one RDMA WR per page. This
 * holds R contiguous remote pages for a window for T milliseconds, so later
 * pages of the same window land next to the earlier ones.
 *
 * try_to_unmap_one() records (entry, mm, address) while it installs the swap
 * PTE; hermit_prepare_entries() consumes that record and takes the next
 * offset of the window's reservation. Only order-0 stores take part: a larger
 * folio already gets one contiguous, order-tagged extent of its own.
 */
#define HERMIT_VA_SLOT_BITS	10
#define HERMIT_VA_WINDOW_BITS	8
#define HERMIT_VA_SLOT_TTL_NS	(1000ULL * NSEC_PER_MSEC)
#define HERMIT_VA_SWEEP_MIN_MS	10
#define HERMIT_VA_SWEEP_MAX_MS	1000

struct hermit_va_bucket {
	spinlock_t lock;
	struct hlist_head head;
};

struct hermit_va_slot {
	struct hlist_node node;
	swp_entry_t entry;
	u64 mm_id;
	unsigned long address;
	u64 stamp_ns;
};

struct hermit_va_window {
	struct hlist_node node;
	u64 mm_id;
	u64 pool_gen;
	unsigned long base;
	unsigned long start;
	unsigned int nr;
	unsigned int used;
	u64 expire_ns;
};

static struct hermit_va_bucket hermit_va_slots[1 << HERMIT_VA_SLOT_BITS];
static struct hermit_va_bucket hermit_va_windows[1 << HERMIT_VA_WINDOW_BITS];
static struct kmem_cache *hermit_va_slot_cache, *hermit_va_window_cache;
DEFINE_STATIC_KEY_FALSE(hermit_va_reserve_key);
EXPORT_SYMBOL_GPL(hermit_va_reserve_key);
static DEFINE_MUTEX(hermit_va_knob_lock);
static u32 hermit_va_reserve_pages, hermit_va_window_order = 2,
	   hermit_va_reserve_ms;
static atomic_long_t hermit_va_pages_reserved;

enum hermit_va_stat {
	HERMIT_VA_SLOT_INSERTS, HERMIT_VA_SLOT_HITS, HERMIT_VA_SLOT_MISSES,
	HERMIT_VA_SLOT_EVICTED, HERMIT_VA_SLOT_DROPPED,
	HERMIT_VA_TAKE_HITS, HERMIT_VA_TAKE_NEW, HERMIT_VA_TAKE_FULL,
	HERMIT_VA_TAKE_EXPIRED, HERMIT_VA_TAKE_ALLOC_FAIL,
	HERMIT_VA_PAGES_HANDED, HERMIT_VA_PAGES_RELEASED,
	HERMIT_VA_NR_STATS,
};

static const char *const hermit_va_stat_names[HERMIT_VA_NR_STATS] = {
	"slot_inserts", "slot_hits", "slot_misses", "slot_evicted",
	"slot_dropped", "take_hits", "take_new", "take_full",
	"take_expired", "take_alloc_fail", "pages_handed", "pages_released",
};

static atomic_long_t hermit_va_stats[HERMIT_VA_NR_STATS];

static void hermit_va_sweep(struct work_struct *work);
static DECLARE_DELAYED_WORK(hermit_va_sweep_work, hermit_va_sweep);

static int __init hermit_va_early_init(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(hermit_va_slots); i++) {
		spin_lock_init(&hermit_va_slots[i].lock);
		INIT_HLIST_HEAD(&hermit_va_slots[i].head);
	}
	for (i = 0; i < ARRAY_SIZE(hermit_va_windows); i++) {
		spin_lock_init(&hermit_va_windows[i].lock);
		INIT_HLIST_HEAD(&hermit_va_windows[i].head);
	}
	hermit_va_slot_cache = kmem_cache_create("hermit_va_slot",
						 sizeof(struct hermit_va_slot), 0, 0,
						 NULL);
	hermit_va_window_cache = kmem_cache_create("hermit_va_window",
						   sizeof(struct hermit_va_window), 0, 0,
						   NULL);
	return 0;
}
early_initcall(hermit_va_early_init);

static unsigned int hermit_va_sweep_delay_ms(void)
{
	return clamp_t(unsigned int, READ_ONCE(hermit_va_reserve_ms),
		       HERMIT_VA_SWEEP_MIN_MS, HERMIT_VA_SWEEP_MAX_MS);
}

static void hermit_va_arm_sweep(void)
{
	if (!delayed_work_pending(&hermit_va_sweep_work))
		schedule_delayed_work(&hermit_va_sweep_work,
				      msecs_to_jiffies(hermit_va_sweep_delay_ms()));
}

/* Called under the page table lock, so nothing here may sleep. */
void __hermit_va_note_unmap(swp_entry_t entry, struct mm_struct *mm,
			    unsigned long address)
{
	struct hermit_va_bucket *b;
	struct hermit_va_slot *slot, *pos;
	struct hlist_node *tmp;
	u64 now;

	if (!READ_ONCE(hermit_va_reserve_pages) || !hermit_va_slot_cache)
		return;
	now = ktime_get_mono_fast_ns();
	slot = kmem_cache_alloc(hermit_va_slot_cache, GFP_NOWAIT | __GFP_NOWARN);
	if (!slot) {
		atomic_long_inc(&hermit_va_stats[HERMIT_VA_SLOT_DROPPED]);
		return;
	}
	slot->entry = entry;
	slot->mm_id = mm->context.ctx_id;
	slot->address = address;
	slot->stamp_ns = now;
	b = &hermit_va_slots[hash_64(entry.val, HERMIT_VA_SLOT_BITS)];
	spin_lock(&b->lock);
	/* A stale record must never hand a reused slot an old address. */
	hlist_for_each_entry_safe(pos, tmp, &b->head, node) {
		if (pos->entry.val == entry.val)
			goto duplicate;
		if (now - pos->stamp_ns > HERMIT_VA_SLOT_TTL_NS) {
			hlist_del(&pos->node);
			kmem_cache_free(hermit_va_slot_cache, pos);
			atomic_long_inc(&hermit_va_stats[HERMIT_VA_SLOT_EVICTED]);
		}
	}
	hlist_add_head(&slot->node, &b->head);
	spin_unlock(&b->lock);
	atomic_long_inc(&hermit_va_stats[HERMIT_VA_SLOT_INSERTS]);
	return;
duplicate:
	spin_unlock(&b->lock);
	kmem_cache_free(hermit_va_slot_cache, slot);
}
EXPORT_SYMBOL_GPL(__hermit_va_note_unmap);

/* Frees a run the allocator still owns. The caller owns pages_reserved. */
static void hermit_va_release(struct hermit_pool *pool, unsigned long start,
			      unsigned int nr)
{
	hermit_free_run(pool, start, nr);
	atomic_long_add(nr, &hermit_va_stats[HERMIT_VA_PAGES_RELEASED]);
}

/* Returns 0 and the remote offset when the entry takes part in a window. */
static int hermit_va_reserve_take(struct hermit_pool *pool, swp_entry_t entry,
				  unsigned long *offset)
{
	struct hermit_va_bucket *sb, *wb;
	struct hermit_va_slot *pos;
	struct hermit_va_window *w, *fresh;
	unsigned long address = 0, base, start, tail_start = 0;
	unsigned int nr, order, tail_nr = 0, held;
	u64 mm_id = 0, now, ttl;
	bool have = false;
	int ret;

	nr = READ_ONCE(hermit_va_reserve_pages);
	order = READ_ONCE(hermit_va_window_order);
	if (!pool || !nr || order > PMD_ORDER || !hermit_va_slot_cache ||
	    !hermit_va_window_cache)
		return -ENOENT;
	now = ktime_get_mono_fast_ns();
	ttl = (u64)READ_ONCE(hermit_va_reserve_ms) * NSEC_PER_MSEC;

	sb = &hermit_va_slots[hash_64(entry.val, HERMIT_VA_SLOT_BITS)];
	spin_lock(&sb->lock);
	hlist_for_each_entry(pos, &sb->head, node)
		if (pos->entry.val == entry.val)
			break;
	if (pos) {
		if (now - pos->stamp_ns <= HERMIT_VA_SLOT_TTL_NS) {
			mm_id = pos->mm_id;
			address = pos->address;
			have = true;
		}
		hlist_del(&pos->node);
		kmem_cache_free(hermit_va_slot_cache, pos);
	}
	spin_unlock(&sb->lock);
	if (!have) {
		atomic_long_inc(&hermit_va_stats[HERMIT_VA_SLOT_MISSES]);
		return -ENOENT;
	}
	atomic_long_inc(&hermit_va_stats[HERMIT_VA_SLOT_HITS]);

	base = ALIGN_DOWN(address, (1UL << order) * PAGE_SIZE);
	wb = &hermit_va_windows[hash_64(mm_id ^ (base >> PAGE_SHIFT),
					HERMIT_VA_WINDOW_BITS)];
	spin_lock(&wb->lock);
	hlist_for_each_entry(w, &wb->head, node) {
		if (w->mm_id != mm_id || w->base != base)
			continue;
		if (w->pool_gen == pool->generation && now < w->expire_ns &&
		    w->used < w->nr) {
			*offset = w->start + w->used++;
			w->expire_ns = now + ttl;
			spin_unlock(&wb->lock);
			atomic_long_dec(&hermit_va_pages_reserved);
			atomic_long_inc(&hermit_va_stats[HERMIT_VA_TAKE_HITS]);
			atomic_long_inc(&hermit_va_stats[HERMIT_VA_PAGES_HANDED]);
			return 0;
		}
		tail_start = w->start + w->used;
		tail_nr = w->pool_gen == pool->generation ? w->nr - w->used : 0;
		held = w->nr - w->used;
		atomic_long_inc(&hermit_va_stats[w->used >= w->nr ?
						 HERMIT_VA_TAKE_FULL :
						 HERMIT_VA_TAKE_EXPIRED]);
		hlist_del(&w->node);
		kmem_cache_free(hermit_va_window_cache, w);
		atomic_long_sub(held, &hermit_va_pages_reserved);
		break;
	}
	spin_unlock(&wb->lock);
	if (tail_nr)
		hermit_va_release(pool, tail_start, tail_nr);

	ret = hermit_alloc_extent(pool, nr, &start);
	if (ret) {
		atomic_long_inc(&hermit_va_stats[HERMIT_VA_TAKE_ALLOC_FAIL]);
		return ret;
	}
	fresh = kmem_cache_alloc(hermit_va_window_cache,
				  GFP_NOWAIT | __GFP_NOWARN);
	if (!fresh) {
		if (nr > 1)
			hermit_va_release(pool, start + 1, nr - 1);
		*offset = start;
		atomic_long_inc(&hermit_va_stats[HERMIT_VA_PAGES_HANDED]);
		return 0;
	}
	fresh->mm_id = mm_id;
	fresh->pool_gen = pool->generation;
	fresh->base = base;
	fresh->start = start;
	fresh->nr = nr;
	fresh->used = 1;
	fresh->expire_ns = now + ttl;

	spin_lock(&wb->lock);
	/* Another CPU may have opened the same window while we allocated. */
	hlist_for_each_entry(w, &wb->head, node) {
		if (w->mm_id != mm_id || w->base != base ||
		    w->pool_gen != pool->generation || now >= w->expire_ns ||
		    w->used >= w->nr)
			continue;
		*offset = w->start + w->used++;
		w->expire_ns = now + ttl;
		spin_unlock(&wb->lock);
		kmem_cache_free(hermit_va_window_cache, fresh);
		/* Our extent never entered pages_reserved; free it as is. */
		hermit_va_release(pool, start, nr);
		atomic_long_dec(&hermit_va_pages_reserved);
		atomic_long_inc(&hermit_va_stats[HERMIT_VA_TAKE_HITS]);
		atomic_long_inc(&hermit_va_stats[HERMIT_VA_PAGES_HANDED]);
		return 0;
	}
	hlist_add_head(&fresh->node, &wb->head);
	spin_unlock(&wb->lock);
	atomic_long_add(nr - 1, &hermit_va_pages_reserved);
	atomic_long_inc(&hermit_va_stats[HERMIT_VA_TAKE_NEW]);
	atomic_long_inc(&hermit_va_stats[HERMIT_VA_PAGES_HANDED]);
	hermit_va_arm_sweep();
	*offset = start;
	return 0;
}

/* Releases expired reservations. Runs under RCU so the pool stays valid. */
static void hermit_va_sweep(struct work_struct *work)
{
	struct hermit_pool *pool;
	unsigned int i;
	u64 now = ktime_get_mono_fast_ns();

	rcu_read_lock();
	pool = rcu_dereference(hermit_pool);
	for (i = 0; i < ARRAY_SIZE(hermit_va_windows); i++) {
		struct hermit_va_bucket *b = &hermit_va_windows[i];
		struct hermit_va_window *w;
		struct hlist_node *tmp;

		spin_lock(&b->lock);
		hlist_for_each_entry_safe(w, tmp, &b->head, node) {
			unsigned long tail_start = w->start + w->used;
			unsigned int tail_nr = w->nr - w->used;
			bool live = pool && w->pool_gen == pool->generation;

			if (live && now < w->expire_ns)
				continue;
			hlist_del(&w->node);
			kmem_cache_free(hermit_va_window_cache, w);
			if (live && tail_nr) {
				hermit_free_run(pool, tail_start, tail_nr);
				atomic_long_add(tail_nr,
						&hermit_va_stats[HERMIT_VA_PAGES_RELEASED]);
			}
			atomic_long_sub(tail_nr, &hermit_va_pages_reserved);
		}
		spin_unlock(&b->lock);
	}
	rcu_read_unlock();
	if (READ_ONCE(hermit_va_reserve_pages) ||
	    atomic_long_read(&hermit_va_pages_reserved) > 0)
		hermit_va_arm_sweep();
}

/* The pool is gone: drop every record without touching the allocator. */
static void hermit_va_flush(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(hermit_va_windows); i++) {
		struct hermit_va_bucket *b = &hermit_va_windows[i];
		struct hermit_va_window *w;
		struct hlist_node *tmp;

		spin_lock(&b->lock);
		hlist_for_each_entry_safe(w, tmp, &b->head, node) {
			atomic_long_sub(w->nr - w->used,
					&hermit_va_pages_reserved);
			hlist_del(&w->node);
			kmem_cache_free(hermit_va_window_cache, w);
		}
		spin_unlock(&b->lock);
	}
}

static int hermit_va_stats_show(struct seq_file *m, void *v)
{
	int i;

	for (i = 0; i < HERMIT_VA_NR_STATS; i++)
		seq_printf(m, "%s %ld\n", hermit_va_stat_names[i],
			   atomic_long_read(&hermit_va_stats[i]));
	seq_printf(m, "pages_reserved %ld\n",
		   atomic_long_read(&hermit_va_pages_reserved));
	seq_printf(m, "reserve_pages %u\nwindow_order %u\nreserve_ms %u\n",
		   READ_ONCE(hermit_va_reserve_pages),
		   READ_ONCE(hermit_va_window_order),
		   READ_ONCE(hermit_va_reserve_ms));
	return 0;
}

static int hermit_va_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, hermit_va_stats_show, NULL);
}

static ssize_t hermit_va_stats_reset(struct file *file, const char __user *buf,
				     size_t len, loff_t *pos)
{
	unsigned int val;
	int i;

	if (kstrtouint_from_user(buf, len, 0, &val) || val)
		return -EINVAL;
	for (i = 0; i < HERMIT_VA_NR_STATS; i++)
		atomic_long_set(&hermit_va_stats[i], 0);
	return len;
}

static const struct file_operations hermit_va_stats_fops = {
	.open = hermit_va_stats_open, .read = seq_read,
	.write = hermit_va_stats_reset, .llseek = seq_lseek,
	.release = single_release,
};

static int hermit_va_knob_set(void *data, u64 value)
{
	u32 *knob = data;
	u32 nr, order;

	guard(mutex)(&hermit_va_knob_lock);
	nr = hermit_va_reserve_pages;
	order = hermit_va_window_order;
	if (knob == &hermit_va_window_order) {
		if (value != 2 && value != 4 && value != 9)
			return -EINVAL;
		if (nr && nr > (1U << value))
			return -EINVAL;
	} else if (knob == &hermit_va_reserve_pages) {
		if (value > (1U << order))
			return -EINVAL;
	} else if (!value || value > 3600000) {
		return -EINVAL;
	}
	WRITE_ONCE(*knob, value);
	if (knob == &hermit_va_reserve_pages && !!nr != !!value) {
		if (value)
			static_branch_enable(&hermit_va_reserve_key);
		else
			static_branch_disable(&hermit_va_reserve_key);
	}
	return 0;
}

static int hermit_va_knob_get(void *data, u64 *value)
{
	*value = READ_ONCE(*(u32 *)data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(hermit_va_knob_fops, hermit_va_knob_get,
			 hermit_va_knob_set, "%llu\n");

static void hermit_va_debugfs_init(struct dentry *root)
{
	debugfs_create_file("va_reserve_pages", 0600, root,
			    &hermit_va_reserve_pages, &hermit_va_knob_fops);
	debugfs_create_file("va_reserve_window_order", 0600, root,
			    &hermit_va_window_order, &hermit_va_knob_fops);
	debugfs_create_file("va_reserve_ms", 0600, root,
			    &hermit_va_reserve_ms, &hermit_va_knob_fops);
	debugfs_create_file("va_reserve_stats", 0600, root, NULL,
			    &hermit_va_stats_fops);
}

/* Pin every destination before allocating the extent. After allocation no
 * installation step can fail, including for an unaligned or scattered batch.
 */
static int hermit_prepare_entries(swp_entry_t entry, unsigned int nr,
				  unsigned int order, const swp_entry_t *batch)
{
	struct hermit_remote_cluster *clusters[HERMIT_BATCH_MAX];
	unsigned int i, n = 0, done = 0;
	unsigned long start;
	struct hermit_pool *pool;
	int ret = -ENOMEM;

	for (i = 0; i < nr;) {
		swp_entry_t e = batch ? batch[i] : hermit_entry_offset(entry, i);
		unsigned long key = hermit_cluster_key(e);
		unsigned int j;

		for (j = 0; j < n; j++)
			if (clusters[j]->key == key)
				break;
		if (j == n) {
			clusters[n] = hermit_cluster_get(key);
			if (!clusters[n])
				goto put;
			n++;
		}
		i += batch ? 1 : min(nr - i, HERMIT_CLUSTER_PAGES - hermit_slot(e));
	}
	rcu_read_lock();
	pool = rcu_dereference(hermit_pool);
	ret = -ENOENT;
	if (nr == 1 && !batch && static_branch_unlikely(&hermit_va_reserve_key))
		ret = hermit_va_reserve_take(pool, entry, &start);
	if (ret)
		ret = hermit_alloc_extent(pool, nr, &start);
	if (!ret) {
		for (i = 0; i < n; i++) {
			swp_entry_t e = hermit_entry_offset(entry, done);
			unsigned int len = batch ? nr : min(nr - done,
					HERMIT_CLUSTER_PAGES - hermit_slot(e));

			hermit_update_cluster(clusters[i], pool, e, len, batch,
					      start + done, order + 1);
			if (!batch)
				done += len;
		}
	}
	rcu_read_unlock();
put:
	while (n)
		hermit_cluster_put(clusters[--n]);
	return ret;
}

int hermit_backend_prepare_remote(swp_entry_t entry, unsigned int order)
{
	if (order > PMD_ORDER)
		return -EINVAL;
	return hermit_prepare_entries(entry, 1U << order, order, NULL);
}
EXPORT_SYMBOL_GPL(hermit_backend_prepare_remote);

int hermit_backend_prepare_batch(struct hermit_batch *batch)
{
	if (!batch->nr || batch->nr > HERMIT_BATCH_MAX || !batch->write)
		return -EINVAL;
	return hermit_prepare_entries(batch->entries[0], batch->nr, 0,
				      batch->entries);
}
EXPORT_SYMBOL_GPL(hermit_backend_prepare_batch);

void hermit_backend_invalidate_range(swp_entry_t entry, unsigned int nr)
{
	struct hermit_remote_cluster *c;

	rcu_read_lock();
	while (nr) {
		unsigned int len = min(nr, HERMIT_CLUSTER_PAGES - hermit_slot(entry));

		c = hermit_lookup(hermit_cluster_key(entry));
		if (c)
			hermit_update_cluster(c, rcu_dereference(hermit_pool),
					      entry, len, NULL, 0, 0);
		entry = hermit_entry_offset(entry, len);
		nr -= len;
	}
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(hermit_backend_invalidate_range);

void hermit_backend_invalidate(swp_entry_t entry)
{
	hermit_backend_invalidate_range(entry, 1);
}
EXPORT_SYMBOL_GPL(hermit_backend_invalidate);

void hermit_backend_abort_remote(swp_entry_t entry, unsigned int order)
{
	if (order <= PMD_ORDER)
		hermit_backend_invalidate_range(entry, 1U << order);
}
EXPORT_SYMBOL_GPL(hermit_backend_abort_remote);

int hermit_backend_commit_remote(swp_entry_t entry, unsigned int order)
{
	struct hermit_pool *pool;
	unsigned int done = 0, nr;
	int ret = -ESTALE;

	if (order > PMD_ORDER)
		return -EINVAL;
	nr = 1U << order;
	rcu_read_lock();
	pool = rcu_dereference(hermit_pool);
	while (pool && done < nr) {
		swp_entry_t e = hermit_entry_offset(entry, done);
		struct hermit_remote_cluster *c = hermit_lookup(hermit_cluster_key(e));
		unsigned int slot = hermit_slot(e);
		unsigned int len = min(nr - done, HERMIT_CLUSTER_PAGES - slot), i;

		if (!c)
			break;
		spin_lock(&c->lock);
		for (i = slot; i < slot + len; i++) {
			if (!c->state[i] || c->generation[i] != pool->generation)
				break;
			c->state[i] |= HERMIT_SLOT_VALID;
		}
		spin_unlock(&c->lock);
		if (i != slot + len)
			break;
		done += len;
	}
	if (done == nr)
		ret = 0;
	rcu_read_unlock();
	if (ret)
		hermit_backend_abort_remote(entry, order);
	return ret;
}
EXPORT_SYMBOL_GPL(hermit_backend_commit_remote);

int hermit_backend_entry_order(swp_entry_t entry)
{
	struct hermit_remote_cluster *c;
	u8 state = 0;

	rcu_read_lock();
	c = hermit_lookup(hermit_cluster_key(entry));
	if (c) {
		spin_lock(&c->lock);
		state = c->state[hermit_slot(entry)];
		spin_unlock(&c->lock);
	}
	rcu_read_unlock();
	return state & HERMIT_SLOT_VALID ? (state & ~HERMIT_SLOT_VALID) - 1 : -ENOENT;
}
EXPORT_SYMBOL_GPL(hermit_backend_entry_order);

bool hermit_backend_entry_remote(swp_entry_t entry)
{
	return hermit_backend_entry_order(entry) >= 0;
}
EXPORT_SYMBOL_GPL(hermit_backend_entry_remote);

enum hermit_lookup_mode {
	HERMIT_READ, HERMIT_WRITE, HERMIT_OWNERSHIP, HERMIT_SWAPIN,
};

static int hermit_io_offset_locked(struct hermit_io *io, enum hermit_lookup_mode mode,
		struct hermit_remote_cluster *c, struct hermit_pool *pool,
		unsigned int done, unsigned int len, unsigned int nr, bool *local)
{
	unsigned int slot = hermit_slot(io->entry) + done;
	unsigned int i;

	slot &= HERMIT_CLUSTER_PAGES - 1;
	for (i = 0; i < len; i++, slot++) {
		u8 state = c->state[slot];
		bool valid = state & HERMIT_SLOT_VALID;
		unsigned long offset;

		/* Ownership survives a backend generation change. A swapin extent
		 * must be wholly local or readable in one current remote chunk.
		 */
		if (mode == HERMIT_OWNERSHIP) {
			if (!valid)
				return -ESTALE;
			continue;
		}
		if (mode == HERMIT_SWAPIN) {
			if (!done && !i)
				*local = !valid;
			if (*local != !valid)
				return -ESTALE;
			if (*local)
				continue;
		}
		if (!pool || !state || (!valid && mode != HERMIT_WRITE) ||
		    c->generation[slot] != pool->generation)
			return -ESTALE;
		offset = c->offset[slot];
		if (!done && !i) {
			io->remote_offset = offset;
			if (nr > pool->boundary - (offset & (pool->boundary - 1)))
				return -ERANGE;
		} else if (offset != io->remote_offset + done + i) {
			return -ERANGE;
		}
	}
	return 0;
}

static int hermit_lookup_range(struct hermit_io *io, enum hermit_lookup_mode mode)
{
	struct hermit_pool *pool;
	unsigned int done = 0, nr;
	bool local = false;
	int ret = 0;

	if (io->folio_order > PMD_ORDER)
		return -ERANGE;
	nr = 1U << io->folio_order;
	rcu_read_lock();
	pool = rcu_dereference(hermit_pool);
	while (done < nr) {
		swp_entry_t e = hermit_entry_offset(io->entry, done);
		struct hermit_remote_cluster *c = hermit_lookup(hermit_cluster_key(e));
		unsigned int len = min(nr - done, HERMIT_CLUSTER_PAGES - hermit_slot(e));

		if (!c) {
			if (mode != HERMIT_SWAPIN || (done && !local)) {
				ret = -ESTALE;
				break;
			}
			local = true;
		} else {
			spin_lock(&c->lock);
			ret = hermit_io_offset_locked(io, mode, c, pool, done,
						     len, nr, &local);
			spin_unlock(&c->lock);
			if (ret)
				break;
		}
		done += len;
	}
	rcu_read_unlock();
	return ret;
}

static int hermit_io_offset(struct hermit_io *io, bool write)
{
	return hermit_lookup_range(io, write ? HERMIT_WRITE : HERMIT_READ);
}

int hermit_backend_offset(swp_entry_t entry, unsigned long *offset)
{
	struct hermit_io io = { .entry = entry };
	int ret = hermit_io_offset(&io, false);

	if (!ret)
		*offset = io.remote_offset;
	return ret;
}
EXPORT_SYMBOL_GPL(hermit_backend_offset);

bool hermit_backend_range_remote(swp_entry_t entry, unsigned int order)
{
	struct hermit_io io = { .entry = entry, .folio_order = order };

	return !hermit_lookup_range(&io, HERMIT_OWNERSHIP);
}
EXPORT_SYMBOL_GPL(hermit_backend_range_remote);

bool hermit_backend_readable_extent(swp_entry_t entry, unsigned int order)
{
	struct hermit_io io = { .entry = entry, .folio_order = order };

	return !hermit_lookup_range(&io, HERMIT_READ);
}

bool hermit_backend_swapin_extent(swp_entry_t entry, unsigned int order)
{
	struct hermit_io io = { .entry = entry, .folio_order = order };

	return !hermit_lookup_range(&io, HERMIT_SWAPIN);
}

void hermit_backend_account(unsigned int order, bool store, bool fallback,
			    int error)
{
	if (order > PMD_ORDER)
		return;
	if (fallback)
		atomic_long_inc(&hermit_order_fallbacks[order]);
	if (error)
		atomic_long_inc(&hermit_order_errors[order]);
	else if (store)
		atomic_long_inc(&hermit_order_stores[order]);
	else
		atomic_long_inc(&hermit_order_loads[order]);
}
EXPORT_SYMBOL_GPL(hermit_backend_account);

static int hermit_order_mask_get(void *data, u64 *value)
{
	*value = READ_ONCE(hermit_remote_order_mask);
	return 0;
}

static int hermit_order_mask_set(void *data, u64 value)
{
	if (!(value & BIT(0)) || value & ~HERMIT_LARGE_ORDER_MASK)
		return -EINVAL;
	WRITE_ONCE(hermit_remote_order_mask, (unsigned long)value);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(hermit_order_mask_fops, hermit_order_mask_get,
			 hermit_order_mask_set, "0x%llx\n");

static int hermit_effective_mask_get(void *data, u64 *value)
{
	*value = hermit_backend_effective_order_mask();
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(hermit_effective_mask_fops,
			 hermit_effective_mask_get, NULL, "0x%llx\n");

static int hermit_order_stats_show(struct seq_file *m, void *unused)
{
	unsigned int order;

	seq_puts(m, "order size_bytes stores loads fallback_4k errors\n");
	for (order = 0; order <= PMD_ORDER; order++) {
		if (order == 1)
			continue;
		seq_printf(m, "%u %lu %ld %ld %ld %ld\n", order,
			   PAGE_SIZE << order,
			   atomic_long_read(&hermit_order_stores[order]),
			   atomic_long_read(&hermit_order_loads[order]),
			   atomic_long_read(&hermit_order_fallbacks[order]),
			   atomic_long_read(&hermit_order_errors[order]));
	}
	return 0;
}

static int hermit_order_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, hermit_order_stats_show, inode->i_private);
}

static const struct file_operations hermit_order_stats_fops = {
	.owner = THIS_MODULE,
	.open = hermit_order_stats_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

#if defined(CONFIG_MEMCG) && defined(CONFIG_THP_SWAP)
bool retain_mthp_swapcache __read_mostly;
static u32 retain_high = 80, retain_low = 70;
static bool retain_paused;
static DEFINE_SPINLOCK(retain_lock);
static atomic_long_t retain_events[RETAIN_EVENTS];

void hermit_retain_count(enum retain_event event)
{
	atomic_long_inc(&retain_events[event]);
}

/* Shards already publish their free counters. Sampling them on admission
 * avoids adding a shared atomic to the allocator when B1 is disabled.
 */
static unsigned long hermit_backend_pool_usage(unsigned long *capacity)
{
	struct hermit_pool *pool;
	unsigned long pages = 0, free = 0, i;

	rcu_read_lock();
	pool = rcu_dereference(hermit_pool);
	if (pool) {
		for (i = 0; i < pool->nr_shards; i++) {
			pages += pool->shards[i].pages;
			free += READ_ONCE(pool->shards[i].free_pages);
		}
	}
	rcu_read_unlock();
	*capacity = pages;
	return pages - free;
}

static bool retain_pool_admit(unsigned long used, unsigned long capacity,
			      u32 low, u32 high, bool paused)
{
	if (!capacity)
		return false;
	if (!used)
		return true;
	return paused ? used * 100 < capacity * low : used * 100 <= capacity * high;
}

bool hermit_retain_admit(struct folio *folio)
{
	unsigned long used, capacity;
	bool admit;

	if (mem_cgroup_swap_full(folio))
		return false;
	used = hermit_backend_pool_usage(&capacity);
	spin_lock(&retain_lock);
	admit = retain_pool_admit(used, capacity, retain_low, retain_high, retain_paused);
	retain_paused = !admit;
	spin_unlock(&retain_lock);
	return admit;
}

static int retain_threshold_set(void *data, u64 value)
{
	u32 *field = data;
	int ret = 0;

	spin_lock(&retain_lock);
	if (value > 100 || (field == &retain_low ? value >= retain_high : value <= retain_low))
		ret = -EINVAL;
	else
		WRITE_ONCE(*field, value);
	spin_unlock(&retain_lock);
	return ret;
}

static int retain_threshold_get(void *data, u64 *value)
{
	*value = READ_ONCE(*(u32 *)data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(retain_threshold_fops, retain_threshold_get, retain_threshold_set, "%llu\n");

static int retain_mthp_stats_show(struct seq_file *m, void *unused)
{
	static const char * const names[] = {
		"attempts", "published", "cache_hits", "fallback_non_excl",
		"fallback_watermark", "fallback_revalidate", "clean_evicts", "dirty_evicts",
	};
	unsigned long used, capacity;
	int i;

	static_assert(ARRAY_SIZE(names) == RETAIN_EVENTS);
	for (i = 0; i < ARRAY_SIZE(names); i++)
		seq_printf(m, "%s %ld\n", names[i], atomic_long_read(&retain_events[i]));
	used = hermit_backend_pool_usage(&capacity);
	seq_printf(m, "pool_used_pages %lu\npool_capacity_pages %lu\n", used, capacity);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(retain_mthp_stats);

void hermit_retain_init(struct dentry *root)
{
	debugfs_create_bool("retain_mthp_swapcache", 0600, root, &retain_mthp_swapcache);
	debugfs_create_file("retain_mthp_stats", 0400, root, NULL, &retain_mthp_stats_fops);
	debugfs_create_file("retain_mthp_high_pct", 0600, root, &retain_high, &retain_threshold_fops);
	debugfs_create_file("retain_mthp_low_pct", 0600, root, &retain_low, &retain_threshold_fops);
}
#endif

int hermit_backend_debugfs_init(struct dentry *root)
{
	hermit_retain_init(root);
	hermit_coalesce_init(root);
	hermit_va_debugfs_init(root);
	debugfs_create_file("remote_order_mask", 0600, root, NULL,
			    &hermit_order_mask_fops);
	debugfs_create_file("effective_order_mask", 0400, root, NULL,
			    &hermit_effective_mask_fops);
	debugfs_create_file("order_stats", 0400, root, NULL,
			    &hermit_order_stats_fops);
	return 0;
}
