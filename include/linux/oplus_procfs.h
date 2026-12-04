/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OPLUS_PROCFS_H
#define _LINUX_OPLUS_PROCFS_H

#include <linux/proc_fs.h>

enum oplus_proc_dir {
	OPLUS_PROC_MEM,
	OPLUS_PROC_TASK_INFO,
	OPLUS_PROC_BCL_STAT,
	OPLUS_PROC_DIR_COUNT,
};

/* Shared parents live for the kernel lifetime; callers own only their children. */
#ifdef CONFIG_PROC_FS
struct proc_dir_entry *oplus_proc_get_dir(enum oplus_proc_dir dir);
#else
static inline struct proc_dir_entry *oplus_proc_get_dir(enum oplus_proc_dir dir)
{
	return NULL;
}
#endif

#endif /* _LINUX_OPLUS_PROCFS_H */
