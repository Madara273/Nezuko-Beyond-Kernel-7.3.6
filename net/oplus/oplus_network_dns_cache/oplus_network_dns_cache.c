// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/udp.h>
#include <linux/sysctl.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <net/sock.h>
#include <net/net_namespace.h>

#include "../include/oplus_network_data_module.h"

#define LOG_TAG			"oplus_dns_cache"
#define DNS_CACHE_REQ_CMD	440	/* 0x1b8: enable/disable */
#define DNS_CACHE_EVENTID	31	/* MessageHeader.type */
#define DNS_REPORT_MAX		50
#define DNS_NOTIFY_MAX_PER_SEC	100
#define DNS_REPORT_INTERVAL_MS	5000	/* "s_dpi_duration" */
#define DNS_MAX_LINEAR		500
#define DNS_NAME_MAX		254	/* question name buffer */
#define DNS_RR_NAME_MAX		1025	/* NS_MAXDNAME, record owner name */

#define dns_log(line, fmt, ...) \
	pr_info("[%-10s][%-5u] " fmt, LOG_TAG, line, ##__VA_ARGS__)

static int s_oplus_dns_cache_debug;
static int s_dns_cache_enable;
static DEFINE_SPINLOCK(s_dns_cache_lock);
static struct timer_list s_check_timeout_timer;
static struct ctl_table_header *oplus_dns_hook_table_hdr;

static u64 notify_msg_last_time;	/* ns, raw monotonic */
static u32 notify_msg_count;
static bool notify_msg_drop_flag;

/* ---- protobuf messages (layouts from the .rodata templates) ------------- */

typedef struct {
	ProtobufCMessage base;
	u32 has_uid;
	u32 uid;
	char *domain;
	u32 has_ttl;
	u64 ttl;
} NetlinkProtoDnsMetaData;		/* 0x38 */

typedef struct {
	ProtobufCMessage base;
	size_t n_dns_meta_data;
	NetlinkProtoDnsMetaData **dns_meta_data;
} NetlinkProtoNotifyDnsMetaData;	/* 0x28 */

typedef struct {
	ProtobufCMessage base;
	NetlinkProtoMessageHeader *header;
	u32 payload_case;		/* 0x14: dns_meta_data */
	NetlinkProtoNotifyDnsMetaData *dns_meta_data;
} NetlinkProtoNotifyMessage;		/* 0x30 */

extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_dns_meta_data__descriptor;
extern void netlink__proto__dns_meta_data__init(NetlinkProtoDnsMetaData *msg);

static NetlinkProtoDnsMetaData *dns_report_array[DNS_REPORT_MAX];
static int dns_report_size;

static void free_dns_metadata(NetlinkProtoDnsMetaData *m)
{
	if (!m)
		return;
	kfree(m->domain);
	kfree(m);
}

/* Flush the queued records to userspace. Called with s_dns_cache_lock held. */
static void report_nas(void)
{
	NetlinkProtoMessageHeader header = {
		.base = { .descriptor = &netlink__proto__message_header__descriptor },
		.type = DNS_CACHE_EVENTID,
	};
	NetlinkProtoNotifyDnsMetaData meta = {
		.base = { .descriptor = &netlink__proto__notify_dns_meta_data__descriptor },
	};
	NetlinkProtoNotifyMessage msg = {
		.base = { .descriptor = &netlink__proto__notify_message__descriptor },
		.header = &header,
		.payload_case = 0x14,
		.dns_meta_data = &meta,
	};
	size_t len;
	void *buf;
	int i;

	dns_log(688, "report nas size: %d, s_dns_cache_enable: %d\n\n",
		dns_report_size, s_dns_cache_enable);
	if (!dns_report_size)
		return;

	meta.n_dns_meta_data = dns_report_size;
	meta.dns_meta_data = kcalloc(dns_report_size, sizeof(*meta.dns_meta_data),
				     GFP_ATOMIC);
	if (!meta.dns_meta_data) {
		dns_log(701, "malloc size %u failed!\n",
			(u32)(dns_report_size * sizeof(*meta.dns_meta_data)));
		goto out;
	}
	for (i = 0; i < dns_report_size; i++) {
		NetlinkProtoDnsMetaData *m = dns_report_array[i];

		if (s_oplus_dns_cache_debug)
			dns_log(707, "%s, %llu, %d\n\n", m->domain, m->ttl, m->uid);
		meta.dns_meta_data[i] = m;
	}

	len = netlink__proto__notify_message__get_packed_size(&msg);
	buf = kzalloc(len, GFP_ATOMIC);
	if (!buf) {
		dns_log(719, "malloc oplus_snapshot_report buffer failed!\n");
	} else {
		len = netlink__proto__notify_message__pack(&msg, buf);
		notify_netlink_event(buf, len);
		kfree(buf);
	}
	kfree(meta.dns_meta_data);
out:
	for (i = 0; i < dns_report_size; i++) {
		free_dns_metadata(dns_report_array[i]);
		dns_report_array[i] = NULL;
	}
	dns_report_size = 0;
}

static void add_dns_metadata(u32 uid, const char *domain, u32 ttl)
{
	NetlinkProtoDnsMetaData *m = kzalloc(sizeof(*m), GFP_ATOMIC);

	if (!m)
		return;
	netlink__proto__dns_meta_data__init(m);
	m->has_uid = 1;
	m->uid = uid;
	m->domain = kstrdup(domain, GFP_ATOMIC);
	if (!m->domain) {
		kfree(m);
		return;
	}
	m->has_ttl = 1;
	m->ttl = ttl;

	spin_lock_bh(&s_dns_cache_lock);
	dns_report_array[dns_report_size++] = m;
	notify_msg_count++;
	if (dns_report_size == DNS_REPORT_MAX)
		report_nas();
	spin_unlock_bh(&s_dns_cache_lock);
}

/* ---- DNS message parsing (libresolv ns_* port) -------------------------- */

/*
 * dn_expand: expand the (possibly compressed) name at @src into dotted form
 * in @dst (@dstlen bytes). Returns the length the name occupies at @src, or
 * -1 on a malformed name. @msg/@eom bound the whole DNS message.
 */
static int dns_expand(const u8 *msg, const u8 *eom, const u8 *src,
		      char *dst, int dstlen)
{
	const u8 *p = src;
	char *d = dst;
	int len = -1, checked = 0, msglen = eom - msg;

	while (checked < msglen) {
		u8 n = *p;

		if (n >= 0x40) {	/* compression pointer */
			int off;

			if (p + 1 >= eom)
				return -1;
			off = ((n & 0x3f) << 8) | p[1];
			if (off >= msglen)
				return -1;
			if (len < 0)
				len = p - src + 2;
			p = msg + off;
		} else if (n == 0) {
			*d = '\0';
			if (len < 0)
				len = p - src + 1;
			return len;
		} else {
			if (d != dst)
				*d++ = '.';
			if (n >= eom - (p + 1) || n >= dst + dstlen - d)
				return -1;
			memcpy(d, p + 1, n);
			d += n;
			p += n + 1;
		}
		checked += 2;	/* loop guard against pointer cycles */
	}
	return -1;
}

/* dn_skipname: length of the encoded name at @p, or -1 */
static int dns_skipname(const u8 *p, const u8 *eom)
{
	const u8 *s = p;

	while (p < eom) {
		u8 n = *p;

		if (n == 0)
			return p - s + 1;
		if (n >= 0xc0)
			return p + 1 < eom ? p - s + 2 : -1;
		if (n >= eom - p)
			return -1;
		p += n + 1;
	}
	return -1;
}

/* skip @count records of a section; question records carry no ttl/rdata */
static const u8 *dns_skiprr(const u8 *p, const u8 *eom, int count, bool question)
{
	while (count--) {
		int n;

		if (p >= eom)
			return NULL;
		n = dns_skipname(p, eom);
		if (n < 0 || eom - p < n + 4)
			return NULL;
		p += n + 4;
		if (!question) {
			u16 rdlen;

			if (eom - p < 6)
				return NULL;
			rdlen = get_unaligned_be16(p + 4);
			if (eom - (p + 6) < rdlen)
				return NULL;
			p += 6 + rdlen;
		}
	}
	return p;
}

/* true while under the per-second record budget */
static bool dns_notify_allowed(void)
{
	struct timespec64 ts;
	u64 now;

	ktime_get_raw_ts64(&ts);
	now = timespec64_to_ns(&ts);
	if (notify_msg_last_time && now - notify_msg_last_time <= NSEC_PER_SEC) {
		if (notify_msg_count <= DNS_NOTIFY_MAX_PER_SEC)
			return true;
		if (!notify_msg_drop_flag) {
			dns_log(808, "notify msg reaches max count.\n");
			notify_msg_drop_flag = true;
		}
		return false;
	}
	if (notify_msg_last_time) {
		notify_msg_count = 0;
		notify_msg_drop_flag = false;
	}
	notify_msg_last_time = now;
	return true;
}

static int parse_lib(struct sk_buff *skb)
{
	char domain[DNS_NAME_MAX];
	char *rrname;
	const struct udphdr *uh;
	const u8 *msg, *eom, *p;
	u16 qdcount, ancount, nscount, arcount;
	int i, n, len, ulen;
	u32 uid;
	struct sock *sk;

	if (!skb)
		return -1;
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk))
		return -1;
	uh = udp_hdr(skb);
	uid = __kuid_val(READ_ONCE(sk->sk_uid));

	ulen = ntohs(uh->len);
	len = ulen - sizeof(*uh);
	if (net_ratelimit() && s_oplus_dns_cache_debug)
		dns_log(773, "response_len:%d\n\n", len);
	if (ulen <= sizeof(*uh) || len < 12)
		return -1;
	msg = (const u8 *)(uh + 1);
	eom = msg + len;

	n = dns_expand(msg, eom, msg + 12, domain, sizeof(domain));
	if (n < 1)
		return -1;
	if (s_oplus_dns_cache_debug)
		dns_log(782, "domain: %s, len = %d\n\n", domain, n);

	/* ns_initparse: the four sections must exactly cover the message */
	qdcount = get_unaligned_be16(msg + 4);
	ancount = get_unaligned_be16(msg + 6);
	nscount = get_unaligned_be16(msg + 8);
	arcount = get_unaligned_be16(msg + 10);
	p = dns_skiprr(msg + 12, eom, qdcount, true);
	p = p ? dns_skiprr(p, eom, ancount, false) : NULL;
	p = p ? dns_skiprr(p, eom, nscount, false) : NULL;
	p = p ? dns_skiprr(p, eom, arcount, false) : NULL;
	if (p != eom) {
		dns_log(788, "dns_cache Error: Failed to parse DNS response for domain\n\n");
		return 1;
	}

	if (net_ratelimit() && s_oplus_dns_cache_debug)
		dns_log(794, "dns_cache Found %d IP address(es) for domain:%s\n\n",
			ancount, domain);
	if (!dns_notify_allowed() || !ancount)
		return 0;

	rrname = kmalloc(DNS_RR_NAME_MAX, GFP_ATOMIC);
	if (!rrname)
		return 1;
	/* ns_parserr over the answer section; record the first A/AAAA */
	p = dns_skiprr(msg + 12, eom, qdcount, true);
	for (i = 0; i < ancount; i++) {
		u16 type, rdlen;
		u32 ttl;

		n = dns_expand(msg, eom, p, rrname, DNS_RR_NAME_MAX);
		if (n < 0 || eom - (p + n) < 10)
			goto bad_rr;
		p += n;
		type = get_unaligned_be16(p);
		ttl = get_unaligned_be32(p + 4);
		rdlen = get_unaligned_be16(p + 8);
		p += 10;
		if (eom - p < rdlen)
			goto bad_rr;
		p += rdlen;

		if (type == 1 /* A */ || type == 28 /* AAAA */) {
			if (net_ratelimit() && s_oplus_dns_cache_debug)
				dns_log(826, "dns_cache name:%s, ttl :%ld\n\n",
					rrname, (long)ttl);
			add_dns_metadata(uid, domain, ttl);
			break;
		}
	}
	kfree(rrname);
	return 0;

bad_rr:
	kfree(rrname);
	dns_log(817, "dns_cache Error: Failed to parse DNS response record for domain\n\n");
	return 1;
}

/* ---- netfilter hook ----------------------------------------------------- */

static unsigned int hfunc(void *priv, struct sk_buff *skb,
			  const struct nf_hook_state *state)
{
	u8 l4proto;

	if (!skb || !s_dns_cache_enable)
		return NF_ACCEPT;
	if (skb->protocol == htons(ETH_P_IPV6))
		l4proto = ipv6_hdr(skb)->nexthdr;
	else if (skb->protocol == htons(ETH_P_IP))
		l4proto = ip_hdr(skb)->protocol;
	else
		return NF_ACCEPT;
	if (l4proto != IPPROTO_UDP || udp_hdr(skb)->source != htons(53) ||
	    skb->data_len > DNS_MAX_LINEAR)
		return NF_ACCEPT;

	if (skb->data_len) {
		if (!__pskb_pull_tail(skb, skb->data_len)) {
			dns_log(660, "sbk linearized faild\n\n");
			return NF_ACCEPT;
		}
		if (s_oplus_dns_cache_debug)
			dns_log(663, "sbk linearized ok\n\n");
	}
	parse_lib(skb);
	return NF_ACCEPT;
}

static struct nf_hook_ops nfho = {
	.hook		= hfunc,
	.pf		= NFPROTO_IPV4,
	.hooknum	= NF_INET_LOCAL_IN,
	.priority	= 1,
};

/* ---- control ------------------------------------------------------------ */

static void dns_report_timeout_fun(struct timer_list *t)
{
	spin_lock_bh(&s_dns_cache_lock);
	if (s_dns_cache_enable)
		report_nas();
	spin_unlock_bh(&s_dns_cache_lock);
	mod_timer(&s_check_timeout_timer,
		  jiffies + msecs_to_jiffies(DNS_REPORT_INTERVAL_MS));
}

/* payload: a string field at +0x20, "1" enables (the original does not
 * check payload_case) */
struct dns_cache_enable_info {
	ProtobufCMessage base;
	u64 _unused18;
	const char *value;
};

static int set_dns_cache_enable(u32 cmd, NetlinkProtoRequestMessage *req_v, char **out_buf,
				u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	const char *v = ((struct dns_cache_enable_info *)req->payload)->value;

	dns_log(854, "set_dns_cache_enable:%s\n\n", v);
	if (v)
		s_dns_cache_enable = !strcmp(v, "1");
	return 0;
}

static void data_free(void *data)
{
	kfree(data);
}

static struct ctl_table oplus_net_hook_sysctl_table[] = {
	{
		.procname	= "s_oplus_dns_cache_debug",
		.data		= &s_oplus_dns_cache_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};

static int __init dns_cache_init(void)
{
	int ret;

	dns_log(866, "loading dns module\n\n");
	dns_log(867, "s_dpi_duration: %llu\n\n", (u64)DNS_REPORT_INTERVAL_MS);

	ret = nf_register_net_hook(&init_net, &nfho);
	if (ret)
		return ret;

	oplus_dns_hook_table_hdr = register_net_sysctl(&init_net,
		"net/oplus_dns_cache", oplus_net_hook_sysctl_table);
	if (!oplus_dns_hook_table_hdr) {
		dns_log(879, "register_net_sysctl faile...\n\n");
		ret = -ENOMEM;
		goto err_hook;
	}

	timer_setup(&s_check_timeout_timer, dns_report_timeout_fun, 0);
	mod_timer(&s_check_timeout_timer,
		  jiffies + msecs_to_jiffies(DNS_REPORT_INTERVAL_MS));

	ret = register_netlink_request(DNS_CACHE_REQ_CMD, set_dns_cache_enable,
				       data_free);
	if (ret) {
		dns_log(886, "register_netlink_request faied, return %d\n", ret);
		goto err_timer;
	}
	return 0;

err_timer:
	timer_delete_sync(&s_check_timeout_timer);
	unregister_net_sysctl_table(oplus_dns_hook_table_hdr);
err_hook:
	nf_unregister_net_hook(&init_net, &nfho);
	return ret;
}

static void __exit dns_cache_exit(void)
{
	if (s_oplus_dns_cache_debug)
		dns_log(895, "unloading dns module\n\n");
	unregister_netlink_request(DNS_CACHE_REQ_CMD);
	nf_unregister_net_hook(&init_net, &nfho);
	if (oplus_dns_hook_table_hdr)
		unregister_net_sysctl_table(oplus_dns_hook_table_hdr);
	timer_delete_sync(&s_check_timeout_timer);

	spin_lock_bh(&s_dns_cache_lock);
	while (dns_report_size)
		free_dns_metadata(dns_report_array[--dns_report_size]);
	spin_unlock_bh(&s_dns_cache_lock);
}

module_init(dns_cache_init);
module_exit(dns_cache_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("oplus_network_dns_cache");
