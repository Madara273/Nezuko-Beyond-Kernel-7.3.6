// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include "dpi/recovered_apps.h"
#include "dpi/dpi_packet_extensions.h"

extern int comm_netlink_module_init(void);
extern void comm_netlink_module_exit(void);
extern int oplus_dpi_module_init(void);
extern void oplus_dpi_module_fini(void);
extern int cls_dpi_mod_init(void);
extern void cls_dpi_mod_exit(void);
extern int tmgp_sgame_init(void);
extern void tmgp_sgame_fini(void);
extern int log_stream_init(void);
extern void log_stream_fini(void);

static int __init data_modules_init(void)
{
 int ret = comm_netlink_module_init();
 if (ret) return ret;
 ret = oplus_dpi_module_init();
 if (ret) goto netlink;
 ret = cls_dpi_mod_init();
 if (ret) goto dpi;
 ret = tmgp_sgame_init();
 if (ret) goto cls;
 ret = log_stream_init();
 if (ret) goto game;
 ret = recovered_dpi_apps_init();
 if (ret) goto log;
 ret = dpi_packet_extensions_init();
 if (ret) goto apps;
 return 0;
apps:
 recovered_dpi_apps_fini();
log:
 log_stream_fini();
game:
 tmgp_sgame_fini();
cls:
 cls_dpi_mod_exit();
dpi:
 oplus_dpi_module_fini();
netlink:
 comm_netlink_module_exit();
 return ret;
}

static void __exit data_modules_exit(void)
{
 dpi_packet_extensions_fini();
 recovered_dpi_apps_fini();
 log_stream_fini();
 tmgp_sgame_fini();
 cls_dpi_mod_exit();
 oplus_dpi_module_fini();
 comm_netlink_module_exit();
}
module_init(data_modules_init);
module_exit(data_modules_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Oplus network data and DPI services");
