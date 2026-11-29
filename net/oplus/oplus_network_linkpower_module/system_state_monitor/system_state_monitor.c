#include "system_state_monitor.h"
// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/workqueue.h>
#include <linux/soc/qcom/panel_event_notifier.h>

extern void sk_pid_hook_dsc_block_dns(int block, int uid);
static int display_off;
static int firewall[5];
static void *primary_cookie, *secondary_cookie;
static bool netdev_initialized;

bool system_state_monitor_is_display_off(void)
{
	return READ_ONCE(display_off) == 1;
}
EXPORT_SYMBOL(system_state_monitor_is_display_off);

bool is_allow_firewall(enum firewall_type type)
{
	return type >= 1 && type <= ARRAY_SIZE(firewall) &&
		READ_ONCE(firewall[type - 1]) == 1;
}
EXPORT_SYMBOL(is_allow_firewall);

int enable_firewall(enum firewall_type type)
{
	if (type < 1 || type > ARRAY_SIZE(firewall))
		return -EINVAL;
	WRITE_ONCE(firewall[type - 1], 1);
	return 0;
}
EXPORT_SYMBOL(enable_firewall);

static void bright_fb_notifier_callback(enum panel_event_notifier_tag tag,
		struct panel_event_notification *notification, void *data)
{
	if (!notification || notification->notif_data.early_trigger)
		return;
	if (notification->notif_type == DRM_PANEL_EVENT_UNBLANK) {
		if (!READ_ONCE(display_off))
			return;
		WRITE_ONCE(display_off, 0);
		WRITE_ONCE(firewall[0], 0);
		WRITE_ONCE(firewall[3], 0);
	} else if (notification->notif_type == DRM_PANEL_EVENT_BLANK) {
		if (READ_ONCE(display_off))
			return;
		WRITE_ONCE(display_off, 1);
		WRITE_ONCE(firewall[2], 0);
		WRITE_ONCE(firewall[4], 0);
	} else {
		return;
	}
	sk_pid_hook_dsc_block_dns(0, 0);
}

static int netdev_event_handler(struct notifier_block *nb, unsigned long event,
		void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	bool cellular;

	if (!dev)
		return NOTIFY_DONE;
	cellular = !strncmp(dev->name, "rmnet_data", 10) ||
		!strncmp(dev->name, "ccmni", 5);
	if ((event == NETDEV_DOWN || event == NETDEV_UNREGISTER) && cellular &&
		(firewall[1] || firewall[2] || firewall[3] || firewall[4])) {
		WRITE_ONCE(firewall[1], 0);
		WRITE_ONCE(firewall[2], 0);
		WRITE_ONCE(firewall[3], 0);
		WRITE_ONCE(firewall[4], 0);
		sk_pid_hook_dsc_block_dns(0, 0);
	}
	if (READ_ONCE(firewall[1]) && event == NETDEV_CHANGE &&
		!strncmp(dev->name, "wlan0", 5) && !netif_carrier_ok(dev))
		WRITE_ONCE(firewall[1], 0);
	return NOTIFY_DONE;
}
static struct notifier_block netdev_notifier = {
	.notifier_call = netdev_event_handler,
};

static struct drm_panel *find_panel(const char *property)
{
	struct device_node *display, *panel;
	struct drm_panel *result = ERR_PTR(-ENODEV);
	int i, count;

	display = of_find_node_by_name(NULL, "oplus,dsi-display-dev");
	if (!display)
		return result;
	count = of_count_phandle_with_args(display, property, NULL);
	for (i = 0; i < count; i++) {
		panel = of_parse_phandle(display, property, i);
		result = of_drm_find_panel(panel);
		of_node_put(panel);
		if (!IS_ERR_OR_NULL(result))
			break;
	}
	of_node_put(display);
	return result;
}

static void delayed_init_work_func(struct work_struct *work)
{
	struct drm_panel *panel;
	struct device_node *node;
	bool folding = false;

	if (!primary_cookie) {
		panel = find_panel("oplus,dsi-panel-primary");
		if (!IS_ERR_OR_NULL(panel)) {
			primary_cookie = panel_event_notifier_register(
				PANEL_EVENT_NOTIFICATION_PRIMARY,
				PANEL_EVENT_NOTIFIER_CLIENT_PRIMARY_LINKPOWER,
				panel, bright_fb_notifier_callback, NULL);
			if (IS_ERR(primary_cookie))
				primary_cookie = NULL;
		}
		if (primary_cookie) {
			node = of_find_node_by_name(NULL, "ssc_interactive");
			if (node) {
				folding = of_property_read_bool(node, "is-folding-device");
				of_node_put(node);
			}
			if (folding) {
				panel = find_panel("oplus,dsi-panel-secondary");
				if (!IS_ERR_OR_NULL(panel))
					secondary_cookie = panel_event_notifier_register(
						PANEL_EVENT_NOTIFICATION_SECONDARY,
						PANEL_EVENT_NOTIFIER_CLIENT_SECONDARY_LINKPOWER,
						panel, bright_fb_notifier_callback, NULL);
				if (IS_ERR_OR_NULL(secondary_cookie)) {
					secondary_cookie = NULL;
					panel_event_notifier_unregister(primary_cookie);
					primary_cookie = NULL;
				}
			}
		}
	}
	if (!netdev_initialized && !register_netdevice_notifier(&netdev_notifier))
		netdev_initialized = true;
}
static DECLARE_DELAYED_WORK(delayed_init_work, delayed_init_work_func);

int system_state_monitor_init(void)
{
	queue_delayed_work(system_wq, &delayed_init_work, 2500);
	return 0;
}
EXPORT_SYMBOL(system_state_monitor_init);

void system_state_monitor_fini(void)
{
	cancel_delayed_work_sync(&delayed_init_work);
	if (primary_cookie)
		panel_event_notifier_unregister(primary_cookie);
	if (secondary_cookie)
		panel_event_notifier_unregister(secondary_cookie);
	primary_cookie = secondary_cookie = NULL;
	if (netdev_initialized)
		unregister_netdevice_notifier(&netdev_notifier);
	netdev_initialized = false;
}
EXPORT_SYMBOL(system_state_monitor_fini);
