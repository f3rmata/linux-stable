/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MM_HERMIT_COALESCE_H
#define MM_HERMIT_COALESCE_H
#if defined(CONFIG_HERMIT) && defined(CONFIG_X86_64) && defined(CONFIG_THP_SWAP) && defined(CONFIG_MEMCG)
int hermit_coalesce(struct vm_fault *vmf, struct swap_info_struct *si,
		    wait_queue_head_t *wait, bool stream_admitted, unsigned int stream_max_order);
void hermit_coalesce_init(struct dentry *root);
#else
static inline int hermit_coalesce(struct vm_fault *vmf, struct swap_info_struct *si,
				  wait_queue_head_t *wait, bool stream_admitted,
				  unsigned int stream_max_order) { return 0; }
static inline void hermit_coalesce_init(struct dentry *root) {}
#endif
#endif
