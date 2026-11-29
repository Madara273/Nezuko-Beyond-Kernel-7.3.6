// SPDX-License-Identifier: GPL-2.0
#include "rsmc_x801.h"

int rsmc_start_x801(void)
{
	rsmc_info("enter");
	if (rsmc_init_x801())
		return -EINVAL;
	rsmc_info("enable success!");
	return 0;
}

void rsmc_stop_x801(void)
{
	rsmc_info("enter");
	rsmc_exit_x801();
}
