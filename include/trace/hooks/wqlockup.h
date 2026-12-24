/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM wqlockup
#define TRACE_INCLUDE_PATH trace/hooks

#if !defined(_TRACE_HOOK_WQLOCKUP_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_HOOK_WQLOCKUP_H
#include <trace/hooks/vendor_hooks.h>
/*
 * Following tracepoints are not exported in tracefs and provide a
 * mechanism for vendor modules to hook and extend functionality
 */
struct cpumask;
struct task_struct;
struct workqueue_attrs;
struct workqueue_struct;

DECLARE_HOOK(android_vh_wq_lockup_pool,
	TP_PROTO(int cpu, const struct cpumask *cpumask, unsigned long pool_ts),
	TP_ARGS(cpu, cpumask, pool_ts));

DECLARE_RESTRICTED_HOOK(android_rvh_alloc_workqueue,
	TP_PROTO(struct workqueue_struct *wq, unsigned int *flags, int *max_active),
	TP_ARGS(wq, flags, max_active), 1);

DECLARE_RESTRICTED_HOOK(android_rvh_create_worker,
	TP_PROTO(struct task_struct *p, struct workqueue_attrs *attrs),
	TP_ARGS(p, attrs), 1);

DECLARE_RESTRICTED_HOOK(android_rvh_alloc_and_link_pwqs,
	TP_PROTO(struct workqueue_struct *wq, int *ret, bool *skip),
	TP_ARGS(wq, ret, skip), 1);

#endif /* _TRACE_HOOK_WQLOCKUP_H */
/* This part must be outside protection */
#include <trace/define_trace.h>
