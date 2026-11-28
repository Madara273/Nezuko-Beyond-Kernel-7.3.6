/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_SCHED_CASS_H
#define _LINUX_SCHED_CASS_H

#include <linux/types.h>

struct task_struct;
struct cpumask;

/* Callback and load snapshot are borrowed only for the duration of selection. */
struct sched_cass_load {
	unsigned long task_util;
	unsigned long current_util;
	unsigned long (*cpu_util)(int cpu);
};

#ifdef CONFIG_SCHED_CASS
int sched_cass_select_cpu(struct task_struct *p, const struct cpumask *allowed,
			 int prev_cpu, bool sync, bool rt,
			 const struct sched_cass_load *load);
#endif
#endif
