/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_HERMIT_TARGETED_H
#define MM_HERMIT_TARGETED_H
enum targeted_source { TARGET_FAULT = 1, TARGET_PEBS = 2 };

#if defined(CONFIG_HERMIT) && defined(CONFIG_X86_64) && defined(CONFIG_THP_SWAP) && defined(CONFIG_MEMCG)
extern unsigned int targeted_mode, targeted_min_subpages;
static inline unsigned int targeted_threshold(void) { return READ_ONCE(targeted_min_subpages); }
static inline bool targeted_enabled(enum targeted_source source)
{
	return READ_ONCE(targeted_mode) & source;
}
void targeted_offer(struct mm_struct *mm, unsigned long addr, enum targeted_source source);
void targeted_init(struct dentry *root);
#else
static inline unsigned int targeted_threshold(void) { return 1; }
static inline bool targeted_enabled(enum targeted_source source) { return false; }
static inline void targeted_offer(struct mm_struct *mm, unsigned long addr,
				  enum targeted_source source) {}
static inline void targeted_init(struct dentry *root) {}
#endif
#endif
