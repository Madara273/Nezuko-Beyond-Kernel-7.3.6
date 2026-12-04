// SPDX-License-Identifier: GPL-2.0-only
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/oplus_procfs.h>

static DEFINE_MUTEX(oplus_proc_lock);
static struct proc_dir_entry *oplus_proc_dirs[OPLUS_PROC_DIR_COUNT];
static const char * const oplus_proc_names[OPLUS_PROC_DIR_COUNT] = {
	[OPLUS_PROC_MEM] = "oplus_mem",
	[OPLUS_PROC_TASK_INFO] = "task_info",
	[OPLUS_PROC_BCL_STAT] = "bcl_stat",
};

struct proc_dir_entry *oplus_proc_get_dir(enum oplus_proc_dir dir)
{
	struct proc_dir_entry *entry;

	if ((unsigned int)dir >= OPLUS_PROC_DIR_COUNT)
		return NULL;

	mutex_lock(&oplus_proc_lock);
	entry = oplus_proc_dirs[dir];
	if (!entry) {
		entry = proc_mkdir(oplus_proc_names[dir], NULL);
		oplus_proc_dirs[dir] = entry;
	}
	mutex_unlock(&oplus_proc_lock);

	return entry;
}
EXPORT_SYMBOL_GPL(oplus_proc_get_dir);
