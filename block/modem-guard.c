// SPDX-License-Identifier: GPL-2.0-only
/*
 * Keep root processes from overwriting the partitions of the modem.
 *
 * The idea comes from Baseband Guard, which allows writes only to a list of
 * known partitions: https://github.com/vc-teahouse/Baseband-guard
 *
 * This guard covers nothing but the modem. It refuses to open these
 * partitions, and the disks that contain them, for writing. The rule applies
 * to the processes in the domain of KernelSU. The services of the system, like
 * rmt_storage and update_engine, have to write there and are left alone.
 *
 * It is off by default. Switch it with the sysctl kernel.modem_guard.
 */
#include <linux/blkdev.h>
#include <linux/cred.h>
#include <linux/security.h>
#include <linux/string.h>
#include <linux/sysctl.h>

#include "blk.h"

#define MODEM_GUARD_CONTEXT	"u:r:ksu:s0"

static int modem_guard __read_mostly;

/* Names without the suffix of the slot */
static const char * const modem_partitions[] = {
	"modem",		/* firmware */
	"modemst1",		/* NV data and its copies */
	"modemst2",
	"fsg",
	"fsc",
	"mdmddr",
	"mdm1m9kefs1",
	"mdm1m9kefs2",
	"mdm1m9kefs3",
	"mdm1m9kefsc",
	"mdm1oemnvbktmp",
	"oplusstanvbk",		/* NV backups of OPLUS */
	"oplusdycnvbk",
	"mdm_oem_stanvbk",
	"mdm_oem_dycnvbk",
};

static bool is_modem_partition(struct block_device *bdev)
{
	const char *name;
	size_t len;
	int i;

	if (!bdev->bd_meta_info)
		return false;

	name = (const char *)bdev->bd_meta_info->volname;
	len = strnlen(name, PARTITION_META_INFO_VOLNAMELTH);
	if (len > 2 && name[len - 2] == '_' &&
	    (name[len - 1] == 'a' || name[len - 1] == 'b'))
		len -= 2;

	for (i = 0; i < ARRAY_SIZE(modem_partitions); i++)
		if (strlen(modem_partitions[i]) == len &&
		    !strncasecmp(name, modem_partitions[i], len))
			return true;

	return false;
}

static bool covers_modem(struct block_device *bdev)
{
	struct block_device *part;
	unsigned long idx;

	if (bdev_is_partition(bdev))
		return is_modem_partition(bdev);

	guard(rcu)();
	xa_for_each_start(&bdev->bd_disk->part_tbl, idx, part, 1)
		if (is_modem_partition(part))
			return true;

	return false;
}

static bool current_is_ksu(void)
{
	u32 ksu, secid;

	if (security_secctx_to_secid(MODEM_GUARD_CONTEXT,
				     strlen(MODEM_GUARD_CONTEXT), &ksu))
		return false;

	security_cred_getsecid(current_cred(), &secid);
	return secid == ksu;
}

int blk_modem_guard(struct block_device *bdev, blk_mode_t mode)
{
	if (likely(!READ_ONCE(modem_guard)) || !(mode & BLK_OPEN_WRITE))
		return 0;

	if (!covers_modem(bdev) || !current_is_ksu())
		return 0;

	pr_warn_ratelimited("modem_guard: %s (%d) may not write to %pg\n",
			    current->comm, task_pid_nr(current), bdev);
	return -EPERM;
}

static const struct ctl_table modem_guard_sysctls[] = {
	{
		.procname	= "modem_guard",
		.data		= &modem_guard,
		.maxlen		= sizeof(int),
		.mode		= 0600,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
};

static int __init modem_guard_init(void)
{
	register_sysctl_init("kernel", modem_guard_sysctls);
	return 0;
}
late_initcall(modem_guard_init);
