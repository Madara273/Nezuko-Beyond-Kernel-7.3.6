// SPDX-License-Identifier: GPL-2.0-only

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/sysctl.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/udp.h>
#include <linux/icmpv6.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/dst.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/net_namespace.h>

#include "../include/oplus_network_data_module.h"
#include "oplus_dns_optimizer.h"

#define TAG			"oplus_dns_rtx"
#define RTX_REQ_CMD		703	/* payload case 0x37 */
#define RTX_EVENT		752	/* notify payload case 0x1d */
#define RTX_MAX_SKBS		20
#define RTX_STALE_JIFFIES	1000
#define RTX_REPORT_PERIOD	(3600 * HZ)

#define rtx_dbg(fmt, ...) \
	do { if (s_oplus_dns_rtx_debug) pr_info("[%s]:" fmt, TAG, ##__VA_ARGS__); } while (0)

static int s_oplus_dns_rtx_enable_flag;
static int s_oplus_dns_rtx_debug;
static u32 s_optimized_counts;
static struct ctl_table_header *oplus_dns_rtx_table_hrd;
static struct timer_list s_report_record_timer;
static struct work_struct s_report_work;

/* a cellular interface since it came up */
struct dev_info {
	int ifindex;
	bool rcv_flag;			/* has received a packet */
	u32 rtx_skb_num;
	unsigned long up_jiffies;
	struct list_head list;
	struct work_struct work;
	struct sk_buff *skbs[RTX_MAX_SKBS];
	char ifname[IFNAMSIZ];
};

static DEFINE_SPINLOCK(dev_info_lock);
static LIST_HEAD(dev_info_list);

static bool rtx_is_cellular(const struct net_device *dev)
{
	return !strncmp(dev->name, "rmnet_data", 10) || !strncmp(dev->name, "ccmni", 5);
}

static struct dev_info *find_dev_info(int ifindex)
{
	struct dev_info *d;

	list_for_each_entry(d, &dev_info_list, list)
		if (d->ifindex == ifindex)
			return d;
	return NULL;
}

/* called with dev_info_lock held */
static void dev_info_drop_skbs(struct dev_info *d)
{
	u32 i;

	for (i = 0; i < d->rtx_skb_num && i < RTX_MAX_SKBS; i++) {
		kfree_skb(d->skbs[i]);
		d->skbs[i] = NULL;
	}
	d->rtx_skb_num = 0;
}

/* first packet received: re-send the kept queries */
static void dns_rtx_work_func(struct work_struct *work)
{
	struct dev_info *d = container_of(work, struct dev_info, work), *it, *tmp;
	struct sk_buff *skbs[RTX_MAX_SKBS] = {};
	u32 n = 0, i;

	spin_lock_bh(&dev_info_lock);
	if (d->rcv_flag) {
		n = min_t(u32, d->rtx_skb_num, RTX_MAX_SKBS);
		memcpy(skbs, d->skbs, n * sizeof(*skbs));
		memset(d->skbs, 0, sizeof(d->skbs));
		d->rtx_skb_num = 0;
	}
	rtx_dbg("dev_tx:ifindex=%u,ifname=%s,rcv_flag=%u\n\n", d->ifindex, d->ifname, d->rcv_flag);
	spin_unlock_bh(&dev_info_lock);

	for (i = 0; i < n; i++)
		if (skbs[i])
			dev_queue_xmit(skbs[i]);
	if (n)
		s_optimized_counts++;

	/* forget interfaces that came up a while ago and stayed silent */
	spin_lock_bh(&dev_info_lock);
	list_for_each_entry_safe(it, tmp, &dev_info_list, list) {
		if (it == d || it->rcv_flag ||
		    !time_after(jiffies, it->up_jiffies + RTX_STALE_JIFFIES))
			continue;
		dev_info_drop_skbs(it);
		rtx_dbg("dev_free2:ifindex=%u,ifname=%s,rcv_flag=%u\n\n",
			it->ifindex, it->ifname, it->rcv_flag);
		list_del(&it->list);
		kfree(it);
	}
	spin_unlock_bh(&dev_info_lock);
}

/* ---- hooks ------------------------------------------------------------------ */

static unsigned int oplus_dns_query_rtx_check(void *priv, struct sk_buff *skb,
					      const struct nf_hook_state *state)
{
	struct dst_entry *dst = skb_dst(skb);
	struct net_device *dev;
	struct sk_buff *copy;
	struct dev_info *d;
	struct udphdr *uh;
	u8 proto;

	if (!s_oplus_dns_rtx_enable_flag || !dst || !dst->dev)
		return NF_ACCEPT;
	dev = dst->dev;
	if (skb->protocol == htons(ETH_P_IPV6))
		proto = ipv6_hdr(skb)->nexthdr;
	else if (skb->protocol == htons(ETH_P_IP))
		proto = ip_hdr(skb)->protocol;
	else
		return NF_ACCEPT;
	if (proto != IPPROTO_UDP)
		return NF_ACCEPT;
	uh = udp_hdr(skb);
	if (uh->dest != htons(53))
		return NF_ACCEPT;
	if (skb->protocol == htons(ETH_P_IP))
		rtx_dbg("skb=%p,src==%pI4,dst=%pI4,sport=%u,dport=%u\n\n", skb,
			&ip_hdr(skb)->saddr, &ip_hdr(skb)->daddr, ntohs(uh->source), 53);
	if (!rtx_is_cellular(dev))
		return NF_ACCEPT;

	spin_lock_bh(&dev_info_lock);
	d = find_dev_info(dev->ifindex);
	if (d && !d->rcv_flag && d->rtx_skb_num < RTX_MAX_SKBS) {
		copy = skb_copy(skb, GFP_ATOMIC);
		if (!copy) {
			rtx_dbg("skb_copy fail, ifname=%s, rtx_skb_num=%u\n", dev->name,
				d->rtx_skb_num);
		} else {
			nf_reset_ct(copy);
			nf_ct_set(copy, NULL, IP_CT_UNTRACKED);
			d->skbs[d->rtx_skb_num++] = copy;
			rtx_dbg("skb_copy success, ifname=%s,rtx_skb_num=%u,skb=%p,nskb=%p\n\n",
				dev->name, d->rtx_skb_num, skb, copy);
		}
	}
	spin_unlock_bh(&dev_info_lock);
	return NF_ACCEPT;
}

static unsigned int oplus_dns_response_input_check(void *priv, struct sk_buff *skb,
						   const struct nf_hook_state *state)
{
	struct net_device *dev = skb->dev;
	struct dev_info *d;

	if (!dev || !rtx_is_cellular(dev))
		return NF_ACCEPT;
	/* router solicitations/advertisements do not prove the link works */
	if (skb->protocol == htons(ETH_P_IPV6) && ipv6_hdr(skb)->nexthdr == IPPROTO_ICMPV6 &&
	    (icmp6_hdr(skb)->icmp6_type == NDISC_ROUTER_SOLICITATION ||
	     icmp6_hdr(skb)->icmp6_type == NDISC_ROUTER_ADVERTISEMENT))
		return NF_ACCEPT;

	spin_lock_bh(&dev_info_lock);
	d = find_dev_info(dev->ifindex);
	if (d && !d->rcv_flag) {
		d->rcv_flag = true;
		rtx_dbg("schedule_work:ifindex=%u,ifname=%s\n\n", d->ifindex, d->ifname);
		queue_work(system_wq, &d->work);
	}
	spin_unlock_bh(&dev_info_lock);
	return NF_ACCEPT;
}

static const struct nf_hook_ops oplus_dns_rtx_netfilter_ops[] = {
	{ .hook = oplus_dns_query_rtx_check, .pf = NFPROTO_IPV4,
	  .hooknum = NF_INET_POST_ROUTING, .priority = 101 },
	{ .hook = oplus_dns_query_rtx_check, .pf = NFPROTO_IPV6,
	  .hooknum = NF_INET_POST_ROUTING, .priority = 101 },
	{ .hook = oplus_dns_response_input_check, .pf = NFPROTO_IPV4,
	  .hooknum = NF_INET_LOCAL_IN, .priority = -151 },
	{ .hook = oplus_dns_response_input_check, .pf = NFPROTO_IPV6,
	  .hooknum = NF_INET_LOCAL_IN, .priority = -151 },
};

/* ---- interface tracking ----------------------------------------------------- */

static int oplus_netdev_event_handle(struct notifier_block *nb, unsigned long event,
				     void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct dev_info *d, *nd;

	if (!rtx_is_cellular(dev))
		return NOTIFY_DONE;
	rtx_dbg("data:dev->name=%s,dev_state=%lu,event=%lu\n\n", dev->name, dev->state, event);

	if (event == NETDEV_DOWN) {
		spin_lock_bh(&dev_info_lock);
		d = find_dev_info(dev->ifindex);
		if (d) {
			dev_info_drop_skbs(d);
			d->rcv_flag = true;
		}
		spin_unlock_bh(&dev_info_lock);
		return NOTIFY_DONE;
	}
	if (event != NETDEV_UP || !s_oplus_dns_rtx_enable_flag)
		return NOTIFY_DONE;

	/* (re)start tracking: take the entry off the list to cancel its work */
	spin_lock_bh(&dev_info_lock);
	d = find_dev_info(dev->ifindex);
	if (d)
		list_del_init(&d->list);
	spin_unlock_bh(&dev_info_lock);

	if (d) {
		cancel_work_sync(&d->work);
		rtx_dbg("waning:exsit,old_if=%d,new_if=%d,old_ifname=%s,new_ifname=%s\n\n",
			d->ifindex, dev->ifindex, d->ifname, dev->name);
	} else {
		nd = kzalloc(sizeof(*nd), GFP_KERNEL);
		if (!nd)
			return NOTIFY_DONE;
		nd->ifindex = dev->ifindex;
		INIT_WORK(&nd->work, dns_rtx_work_func);
		INIT_LIST_HEAD(&nd->list);
		d = nd;
		rtx_dbg("dev_alloc,if=%d,ifname=%s\n\n", dev->ifindex, dev->name);
	}

	spin_lock_bh(&dev_info_lock);
	strscpy(d->ifname, dev->name, sizeof(d->ifname));
	d->rcv_flag = false;
	d->up_jiffies = jiffies;
	dev_info_drop_skbs(d);
	list_add(&d->list, &dev_info_list);
	spin_unlock_bh(&dev_info_lock);
	return NOTIFY_DONE;
}

static struct notifier_block oplus_netdev_up_notifier = {
	.notifier_call = oplus_netdev_event_handle,
};

/* ---- report ------------------------------------------------------------------ */

typedef struct {
	ProtobufCMessage base;
	u32 optimized_counts;		/* +0x18 */
} NetlinkProtoNotifyDnsRtxRecordData;

typedef struct {
	ProtobufCMessage base;
	NetlinkProtoMessageHeader *header;
	u32 payload_case;
	void *payload;
} NetlinkProtoNotifyMessage;

extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_dns_rtx_record_data__descriptor;

static void dns_rtx_report_work(struct work_struct *work)
{
	NetlinkProtoNotifyDnsRtxRecordData data = {
		.base = { .descriptor = &netlink__proto__notify_dns_rtx_record_data__descriptor },
		.optimized_counts = xchg(&s_optimized_counts, 0),
	};
	NetlinkProtoMessageHeader header = {
		.base = { .descriptor = &netlink__proto__message_header__descriptor },
		.type = RTX_EVENT,
	};
	NetlinkProtoNotifyMessage msg = {
		.base = { .descriptor = &netlink__proto__notify_message__descriptor },
		.header = &header,
		.payload_case = 0x1d,
		.payload = &data,
	};
	size_t len;
	void *buf;

	rtx_dbg("report_dns_rtx_record_data\n\n");
	len = netlink__proto__notify_message__get_packed_size(&msg);
	buf = kzalloc(len, GFP_KERNEL);
	if (buf) {
		len = netlink__proto__notify_message__pack(&msg, buf);
		notify_netlink_event(buf, len);
		kfree(buf);
		rtx_dbg("report_dns_rtx_record_data: success, optimized_counts = %d\n\n",
			data.optimized_counts);
	} else {
		pr_info("[%s]:report_dns_rtx_record_data: kzalloc buffer failed!\n\n", TAG);
	}
	mod_timer(&s_report_record_timer, jiffies + RTX_REPORT_PERIOD);
}

static void dns_rtx_report_record_timer_function(struct timer_list *t)
{
	if (s_oplus_dns_rtx_enable_flag)
		queue_work(system_wq, &s_report_work);
}

/* ---- control ------------------------------------------------------------------ */

struct rtx_enable_info {
	ProtobufCMessage base;
	u32 enable;			/* +0x18 */
};

static int request_set_dns_rtx_enable(u32 cmd, NetlinkProtoRequestMessage *req_v, char **out_buf, u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct rtx_enable_info *in = req->payload;

	if (req->payload_case != 0x37 || !in)
		return 3;
	if (in->enable == s_oplus_dns_rtx_enable_flag)
		return 0;
	s_oplus_dns_rtx_enable_flag = in->enable;
	pr_info("[%s]:s_oplus_dns_rtx_enable_flag = %u\n\n", TAG, s_oplus_dns_rtx_enable_flag);
	if (!s_oplus_dns_rtx_enable_flag) {
		rtx_dbg("dns_rtx_timer_del\n\n");
		timer_delete_sync(&s_report_record_timer);
		cancel_work_sync(&s_report_work);
	} else {
		rtx_dbg("dns_rtx_timer_init\n\n");
		mod_timer(&s_report_record_timer, jiffies + RTX_REPORT_PERIOD);
	}
	return 0;
}

static void data_free(void *data)
{
	kfree(data);
}

static struct ctl_table oplus_dev_delay_sysctl_table[] = {
	{
		.procname	= "s_oplus_dns_rtx_debug",
		.data		= &s_oplus_dns_rtx_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};

int oplus_dns_rtx_init(void)
{
	int ret;

	INIT_WORK(&s_report_work, dns_rtx_report_work);
	timer_setup(&s_report_record_timer, dns_rtx_report_record_timer_function, 0);
	ret = nf_register_net_hooks(&init_net, oplus_dns_rtx_netfilter_ops,
				    ARRAY_SIZE(oplus_dns_rtx_netfilter_ops));
	if (ret) {
		pr_info("[%s]:oplus_dns_rtx_init: netfilter register failed, ret=%d\n\n", TAG, ret);
		return ret;
	}
	ret = register_netlink_request(RTX_REQ_CMD, request_set_dns_rtx_enable, data_free);
	if (ret) {
		pr_info("[%s]:oplus_dns_rtx_init: register_netlink_request dns rtx enable fail, return %d\n",
			TAG, ret);
		goto err_hooks;
	}
	ret = register_netdevice_notifier(&oplus_netdev_up_notifier);
	if (ret) {
		pr_info("[%s]:oplus_dns_rtx_init: register_netdevice_notifier fail:ret=%d\n\n",
			TAG, ret);
		unregister_netlink_request(RTX_REQ_CMD);
		goto err_hooks;
	}
	oplus_dns_rtx_table_hrd = register_net_sysctl(&init_net, "net/oplus_dns_rtx",
						      oplus_dev_delay_sysctl_table);
	if (!oplus_dns_rtx_table_hrd)
		pr_info("[%s]:oplus_dns_rtx_init: register_net_sysctl fail!\n\n", TAG);
	pr_info("[%s]:oplus_dns_rtx_init success.\n\n", TAG);
	return 0;

err_hooks:
	nf_unregister_net_hooks(&init_net, oplus_dns_rtx_netfilter_ops,
				ARRAY_SIZE(oplus_dns_rtx_netfilter_ops));
	return ret;
}

void oplus_dns_rtx_exit(void)
{
	struct dev_info *d, *tmp;
	LIST_HEAD(devs);

	pr_info("[%s]:oplus_dns_rtx_exit.\n\n", TAG);
	nf_unregister_net_hooks(&init_net, oplus_dns_rtx_netfilter_ops,
				ARRAY_SIZE(oplus_dns_rtx_netfilter_ops));
	unregister_netdevice_notifier(&oplus_netdev_up_notifier);
	unregister_netlink_request(RTX_REQ_CMD);
	if (oplus_dns_rtx_table_hrd) {
		unregister_net_sysctl_table(oplus_dns_rtx_table_hrd);
		oplus_dns_rtx_table_hrd = NULL;
	}
	s_oplus_dns_rtx_enable_flag = 0;	/* the timer then queues nothing */
	cancel_work_sync(&s_report_work);	/* the work re-arms the timer */
	timer_delete_sync(&s_report_record_timer);

	spin_lock_bh(&dev_info_lock);
	list_splice_init(&dev_info_list, &devs);
	spin_unlock_bh(&dev_info_lock);
	list_for_each_entry_safe(d, tmp, &devs, list) {
		cancel_work_sync(&d->work);
		dev_info_drop_skbs(d);
		kfree(d);
	}
}
