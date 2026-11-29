// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/crc32.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/uidgid.h>
#include <net/sock.h>
#include <net/inet_sock.h>
#include <net/genetlink.h>

#define LOG_TAG		"oplus_tcpdump"
#define NL_TAG		"oplus_tcpdump tcpdump_netlink"

/* generic-netlink attribute types understood on the receive path */
enum {
	TCPDUMP_NLA_UNSPEC = 0,
	TCPDUMP_NLA_SUBSCRIBE = 1,	/* add this portid as a notify client */
	TCPDUMP_NLA_UNSUBSCRIBE = 2,	/* remove it */
	TCPDUMP_NLA_RECORD = 3,		/* record payload sent to clients */
	__TCPDUMP_NLA_MAX,
};
#define TCPDUMP_NLA_MAX		(__TCPDUMP_NLA_MAX - 1)

/* generic-netlink commands */
#define TCPDUMP_CMD_CLIENT	1	/* userspace -> kernel: (un)subscribe */
#define TCPDUMP_CMD_RECORD	2	/* kernel -> userspace: flow record */

#define TCPDUMP_HASH_BUCKETS	64
#define TCPDUMP_FLOW_TIMEOUT_NS	(30ULL * NSEC_PER_SEC)

#define TCPDUMP_TIMER_TICKS	0x1d4c

#define TCPDUMP_NOTIFY_WINDOW_NS	(NSEC_PER_SEC)
#define TCPDUMP_NOTIFY_MAX_PER_WIN	100





struct tcpdump_record_data {
	u32 saddr[4];		/* v6: raw address; v4: host-order u64 in [0..1] */
	u32 daddr[4];
	u64 l4;			/* packed: see pack_l4() */
	u32 uid;
} __packed;

struct tcpdump_record {
	u64 key[5];		/* saddr(16) daddr(16) l4(8) - crc32 input */
	u64 last_ns;
	struct hlist_node node;
};






static inline u64 pack_l4(u8 proto, bool v6, u16 sport, u16 dport)
{
	u64 v = (u64)proto << 32;

	if (v6)
		v |= 1ULL << 40;
	v |= ((u64)dport << 16) | sport;
	return v;
}

static DEFINE_SPINLOCK(s_tcpdump_lock);
static struct hlist_head s_record_socket_map[TCPDUMP_HASH_BUCKETS];
static struct timer_list s_check_timeout_timer;
static u8 s_start_flag;

static DEFINE_SPINLOCK(s_notify_list_lock);
static DEFINE_SPINLOCK(s_inform_list_lock);

/* subscribed userspace clients (netlink portids) */
struct notify_client {
	struct list_head list;
	u32 portid;
};
static LIST_HEAD(s_notify_list);

/* in-kernel arm/disarm callbacks keyed by id */
typedef int (*inform_fn)(u64 eventid, int start_stop);
struct inform_client {
	struct list_head list;
	u32 id;
	inform_fn fn;
};
static LIST_HEAD(s_inform_list);

/* notify rate limiting */
static u64 notify_msg_last_time;
static int notify_msg_count;
static bool notify_msg_drop_flag;

static struct genl_family tcpdump_genl_family;

static u32 flow_hash(const u64 key[5])
{
	u32 crc = crc32_be(0, (const u8 *)key, 40);

	return crc % TCPDUMP_HASH_BUCKETS;
}

/* ---- notify (kernel -> subscribed clients) ------------------------------ */

static int tcpdump_create_record_data(struct sk_buff *skb, int portid,
				      const void *data, int len)
{
	void *hdr;

	hdr = genlmsg_put(skb, portid, 0, &tcpdump_genl_family, 0,
			  TCPDUMP_CMD_RECORD);
	if (!hdr)
		return -EMSGSIZE;
	if (nla_put(skb, TCPDUMP_NLA_RECORD, len, data)) {
		genlmsg_cancel(skb, hdr);
		return -EMSGSIZE;
	}
	genlmsg_end(skb, hdr);
	return 0;
}

static int notify_netlink_event(const void *data, int len, u64 now_ns)
{
	struct notify_client *c, *tmp;
	int ret = 0;

	spin_lock_bh(&s_notify_list_lock);
	list_for_each_entry_safe(c, tmp, &s_notify_list, list) {
		struct sk_buff *skb;

		skb = genlmsg_new(ALIGN(len, 4) + NLMSG_HDRLEN + GENL_HDRLEN,
				  GFP_ATOMIC);
		if (!skb) {
			pr_info("[%-10s][%-5u] Send failed to %u\n",
				NL_TAG, 281, c->portid);
			continue;
		}
		if (tcpdump_create_record_data(skb, c->portid, data, len)) {
			kfree_skb(skb);
			pr_info("[%-10s][%-5u] Send failed to %u\n",
				NL_TAG, 281, c->portid);
			continue;
		}


		if (notify_msg_last_time &&
		    now_ns - notify_msg_last_time < TCPDUMP_NOTIFY_WINDOW_NS) {
			if (notify_msg_count > TCPDUMP_NOTIFY_MAX_PER_WIN) {
				if (!notify_msg_drop_flag) {
					pr_info("[%-10s][%-5u] notify msg reaches max count.\n",
						NL_TAG, 254);
					notify_msg_drop_flag = true;
				}
				kfree_skb(skb);
				continue;
			}
		} else {
			notify_msg_count = 0;
			notify_msg_drop_flag = false;
			notify_msg_last_time = now_ns;
		}

		ret = genlmsg_unicast(&init_net, skb, c->portid);
		if (ret >= 0) {
			notify_msg_count++;
			continue;
		}
		pr_info("[%-10s][%-5u] genlmsg_unicast return error, ret = %d\n",
			NL_TAG, 265, ret);
		if (ret == -ECONNREFUSED) {
			list_del(&c->list);
			kfree(c);
			pr_info("[%-10s][%-5u] nofity conn refused, deleted\n",
				NL_TAG, 285);
			if (list_empty(&s_notify_list)) {
				ret = -1;
				break;
			}
		}
	}
	spin_unlock_bh(&s_notify_list_lock);
	return ret;
}

/* ---- in-kernel inform callbacks (arm/disarm) ---------------------------- */

static int register_netlink_inform(u32 id, inform_fn fn)
{
	struct inform_client *c;

	pr_info("[%-10s][%-5u] register_netlink_inform: %d\n\n", NL_TAG, 108, id);
	if (!id || !fn)
		return -1;

	spin_lock_bh(&s_inform_list_lock);
	list_for_each_entry(c, &s_inform_list, list) {
		if (c->id == id && c->fn == fn) {
			spin_unlock_bh(&s_inform_list_lock);
			return 0;
		}
	}
	c = kmalloc(sizeof(*c), GFP_ATOMIC);
	if (!c) {
		spin_unlock_bh(&s_inform_list_lock);
		pr_info("[%-10s][%-5u] malloc size %lu failed!\n",
			NL_TAG, 126, sizeof(*c));
		return -1;
	}
	c->id = id;
	c->fn = fn;
	list_add(&c->list, &s_inform_list);
	spin_unlock_bh(&s_inform_list_lock);
	return 0;
}

static int unregister_netlink_inform(u32 id, inform_fn fn)
{
	struct inform_client *c, *tmp;

	spin_lock_bh(&s_inform_list_lock);
	list_for_each_entry_safe(c, tmp, &s_inform_list, list) {
		if (c->id == id && c->fn == fn) {
			list_del(&c->list);
			kfree(c);
			break;
		}
	}
	spin_unlock_bh(&s_inform_list_lock);
	return 0;
}

static void inform_all(u32 id, u64 eventid, int start_stop)
{
	struct inform_client *c;

	list_for_each_entry(c, &s_inform_list, list)
		if (c->id == id)
			c->fn(eventid, start_stop);
}

/* ---- capture bookkeeping ------------------------------------------------ */

static void clear_socket_map(void)
{
	struct tcpdump_record *r;
	struct hlist_node *n;
	int i;

	spin_lock_bh(&s_tcpdump_lock);
	for (i = 0; i < TCPDUMP_HASH_BUCKETS; i++)
		hlist_for_each_entry_safe(r, n, &s_record_socket_map[i], node) {
			hlist_del(&r->node);
			kfree(r);
		}
	spin_unlock_bh(&s_tcpdump_lock);
	pr_info("[%-10s][%-5u] clear_socket_map succ\n", LOG_TAG, 309);
}

static void tcpdump_check_timeout_fun(struct timer_list *t)
{
	struct tcpdump_record *r;
	struct hlist_node *n;
	u64 now = ktime_get_raw_ns();
	int i;

	spin_lock_bh(&s_tcpdump_lock);
	for (i = 0; i < TCPDUMP_HASH_BUCKETS; i++)
		hlist_for_each_entry_safe(r, n, &s_record_socket_map[i], node)
			if (now - r->last_ns > TCPDUMP_FLOW_TIMEOUT_NS) {
				hlist_del(&r->node);
				kfree(r);
			}
	spin_unlock_bh(&s_tcpdump_lock);
	mod_timer(&s_check_timeout_timer, jiffies + TCPDUMP_TIMER_TICKS);
}

/* handle_netlink_inform(eventid, startStop): arm/disarm the capture */
static int handle_netlink_inform(u64 eventid, int start_stop)
{
	pr_info("[%-10s][%-5u] tcpdump eventid:%llu, startStop:%d\n\n",
		LOG_TAG, 314, eventid, start_stop);

	if (start_stop == 1 && !(s_start_flag & 1)) {
		s_start_flag = 1;
		timer_setup(&s_check_timeout_timer, tcpdump_check_timeout_fun, 0);
		mod_timer(&s_check_timeout_timer, jiffies + TCPDUMP_TIMER_TICKS);
	} else if (start_stop == 0 && s_start_flag) {
		s_start_flag = 0;
		timer_delete_sync(&s_check_timeout_timer);
		clear_socket_map();
	} else {
		pr_info("[%-10s][%-5u] tcpdump startStop:%d, s_start_flag:%d\n",
			LOG_TAG, 324, start_stop, s_start_flag);
	}
	return 0;
}

/* ---- the capture hook --------------------------------------------------- */

static void tcpdump_handle_record(struct sk_buff *skb)
{
	struct tcpdump_record_data rec;
	struct tcpdump_record *r;
	struct sock *sk;
	u64 key[5] = { 0 };
	u64 now;
	u32 uid;
	u16 sport = 0, dport = 0;
	u8 proto;
	bool v6;
	u32 h;

	if (!skb->len)
		return;

	if (skb->protocol == htons(ETH_P_IPV6)) {
		struct ipv6hdr *ip6h = ipv6_hdr(skb);

		if (!ip6h)
			return;
		proto = ip6h->nexthdr;
		if (proto != IPPROTO_UDP && proto != IPPROTO_TCP)
			return;
		v6 = true;
		memcpy(&key[0], &ip6h->saddr, 16);
		memcpy(&key[2], &ip6h->daddr, 16);
	} else if (skb->protocol == htons(ETH_P_IP)) {
		struct iphdr *iph = ip_hdr(skb);

		if (!iph)
			return;
		proto = iph->protocol;
		if (proto != IPPROTO_UDP && proto != IPPROTO_TCP)
			return;
		v6 = false;

		key[0] = ntohl(iph->saddr);
		key[2] = ntohl(iph->daddr);
	} else {
		return;
	}

	/* L4 ports (both TCP and UDP carry them in the first 4 bytes) */
	if (proto == IPPROTO_TCP) {
		struct tcphdr *th = tcp_hdr(skb);

		if (!th)
			return;
		sport = ntohs(th->source);
		dport = ntohs(th->dest);
	} else {
		struct udphdr *uh = udp_hdr(skb);

		if (!uh)
			return;
		sport = ntohs(uh->source);
		dport = ntohs(uh->dest);
	}
	key[4] = pack_l4(proto, v6, sport, dport);

	/* only locally generated, socket-owned, app-uid (>= 1000) traffic */
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk) || !sk->sk_socket)
		return;
	uid = from_kuid_munged(sock_net(sk)->user_ns, READ_ONCE(sk->sk_uid));
	if (uid == (u32)-1)
		uid = (u32)overflowuid;
	if (uid < 1000 || (uid - 1000) >= 0xfffffc17U)
		return;

	now = ktime_get_raw_ns();

	spin_lock_bh(&s_tcpdump_lock);
	h = flow_hash(key);
	hlist_for_each_entry(r, &s_record_socket_map[h], node) {
		if (!memcmp(r->key, key, sizeof(key))) {
			r->last_ns = now;	/* already tracked, refresh */
			spin_unlock_bh(&s_tcpdump_lock);
			return;
		}
	}

	r = kmalloc(sizeof(*r), GFP_ATOMIC);
	if (!r) {
		pr_info("[%-10s][%-5u] Allocation failed\n", LOG_TAG, 266);
		spin_unlock_bh(&s_tcpdump_lock);
		return;
	}
	memcpy(r->key, key, sizeof(key));
	r->last_ns = now;
	hlist_add_head(&r->node, &s_record_socket_map[h]);

	memset(&rec, 0, sizeof(rec));
	memcpy(rec.saddr, &key[0], 16);
	memcpy(rec.daddr, &key[2], 16);
	rec.l4 = key[4];
	rec.uid = uid;
	if (notify_netlink_event(&rec, sizeof(rec), now) == -1) {
		spin_unlock_bh(&s_tcpdump_lock);
		handle_netlink_inform(1, 0);	/* no clients left: disarm */
		return;
	}
	spin_unlock_bh(&s_tcpdump_lock);
}

static unsigned int tcpdump_output_hook_v4(void *priv, struct sk_buff *skb,
					   const struct nf_hook_state *state)
{
	if (skb && s_start_flag)
		tcpdump_handle_record(skb);
	return NF_ACCEPT;
}

static unsigned int tcpdump_output_hook_v6(void *priv, struct sk_buff *skb,
					   const struct nf_hook_state *state)
{
	if (skb && s_start_flag)
		tcpdump_handle_record(skb);
	return NF_ACCEPT;
}

static const struct nf_hook_ops tcpdump_netfilter_ops[] = {
	{
		.hook		= tcpdump_output_hook_v4,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_POST_ROUTING,
		.priority	= -1,
	},
	{
		.hook		= tcpdump_output_hook_v6,
		.pf		= NFPROTO_IPV6,
		.hooknum	= NF_INET_POST_ROUTING,
		.priority	= -1,
	},
};

/* ---- generic netlink receive (subscribe / unsubscribe) ------------------ */

static int tcpdump_netlink_recv_msg(struct sk_buff *skb, struct genl_info *info)
{
	struct notify_client *c, *tmp;
	u32 portid = info->snd_portid;
	int type;


	if (!info->genlhdr || genlmsg_len(info->genlhdr) < NLA_HDRLEN) {
		pr_info("[%-10s][%-5u] Invalid netlink message\n", NL_TAG, 305);
		return -EINVAL;
	}
	type = nla_type(genlmsg_data(info->genlhdr));

	if (type == TCPDUMP_NLA_SUBSCRIBE) {
		bool was_empty;

		spin_lock_bh(&s_notify_list_lock);
		was_empty = list_empty(&s_notify_list);
		list_for_each_entry(c, &s_notify_list, list) {
			if (c->portid == portid) {
				spin_unlock_bh(&s_notify_list_lock);
				return 0;
			}
		}
		c = kmalloc(sizeof(*c), GFP_ATOMIC);
		if (!c) {
			spin_unlock_bh(&s_notify_list_lock);
			pr_info("[%-10s][%-5u] malloc size %lu failed!\n",
				NL_TAG, 177, sizeof(*c));
			return 0;
		}
		pr_info("[%-10s][%-5u] new notify client: %u\n", NL_TAG, 180, portid);
		c->portid = portid;
		list_add(&c->list, &s_notify_list);
		spin_unlock_bh(&s_notify_list_lock);

		if (was_empty) {	/* first subscriber: arm the capture */
			spin_lock_bh(&s_inform_list_lock);
			inform_all(1, 1, 1);
			spin_unlock_bh(&s_inform_list_lock);
		}
	} else if (type == TCPDUMP_NLA_UNSUBSCRIBE) {
		bool found = false;

		spin_lock_bh(&s_notify_list_lock);
		list_for_each_entry_safe(c, tmp, &s_notify_list, list) {
			if (c->portid == portid) {
				pr_info("[%-10s][%-5u] del notify client: %u\n",
					NL_TAG, 202, portid);
				list_del(&c->list);
				kfree(c);
				found = true;
				break;
			}
		}
		if (!found) {
			pr_info("[%-10s][%-5u] del_notify_client not find %u\n",
				NL_TAG, 216, portid);
			spin_unlock_bh(&s_notify_list_lock);
			return 0;
		}
		if (list_empty(&s_notify_list)) {	/* last one left: disarm */
			spin_unlock_bh(&s_notify_list_lock);
			spin_lock_bh(&s_inform_list_lock);
			inform_all(1, 1, 0);
			spin_unlock_bh(&s_inform_list_lock);
			return 0;
		}
		spin_unlock_bh(&s_notify_list_lock);
	} else {
		pr_info("[%-10s][%-5u] unsupport nla_type %d\n", NL_TAG, 321, type);
	}
	return 0;
}

static const struct genl_ops tcpdump_genl_ops[] = {
	{
		.cmd	= TCPDUMP_CMD_CLIENT,
		.doit	= tcpdump_netlink_recv_msg,
	},
};

static struct genl_family tcpdump_genl_family __ro_after_init = {
	.name		= "tcpdump_netlink",
	.version	= 1,
	.maxattr	= TCPDUMP_NLA_MAX,
	/* no policy; commands below 3 keep legacy (non-strict) validation */
	.resv_start_op	= 3,
	.module		= THIS_MODULE,
	.ops		= tcpdump_genl_ops,
	.n_ops		= ARRAY_SIZE(tcpdump_genl_ops),
};

static int tcpdump_netlink_module_init(void)
{
	int ret = genl_register_family(&tcpdump_genl_family);

	if (ret)
		pr_info("[%-10s][%-5u] genl_register_family init return %d\n",
			NL_TAG, 381, ret);
	return ret;
}

static void tcpdump_netlink_module_exit(void)
{
	struct notify_client *nc, *ntmp;
	struct inform_client *ic, *itmp;

	spin_lock_bh(&s_notify_list_lock);
	list_for_each_entry_safe(nc, ntmp, &s_notify_list, list) {
		list_del(&nc->list);
		kfree(nc);
	}
	spin_unlock_bh(&s_notify_list_lock);

	spin_lock_bh(&s_inform_list_lock);
	list_for_each_entry_safe(ic, itmp, &s_inform_list, list) {
		list_del(&ic->list);
		kfree(ic);
	}
	spin_unlock_bh(&s_inform_list_lock);

	genl_unregister_family(&tcpdump_genl_family);
}

static int __init tcpdump_enhance_init(void)
{
	int ret;

	ret = nf_register_net_hooks(&init_net, tcpdump_netfilter_ops,
				    ARRAY_SIZE(tcpdump_netfilter_ops));
	if (ret) {
		pr_info("[%-10s][%-5u] nf_register_net_hooks faied, return %d\n",
			LOG_TAG, 425, ret);
		return ret;
	}
	ret = tcpdump_netlink_module_init();
	if (ret) {
		pr_info("[%-10s][%-5u] tcpdump_netlink_module_init faied, return %d\n",
			LOG_TAG, 431, ret);
		nf_unregister_net_hooks(&init_net, tcpdump_netfilter_ops,
					ARRAY_SIZE(tcpdump_netfilter_ops));
		return ret;
	}
	ret = register_netlink_inform(1, handle_netlink_inform);
	if (ret) {
		tcpdump_netlink_module_exit();
		nf_unregister_net_hooks(&init_net, tcpdump_netfilter_ops,
					ARRAY_SIZE(tcpdump_netfilter_ops));
		pr_info("[%-10s][%-5u] Failed to register netlink: %d\n",
			LOG_TAG, 440, ret);
		return ret;
	}
	pr_info("[%-10s][%-5u] init success\n", LOG_TAG, 443);
	return 0;
}

static void __exit tcpdump_enhance_exit(void)
{
	if (s_start_flag == 1)
		timer_delete_sync(&s_check_timeout_timer);
	unregister_netlink_inform(1, handle_netlink_inform);
	tcpdump_netlink_module_exit();
	nf_unregister_net_hooks(&init_net, tcpdump_netfilter_ops,
				ARRAY_SIZE(tcpdump_netfilter_ops));
	pr_info("[%-10s][%-5u] exit success\n", LOG_TAG, 454);
}

module_init(tcpdump_enhance_init);
module_exit(tcpdump_enhance_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("oplus_network_tcpdump_enhance");
