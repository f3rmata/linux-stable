/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM hermit_mthp

#if !defined(_TRACE_HERMIT_MTHP_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_HERMIT_MTHP_H

#include <linux/sched.h>
#include <linux/tracepoint.h>

#define HERMIT_MTHP_SCAN_RESULT_LEN 24

TRACE_EVENT(hermit_mthp_scan,
	TP_PROTO(struct mm_struct *mm, unsigned long addr, unsigned int order,
		 const char *result),
	TP_ARGS(mm, addr, order, result),
	TP_STRUCT__entry(
		__field(pid_t, owner)
		__field(unsigned long, addr)
		__field(unsigned int, order)
		__array(char, result, HERMIT_MTHP_SCAN_RESULT_LEN)
	),
	TP_fast_assign(
		struct task_struct *owner;

		rcu_read_lock();
		owner = rcu_dereference(mm->owner);
		__entry->owner = owner ? task_tgid_nr(owner) : 0;
		rcu_read_unlock();
		__entry->addr = addr;
		__entry->order = order;
		strscpy_pad(__entry->result, result);
	),
	TP_printk("owner=%d addr=%lx order=%u result=%s", __entry->owner,
		  __entry->addr, __entry->order, __entry->result)
);

#endif

#include <trace/define_trace.h>
