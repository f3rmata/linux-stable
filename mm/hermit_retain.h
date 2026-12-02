/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MM_HERMIT_RETAIN_H
#define _MM_HERMIT_RETAIN_H

enum retain_event {
	RETAIN_ATTEMPTS, RETAIN_PUBLISHED, RETAIN_CACHE_HITS,
	RETAIN_NON_EXCL, RETAIN_WATERMARK, RETAIN_REVALIDATE,
	RETAIN_CLEAN_EVICTS, RETAIN_DIRTY_EVICTS, RETAIN_EVENTS
};

#if defined(CONFIG_HERMIT) && defined(CONFIG_MEMCG) && defined(CONFIG_THP_SWAP)
extern bool retain_mthp_swapcache;
void hermit_retain_count(enum retain_event event);
bool hermit_retain_admit(struct folio *folio);
void hermit_retain_init(struct dentry *root);

/* Both are head-only flags. On the first tail they track the lifetime
 * of the published swapcache folio, independently of PTE sampling.
 */
#define PG_hermit_retained PG_private_2
#define PG_hermit_rewritten PG_unevictable
static_assert(!(PAGE_FLAGS_SECOND & (BIT(PG_hermit_retained) |
				    BIT(PG_hermit_rewritten))));

static inline bool hermit_retained(struct folio *folio)
{
	return folio_test_large(folio) && folio_test_swapcache(folio) &&
	       folio_test_anon(folio) &&
	       test_bit(PG_hermit_retained, &folio_page(folio, 1)->flags.f);
}

static inline void hermit_retain_publish(struct folio *folio)
{
	set_bit(PG_hermit_retained, &folio_page(folio, 1)->flags.f);
	hermit_retain_count(RETAIN_PUBLISHED);
}

static inline void hermit_retain_writeout(struct folio *folio)
{
	if (hermit_retained(folio))
		set_bit(PG_hermit_rewritten, &folio_page(folio, 1)->flags.f);
}

static inline void hermit_retain_drop(struct folio *folio, bool reclaimed)
{
	unsigned long *flags;
	bool rewritten;

	if (!hermit_retained(folio))
		return;
	flags = &folio_page(folio, 1)->flags.f;
	clear_bit(PG_hermit_retained, flags);
	rewritten = test_and_clear_bit(PG_hermit_rewritten, flags);
	if (reclaimed)
		hermit_retain_count(rewritten ? RETAIN_DIRTY_EVICTS : RETAIN_CLEAN_EVICTS);
}

static inline void hermit_retain_migrate(struct folio *old, struct folio *new)
{
	if (hermit_retained(old)) {
		set_bit(PG_hermit_retained, &folio_page(new, 1)->flags.f);
		if (test_bit(PG_hermit_rewritten, &folio_page(old, 1)->flags.f))
			set_bit(PG_hermit_rewritten, &folio_page(new, 1)->flags.f);
		hermit_retain_drop(old, false);
	}
}
#else
static inline bool hermit_retained(struct folio *folio) { return false; }
static inline void hermit_retain_count(enum retain_event event) {}
static inline void hermit_retain_publish(struct folio *folio) {}
static inline void hermit_retain_writeout(struct folio *folio) {}
static inline void hermit_retain_drop(struct folio *folio, bool reclaimed) {}
static inline void hermit_retain_migrate(struct folio *old, struct folio *new) {}
static inline void hermit_retain_init(struct dentry *root) {}
#endif
#endif
