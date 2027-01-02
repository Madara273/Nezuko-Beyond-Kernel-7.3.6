// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/kthread.h>
#include <linux/of.h>
#include "x801/rsmc_x801.h"

#define RSMC_COMPATIBLE	"cetc,rsmc"

static bool rsmc_enable_detect(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, RSMC_COMPATIBLE);

	if (!np) {
		rsmc_info("no cetc_rsmc");
		return false;
	}
	if (!of_find_property(np, "rsmc_enable_x801", NULL)) {
		rsmc_info("rsmc_disable");
		return false;
	}
	rsmc_info("rsmc_enable_x801");
	if (rsmc_start_x801())
		return false;
	rsmc_info("rsmc_enable_x801 success");
	return true;
}

static int rsmc_init_thread(void *data)
{
	rsmc_info("enter");
	if (!rsmc_enable_detect()) {
		rsmc_info("not support rsmc");
		return -EINVAL;
	}
	return 0;
}

static int __init rsmc_init(void)
{
	struct task_struct *t = kthread_run(rsmc_init_thread, NULL, "rsmc_init_thread");

	if (IS_ERR(t)) {
		rsmc_info("failed to create thread");
		return -EINVAL;
	}
	return 0;
}

static void __exit rsmc_exit(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, RSMC_COMPATIBLE);

	rsmc_info("enter");
	if (!np) {
		rsmc_info("not support rsmc");
		return;
	}
	if (of_find_property(np, "rsmc_enable_x801", NULL)) {
		rsmc_info("x801 exit");
		rsmc_stop_x801();
	}
}

module_init(rsmc_init);
module_exit(rsmc_exit);
MODULE_DESCRIPTION("OPLUS RSMC satellite communication driver");
MODULE_LICENSE("GPL");
