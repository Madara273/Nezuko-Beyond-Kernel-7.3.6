/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/module.h>

extern int linkpower_netlink_init(void);
extern void linkpower_netlink_fini(void);
extern int data_wakeup_hook_init(void);
extern void data_wakeup_hook_fini(void);
extern int audio_stream_control_init(void);
extern void audio_stream_control_fini(void);
extern int force_proxy_init(void);
extern void force_proxy_fini(void);
extern int system_state_monitor_init(void);
extern void system_state_monitor_fini(void);
extern int sk_pid_hook_init(void);
extern void sk_pid_hook_fini(void);

#if defined MTK_PLATFORM
#if defined MTK_CCCI_DEVICES
extern int hba_proxy_mtk_init(void);
extern void hba_proxy_mtk_fini(void);
#endif
extern int ccci_wakeup_hook_init(void);
extern void ccci_wakeup_hook_fini(void);
#elif defined QCOM_PLATFORM
extern int hba_proxy_qcom_init(void);
extern void hba_proxy_qcom_fini(void);
extern int qrtr_hook_init(void);
extern void qrtr_hook_fini(void);
#endif

/**
 * @brief      Initialize linkpower module.
 *
 * @return     0 if successful, negative otherwise.
 */
static int __init linkpower_main_init(void)
{
	int ret = 0;

	ret = linkpower_netlink_init();
	if (ret < 0) {
		printk("[linkpower_main] module failed to init netlink.\n");
		return ret;
	}
	ret = sk_pid_hook_init();
	if (ret < 0) {
		printk("[linkpower_main] module failed to init sk_pid_hook.\n");
		linkpower_netlink_fini();
		return ret;
	}
	ret = data_wakeup_hook_init();
	if (ret)
		goto fail_pid;
	ret = force_proxy_init();
	if (ret)
		goto fail_wakeup;
	ret = audio_stream_control_init();
	if (ret)
		goto fail_force;
	ret = system_state_monitor_init();
	if (ret)
		goto fail_audio;
	printk("[linkpower_main] generic module init successfully!");
#if defined MTK_PLATFORM
#if defined MTK_CCCI_DEVICES
	ret = hba_proxy_mtk_init();
	if (ret < 0) {
		printk("[linkpower_main] module failed to init hba_proxy_mtk.\n");
		goto fail_monitor;
	}
#endif
	ret = ccci_wakeup_hook_init();
	if (ret < 0) {
		printk("[linkpower_main] module failed to init ccci_wakeup_hook.\n");
		linkpower_netlink_fini();
		sk_pid_hook_fini();
#if defined MTK_CCCI_DEVICES
		hba_proxy_mtk_fini();
#endif
		return ret;
	}
	printk("[linkpower_main] mtk module init successfully!");
#elif defined QCOM_PLATFORM
	ret = hba_proxy_qcom_init();
	if (ret < 0) {
		printk("[linkpower_main] module failed to init hba_proxy_qcom.\n");
		goto fail_monitor;
	}
	ret = qrtr_hook_init();
	if (ret < 0) {
		printk("[linkpower_main] module failed to init hba_proxy_qcom.\n");
		hba_proxy_qcom_fini();
		goto fail_monitor;
	}
	printk("[linkpower_main] qcom module init successfully!");
#endif

	printk("[linkpower_main] all module init successfully!");
	return 0;
 fail_monitor:
	system_state_monitor_fini();
 fail_audio:
	audio_stream_control_fini();
 fail_force:
	force_proxy_fini();
 fail_wakeup:
	data_wakeup_hook_fini();
 fail_pid:
	sk_pid_hook_fini();
	linkpower_netlink_fini();
	return ret;
}

/**
 * @brief      Uninstall linkpower module.
 */
static void __exit linkpower_main_fini(void)
{
	system_state_monitor_fini();
	audio_stream_control_fini();
	force_proxy_fini();
	data_wakeup_hook_fini();
	linkpower_netlink_fini();
	sk_pid_hook_fini();
	printk("[linkpower_main] generic module fini successfully!");
#if defined MTK_PLATFORM
#if defined MTK_CCCI_DEVICES
	hba_proxy_mtk_fini();
#endif
	ccci_wakeup_hook_fini();
	printk("[linkpower_main] mtk module fini successfully!");
#elif defined QCOM_PLATFORM
	hba_proxy_qcom_fini();
	qrtr_hook_fini();
	printk("[linkpower_main] qcom module fini successfully!");
#endif
	printk("[linkpower_main] all module fini successfully!");
}

module_init(linkpower_main_init);
module_exit(linkpower_main_fini);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Aska");
MODULE_VERSION("1:1.0");
MODULE_DESCRIPTION("OPLUS linkpower module");
