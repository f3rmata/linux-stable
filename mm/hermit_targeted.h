/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_HERMIT_TARGETED_H
#define MM_HERMIT_TARGETED_H

#if defined(CONFIG_HERMIT) && defined(CONFIG_X86_64) && defined(CONFIG_THP_SWAP) && defined(CONFIG_MEMCG)
extern unsigned int targeted_mode;
static inline bool targeted_enabled(void)
{
	return READ_ONCE(targeted_mode);
}
void targeted_offer(struct mm_struct *mm, unsigned long addr);
void targeted_init(struct dentry *root);
#else
static inline bool targeted_enabled(void) { return false; }
static inline void targeted_offer(struct mm_struct *mm, unsigned long addr) {}
static inline void targeted_init(struct dentry *root) {}
#endif
#endif
