// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>

#include "oplus_dns_optimizer.h"

static int __init oplus_dns_optimizer_init(void)
{
	int ret;

	ret = oplus_dns_race_init();
	if (ret < 0)
		pr_info("oplus_dns_race_init failed, ret =% d\n", ret);
	ret = oplus_dns_reserve_init();
	if (ret < 0)
		pr_info("oplus_dns_reserve_init failed, ret =%d\n", ret);
	ret = oplus_dns_rtx_init();
	if (ret < 0)
		pr_info("oplus_dns_rtx_init failed, ret =% d\n", ret);
	ret = oplus_dns_fast_retransmit_init();
	if (ret < 0)
		pr_info("oplus_dns_fast_retransmit_init failed, ret =% d\n", ret);
	pr_info("init oplus dns module successfully.\n");
	return 0;
}

static void __exit oplus_dns_optimizer_exit(void)
{
	oplus_dns_race_exit();
	oplus_dns_reserve_exit();
	oplus_dns_rtx_exit();
	oplus_dns_fast_retransmit_exit();
}

module_init(oplus_dns_optimizer_init);
module_exit(oplus_dns_optimizer_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("oplus_dns_optimizer");
