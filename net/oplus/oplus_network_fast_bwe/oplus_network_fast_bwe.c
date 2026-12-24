// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/jhash.h>
#include <linux/inet.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/icmp.h>
#include <linux/sysctl.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/net_namespace.h>

#include "../include/oplus_network_data_module.h"

extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_fast_bwe_result__descriptor;

#define LOG_TAG			"OPLUS_FAST_BWE"
#define FAST_BWE_ENABLE_CMD	602	/* 0x25a */
#define FAST_BWE_DO_CMD		603	/* 0x25b */
#define FAST_BWE_EVENTID	604	/* 0x25c: notify result header type */
#define FAST_BWE_HASH_BUCKETS	256	/* s_fast_bwe_map[256] (2048 bytes) */
#define FAST_BWE_PROBE_MIN_PAYLOAD 24

static void report_fast_bwe_result_timer(struct timer_list *t);
static int s_oplus_fast_bwe_debug;
static int s_fast_bwe_enable;
static DEFINE_SPINLOCK(s_fast_bwe_lock);

struct fast_bwe_node {
	struct fast_bwe_node *next;
	struct fast_bwe_node **pprev;
	u8 local_ip[16];
	u8 peer_ip[16];
	__be16 local_port;
	__be16 peer_port;
	u8 proto;
	u8 is_v6;
	u16 _pad;
	char if_name[16];
	u32 send_pkg_count;	/* expected number of probe packets */
	u32 _pad2;
	u64 mark;		/* flow key */
	u32 recv_pkg_count;
	u32 _pad3;
	u64 all_delay;		/* sum(recv_time - send_time) */
	u64 all_pkg_size;	/* sum(skb->len) */
	u64 all_interval;	/* sum(recv_time - prev_recv_time) */
	u64 last_recv_time;	/* us */
	struct timer_list timer;
};

static struct fast_bwe_node *s_fast_bwe_map[FAST_BWE_HASH_BUCKETS];

static u32 mark_hash(u64 mark)
{
	return jhash_2words((u32)mark, (u32)(mark >> 32), 0) % FAST_BWE_HASH_BUCKETS;
}

/* ---- request handlers (data_module cmd dispatch) ------------------------ */

/* payload of FAST_BWE_ENABLE_CMD (payload case 0x33) */
struct fast_bwe_enable_info {
	ProtobufCMessage base;
	u32 enable;			/* +0x18 */
};

/* payload of FAST_BWE_DO_CMD (payload case 0x34) */
struct fast_bwe_do_info {
	ProtobufCMessage base;
	char *if_name;			/* +0x18 */
	u32 is_ipv6;			/* +0x20: 0 = IPv4 */
	u32 proto;			/* +0x24: IPPROTO_ICMP / IPPROTO_ICMPV6 */
	u32 send_pkg_count;		/* +0x28 */
	char *peer_ip;			/* +0x30 */
	char *local_ip;			/* +0x38 */
	u32 has_peer_port, peer_port;	/* +0x40 */
	u32 has_local_port, local_port;	/* +0x48 */
	u32 has_mark;			/* +0x50 */
	u64 mark;			/* +0x58 */
};

static int request_set_fast_bwe_enable_fun(u32 cmd, NetlinkProtoRequestMessage *req_v,
					   char **out_buf, u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct fast_bwe_enable_info *info = req->payload;

	if (req->payload_case != 0x33 || !info)
		return 3;
	s_fast_bwe_enable = info->enable;
	pr_info("[%s]:request_set_fast_bwe_enable_fun:%d\n\n", LOG_TAG,
		s_fast_bwe_enable);
	return oplus_netlink_ack(req, out_buf, out_len);
}

static void data_free(void *data)
{
	kfree(data);
}

static int request_set_do_fast_bwe_fun(u32 cmd, NetlinkProtoRequestMessage *req_v,
				       char **out_buf, u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct fast_bwe_do_info *in = req->payload;
	u8 local_ip[16] = {}, peer_ip[16] = {};
	u16 local_port = 0, peer_port = 0;
	struct fast_bwe_node *n;
	u64 mark;
	u8 is_v6;
	u32 h;

	if (req->payload_case != 0x34 || !in)
		return 3;

	is_v6 = in->is_ipv6 & 0xff;
	if (in->has_peer_port)
		peer_port = in->peer_port;
	if (in->has_local_port)
		local_port = in->local_port;
	mark = in->has_mark ? in->mark : 0;

	if (!is_v6) {
		if (in->local_ip && in4_pton(in->local_ip, -1, local_ip, -1, NULL) != 1) {
			pr_info("[%s]:request_set_do_fast_bwe_fun: in4_pton localaddr failed, ret=%d\n",
				LOG_TAG, 0);
			return 3;
		}
		if (in->peer_ip && in4_pton(in->peer_ip, -1, peer_ip, -1, NULL) != 1) {
			pr_info("[%s]:request_set_do_fast_bwe_fun: in4_pton peeraddr failed, ret=%d\n",
				LOG_TAG, 0);
			return 3;
		}
		pr_info("[%s]:request_set_do_fast_bwe_fun: if=%s, proto=%u, local_ip=%pI4, peer_ip=%pI4, local_port=%u, peer_port=%u, send_pkg_count=%u\n",
			LOG_TAG, in->if_name, in->proto & 0xff, local_ip, peer_ip,
			local_port, peer_port, in->send_pkg_count);
	} else {
		if (in->local_ip && in6_pton(in->local_ip, -1, local_ip, -1, NULL) != 1) {
			pr_info("[%s]:request_set_do_fast_bwe_fun: in6_pton localaddr failed, ret=%d\n",
				LOG_TAG, 0);
			return 3;
		}
		if (in->peer_ip && in6_pton(in->peer_ip, -1, peer_ip, -1, NULL) != 1) {
			pr_info("[%s]:request_set_do_fast_bwe_fun: in6_pton peeraddr failed, ret=%d\n",
				LOG_TAG, 0);
			return 3;
		}
		pr_info("[%s]:request_set_do_fast_bwe_fun: if=%s, proto=%u, local_ip=%pI6, peer_ip=%pI6, local_port=%u, peer_port=%u, send_pkg_count=%u\n",
			LOG_TAG, in->if_name, in->proto & 0xff, local_ip, peer_ip,
			local_port, peer_port, in->send_pkg_count);
	}

	n = kzalloc(sizeof(*n), GFP_ATOMIC);
	if (!n) {
		pr_info("[%s]:create_fast_bwe_node failed!\n", LOG_TAG);
		pr_info("[%s]:request_set_do_fast_bwe_fun:create_fast_bwe_node failed\n",
			LOG_TAG);
		return 0;
	}
	n->mark = mark;
	if (in->if_name)
		strscpy(n->if_name, in->if_name, sizeof(n->if_name));
	n->send_pkg_count = in->send_pkg_count;
	n->proto = in->proto & 0xff;
	n->is_v6 = is_v6;
	n->local_port = local_port;
	n->peer_port = peer_port;
	/* an IPv4 address only fills the first 4 bytes of each slot */
	memcpy(n->local_ip, local_ip, is_v6 ? 16 : 4);
	memcpy(n->peer_ip, peer_ip, is_v6 ? 16 : 4);

	timer_setup(&n->timer, report_fast_bwe_result_timer, 0);
	mod_timer(&n->timer, jiffies + HZ);	/* expiry if the probes stop */

	h = mark_hash(n->mark);
	spin_lock_bh(&s_fast_bwe_lock);
	n->next = s_fast_bwe_map[h];
	if (n->next)
		n->next->pprev = &n->next;
	s_fast_bwe_map[h] = n;
	n->pprev = &s_fast_bwe_map[h];
	spin_unlock_bh(&s_fast_bwe_lock);

	return oplus_netlink_ack(req, out_buf, out_len);
}

/* ---- the measurement hook ---------------------------------------------- */

/* Parse the probe payload (timeval + mark) and update the matching flow. */
static void bwe_update_from_probe(struct sk_buff *skb, u8 proto_marker,
				  u64 send_time_us, u64 mark)
{
	struct fast_bwe_node *n;
	u64 now;
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	now = (u64)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;

	spin_lock_bh(&s_fast_bwe_lock);
	for (n = s_fast_bwe_map[mark_hash(mark)]; n; n = n->next) {
		if (n->proto == proto_marker && n->mark == mark &&
		    !strncmp(n->if_name, skb->dev->name, IFNAMSIZ)) {
			n->recv_pkg_count++;
			n->all_pkg_size += skb->len;
			if (n->recv_pkg_count > 1)
				n->all_interval += now - n->last_recv_time;
			n->last_recv_time = now;
			n->all_delay += now - send_time_us;
			if (s_oplus_fast_bwe_debug)
				pr_info("[%s]:bwe_update_stats:cur_time=%llu, recv_pkg_count=%u, all_time_interval_us=%llu, all_pkg_size=%llu\n\n",
					LOG_TAG, now, n->recv_pkg_count,
					n->all_interval, n->all_pkg_size);
			if (n->recv_pkg_count == n->send_pkg_count)
				mod_timer(&n->timer, jiffies);
			break;
		}
	}
	spin_unlock_bh(&s_fast_bwe_lock);
}

static unsigned int oplus_fast_bwe_local_in_hook(void *priv, struct sk_buff *skb,
						 const struct nf_hook_state *state)
{
	u8 marker;
	u64 send_time_us, mark;
	__be64 raw[3];

	if (!skb || !s_fast_bwe_enable || !skb->dev)
		return NF_ACCEPT;





	if (skb->protocol == htons(ETH_P_IPV6)) {
		struct ipv6hdr *ip6h;

		if (!pskb_may_pull(skb, sizeof(*ip6h) + sizeof(struct icmp6hdr) +
				   FAST_BWE_PROBE_MIN_PAYLOAD))
			return NF_ACCEPT;
		ip6h = ipv6_hdr(skb);
		if (ip6h->nexthdr != IPPROTO_ICMPV6)
			return NF_ACCEPT;
		marker = IPPROTO_ICMPV6;
		if (skb_copy_bits(skb, sizeof(*ip6h) + sizeof(struct icmp6hdr),
				  raw, sizeof(raw)))
			return NF_ACCEPT;
	} else if (skb->protocol == htons(ETH_P_IP)) {
		struct iphdr *iph;
		unsigned int ihl;

		if (!pskb_may_pull(skb, sizeof(*iph)))
			return NF_ACCEPT;
		iph = ip_hdr(skb);
		if (iph->protocol != IPPROTO_ICMP)
			return NF_ACCEPT;
		ihl = iph->ihl * 4;
		marker = IPPROTO_ICMP;
		if (skb_copy_bits(skb, ihl + sizeof(struct icmphdr),
				  raw, sizeof(raw)))
			return NF_ACCEPT;
	} else {
		return NF_ACCEPT;
	}

	/* raw[0..1] = send timeval (sec, usec) little-endian; raw[2] = mark */
	send_time_us = le64_to_cpu(raw[0]) * 1000000 + le64_to_cpu(raw[1]);
	mark = be64_to_cpu(raw[2]);
	if (!mark || !send_time_us)
		return NF_ACCEPT;

	if (s_oplus_fast_bwe_debug)
		pr_info("[%s]:get_probe_skb_tuple: send_time(us)=%llu, mark=0x%llx\n",
			LOG_TAG, send_time_us, mark);

	bwe_update_from_probe(skb, marker, send_time_us, mark);
	return NF_ACCEPT;
}

/* per-flow timer: compute + report, then unlink and free the node */
static void report_fast_bwe_result_timer(struct timer_list *t)
{
	struct fast_bwe_node *n = timer_container_of(n, t, timer);
	u64 bandwidth = 0, avg_delay = 0;
	char if_name[16];
	void *buf;
	size_t len;

	spin_lock_bh(&s_fast_bwe_lock);
	strscpy(if_name, n->if_name[0] ? n->if_name : "unknown", sizeof(if_name));
	if (n->all_interval) {
		if (n->recv_pkg_count)
			avg_delay = n->all_delay / n->recv_pkg_count;
		bandwidth = n->all_pkg_size * 8000 / n->all_interval;
		avg_delay /= 1000;
	}
	if (n->pprev) {
		*n->pprev = n->next;
		if (n->next)
			n->next->pprev = n->pprev;
	}
	spin_unlock_bh(&s_fast_bwe_lock);

	if (s_oplus_fast_bwe_debug)
		pr_info("[%s]:report_fast_bwe_result_timer: link %s bandwidth = %u kbps, avg_rtt = %ums\n\n",
			LOG_TAG, if_name, (u32)bandwidth, (u32)avg_delay);

	{
		struct {
			ProtobufCMessage base;
			char *if_name;		/* +0x18 */
			u32 bandwidth;		/* +0x20, kbps */
			u32 avg_rtt;		/* +0x24, ms */
		} result = {
			.base = { .descriptor = &netlink__proto__notify_fast_bwe_result__descriptor },
			.bandwidth = (u32)bandwidth,
			.avg_rtt = (u32)avg_delay,
			.if_name = if_name,
		};
		NetlinkProtoMessageHeader header = {
			.base = { .descriptor = &netlink__proto__message_header__descriptor },
			.type = FAST_BWE_EVENTID,
		};
		struct {
			ProtobufCMessage base;
			NetlinkProtoMessageHeader *header;
			u32 payload_case;	/* 0x1a */
			void *fast_bwe_result;
		} msg = {
			.base = { .descriptor = &netlink__proto__notify_message__descriptor },
			.header = &header,
			.payload_case = 0x1a,
			.fast_bwe_result = &result,
		};

		len = netlink__proto__notify_message__get_packed_size(&msg);
		buf = kmalloc(len, GFP_ATOMIC);
		if (buf) {
			netlink__proto__notify_message__pack(&msg, buf);
			notify_netlink_event(buf, len);
			kfree(buf);
		} else {
			pr_info("[%s]:report_fast_bwe_result: kzalloc buffer failed!\n\n",
				LOG_TAG);
		}
	}
	kfree(n);
}

static const struct nf_hook_ops oplus_fast_bwe_netfilter_ops[] = {
	{
		.hook		= oplus_fast_bwe_local_in_hook,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_LOCAL_IN,
		.priority	= -1,
	},
	{
		.hook		= oplus_fast_bwe_local_in_hook,
		.pf		= NFPROTO_IPV6,
		.hooknum	= NF_INET_LOCAL_IN,
		.priority	= -1,
	},
};

static struct ctl_table oplus_fast_bwe_sysctl_table[] = {
	{
		.procname	= "debug",
		.data		= &s_oplus_fast_bwe_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};
static struct ctl_table_header *s_oplus_fast_bwe_table_hrd;

static int __init fast_bwe_init(void)
{
	int ret;

	ret = nf_register_net_hooks(&init_net, oplus_fast_bwe_netfilter_ops,
				    ARRAY_SIZE(oplus_fast_bwe_netfilter_ops));
	if (ret) {
		pr_info("[%s]:register oplus_fast_bwe_netfilter_ops fail, ret=%d\n\n",
			LOG_TAG, ret);
		return ret;
	}
	ret = register_netlink_request(FAST_BWE_ENABLE_CMD,
				       request_set_fast_bwe_enable_fun,
				       data_free);
	if (ret) {
		pr_info("[%s]:register_netlink_request request_set_fast_bwe_enable failed, ret=%d\n\n",
			LOG_TAG, ret);
		goto err_hooks;
	}
	ret = register_netlink_request(FAST_BWE_DO_CMD,
				       request_set_do_fast_bwe_fun,
				       data_free);
	if (ret) {
		pr_info("[%s]:register_netlink_request request_set_do_fast_bwe failed, ret=%d\n\n",
			LOG_TAG, ret);
		unregister_netlink_request(FAST_BWE_ENABLE_CMD);
		goto err_hooks;
	}
	s_oplus_fast_bwe_table_hrd =
		register_net_sysctl(&init_net, "net/oplus_fast_bwe",
				    oplus_fast_bwe_sysctl_table);
	if (!s_oplus_fast_bwe_table_hrd)
		pr_info("[%s]:register s_oplus_fast_bwe_table_hrd fail!\n\n", LOG_TAG);
	pr_info("[%s]:fast bwe module initialized successfully\n\n", LOG_TAG);
	return 0;

err_hooks:
	nf_unregister_net_hooks(&init_net, oplus_fast_bwe_netfilter_ops,
				ARRAY_SIZE(oplus_fast_bwe_netfilter_ops));
	return ret;
}

static void __exit fast_bwe_exit(void)
{
	nf_unregister_net_hooks(&init_net, oplus_fast_bwe_netfilter_ops,
				ARRAY_SIZE(oplus_fast_bwe_netfilter_ops));
	if (s_oplus_fast_bwe_table_hrd) {
		unregister_net_sysctl_table(s_oplus_fast_bwe_table_hrd);
		s_oplus_fast_bwe_table_hrd = NULL;
	}
	unregister_netlink_request(FAST_BWE_DO_CMD);
	unregister_netlink_request(FAST_BWE_ENABLE_CMD);
	pr_info("[%s]:fast bwe module unloaded\n\n", LOG_TAG);
}

module_init(fast_bwe_init);
module_exit(fast_bwe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("oplus_network_fast_bwe");
