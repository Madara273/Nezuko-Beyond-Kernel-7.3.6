// SPDX-License-Identifier: GPL-2.0-only

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/hashtable.h>
#include <linux/jhash.h>
#include <linux/list.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>
#include <linux/sysctl.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/udp.h>
#include <linux/unaligned.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>
#include <net/ip6_route.h>
#include <net/udp.h>
#include <net/sock.h>
#include <net/inet_sock.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/net_namespace.h>

#include "../include/oplus_network_data_module.h"
#include "oplus_dns_optimizer.h"
#include "oplus_dns_resolv.h"

#define TAG			"oplus_dns_reserve"
#define RESERVE_ENABLE_CMD	704	/* payload case 0x38 */
#define RESERVE_FG_UIDS_CMD	705	/* payload case 0x39 */
#define RESERVE_EVENT		753	/* notify payload case 0x1e */
#define RESERVE_RESENT_MARK	0x1000000
#define RESERVE_MAX_UIDS	10
#define RESERVE_QUERY_TTL_MS	10000
#define RESERVE_QUERY_PERIOD	(10 * HZ)
#define RESERVE_REPORT_PERIOD	(600 * HZ)
#define RESERVE_TEST_DELAY	(HZ / 5)
#define RESERVE_HASH_BITS	15
#define RESERVE_CACHE_MAX	(0x271 * 32)	/* evict while count >> 5 > 0x270 */

#define rsv_dbg(fmt, ...) \
	do { if (s_oplus_dns_reserve_debug) pr_info("[%s]:" fmt, TAG, ##__VA_ARGS__); } while (0)

static int s_dns_reserve_enable;
static int s_oplus_dns_reserve_debug;
static int s_test_mode;
static struct ctl_table_header *s_oplus_dns_reserve_table_hrd;
static struct timer_list s_dns_reserve_query_timer;
static struct timer_list s_dns_reserve_report_timer;

static DEFINE_SPINLOCK(s_dns_reserve_lock);
static u32 s_uids[RESERVE_MAX_UIDS];
static int s_uid_count;

struct reserve_key {
	u32 uid;
	char domain[DNS_DOMAIN_LEN];
};

/* the latest A and AAAA query of a foreground app for one name */
struct dns_reserve_query {
	struct hlist_node node;
	struct reserve_key key;
	u16 txn_a, txn_aaaa;
	struct sk_buff *skb_a, *skb_aaaa;	/* copies, ->sk held */
	u64 time_a, time_aaaa;			/* ms */
};

/* raw answer records of one family */
struct dns_answers {
	u8 *buf;
	int len;
	u16 count;
};

struct dns_reserve_cache {
	struct hlist_node node;
	struct reserve_key key;
	struct dns_answers a, aaaa;
	struct list_head lru;
	u64 create_time;			/* ms */
};

static DEFINE_HASHTABLE(s_dns_reserve_query_map, RESERVE_HASH_BITS);
static DEFINE_HASHTABLE(s_dns_reserve_cache_map, RESERVE_HASH_BITS);
static LIST_HEAD(s_cache_lru_list);
static int s_cache_addr_count;

static u32 s_hit_times, s_deleted_cache_count;
static u64 s_cache_lifetime_total_ms;

/* what parse_dns_data extracts */
struct reserve_dns_info {
	u16 type;
	u16 txn_id;
	bool has_answer;
	const u8 *answers;		/* answer section start */
	int answers_len;		/* up to and including the first A/AAAA */
	u16 answers_count;
};

static u64 rsv_now_ms(void)
{
	struct timespec64 ts;

	ktime_get_raw_ts64(&ts);
	return ts.tv_sec * MSEC_PER_SEC + ts.tv_nsec / NSEC_PER_MSEC;
}

static u32 dns_key_hash(const struct reserve_key *key)
{
	return jhash(key->domain, strnlen(key->domain, DNS_DOMAIN_LEN), key->uid);
}

static bool uid_is_foreground(u32 uid)
{
	bool ret = false;
	int i;

	spin_lock_bh(&s_dns_reserve_lock);
	for (i = 0; i < s_uid_count; i++)
		if (s_uids[i] == uid) {
			ret = true;
			break;
		}
	spin_unlock_bh(&s_dns_reserve_lock);
	return ret;
}

static void rsv_free_skb(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;

	if (!skb)
		return;
	if (skb->sk)
		sock_put(skb->sk);
	skb->sk = NULL;
	kfree_skb(skb);
	*pskb = NULL;
}

static void remove_query_node_locked(struct dns_reserve_query *q)
{
	rsv_free_skb(&q->skb_a);
	rsv_free_skb(&q->skb_aaaa);
	hash_del(&q->node);
	kfree(q);
}

static void remove_cache_node_locked(struct dns_reserve_cache *c)
{
	u64 now = rsv_now_ms();

	if (c->create_time && c->create_time <= now) {
		s_cache_lifetime_total_ms += now - c->create_time;
		s_deleted_cache_count++;
	}
	list_del(&c->lru);
	if (c->a.buf) {
		kfree(c->a.buf);
		s_cache_addr_count--;
		rsv_dbg("remove_cache_node_locked: uid:%d, domain:%s, type:A, s_cache_addr_count:%d\n",
			c->key.uid, c->key.domain, s_cache_addr_count);
	}
	if (c->aaaa.buf) {
		kfree(c->aaaa.buf);
		s_cache_addr_count--;
		rsv_dbg("remove_cache_node_locked: uid:%d, domain:%s, type:AAAA, s_cache_addr_count:%d\n",
			c->key.uid, c->key.domain, s_cache_addr_count);
	}
	hash_del(&c->node);
	kfree(c);
}

static struct dns_reserve_query *find_query_locked(const struct reserve_key *key)
{
	struct dns_reserve_query *q;

	hash_for_each_possible(s_dns_reserve_query_map, q, node, dns_key_hash(key))
		if (q->key.uid == key->uid && !strcmp(q->key.domain, key->domain))
			return q;
	return NULL;
}

static struct dns_reserve_cache *find_cache_locked(const struct reserve_key *key)
{
	struct dns_reserve_cache *c;

	hash_for_each_possible(s_dns_reserve_cache_map, c, node, dns_key_hash(key))
		if (c->key.uid == key->uid && !strcmp(c->key.domain, key->domain))
			return c;
	return NULL;
}

/* ---- parsing ---------------------------------------------------------------- */

static int parse_dns_data(struct sk_buff *skb, struct reserve_key *key,
			  struct reserve_dns_info *info, bool response)
{
	const u8 *dns, *eom, *an;
	struct udphdr *uh;
	ns_msg msg;
	ns_rr *rr;
	int dlen, n, i, ret = -1;

	if (skb_linearize(skb)) {
		rsv_dbg("parse_dns_data: skb linearize failed\n");
		return -1;
	}
	uh = udp_hdr(skb);
	dlen = ntohs(uh->len) - (int)sizeof(*uh);
	if (dlen <= 0)
		return -1;
	dns = (const u8 *)(uh + 1);
	eom = dns + dlen;
	rr = kzalloc(sizeof(*rr), GFP_ATOMIC);
	if (!rr)
		return -1;

	if (ns_initparse(dns, dlen, &msg) < 0 || ns_msg_count(msg, ns_s_qd) != 1 ||
	    !!(msg._flags & 0x8000) != response || ns_parserr(&msg, ns_s_qd, 0, rr) < 0)
		goto out;
	if (rr->type != ns_t_a && rr->type != ns_t_aaaa)
		goto out;
	if (dn_expand(dns, eom, dns + NS_HFIXEDSZ, key->domain, DNS_DOMAIN_LEN) <= 0)
		goto out;
	info->type = rr->type;
	info->txn_id = ns_msg_id(msg);
	info->has_answer = false;

	if (response) {
		/* the answer section, up to the first A/AAAA record */
		n = ns_skiprr(dns + NS_HFIXEDSZ, eom, ns_s_qd, ns_msg_count(msg, ns_s_qd));
		if (n < 0)
			goto out;
		an = dns + NS_HFIXEDSZ + n;
		if (ns_skiprr(an, eom, ns_s_an, ns_msg_count(msg, ns_s_an)) < 0)
			goto out;
		for (i = 1; i <= ns_msg_count(msg, ns_s_an); i++) {
			if (ns_parserr(&msg, ns_s_an, i - 1, rr) < 0)
				goto out;
			if ((rr->type == ns_t_a && rr->rdlength == 4) ||
			    (rr->type == ns_t_aaaa && rr->rdlength == 16)) {
				n = ns_skiprr(an, eom, ns_s_an, i);
				if (n < 0) {
					rsv_dbg("parse_dns_data: downlink_stat: ns_skiprr err\n");
					goto out;
				}
				info->has_answer = true;
				info->answers = an;
				info->answers_len = n;
				info->answers_count = i;
				break;
			}
		}
	}
	rsv_dbg("parse_dns_data: %s: uid=%d, domain=%s, type=%d, trans_id=%04x\n",
		response ? "downlink_stat" : "uplink_stat", key->uid, key->domain,
		info->type, info->txn_id);
	ret = 0;
out:
	kfree(rr);
	return ret;
}

/* ---- building the cached answer ------------------------------------------ */

/*
 * Answer @query from cache: keep its header and question only (dropping
 * e.g. an EDNS OPT record, which the original left in front of the
 * answers), append @ans, swap addresses and ports, fix lengths/checksums.
 */
static struct sk_buff *build_dns_response(struct sk_buff *query,
					  const struct dns_answers *ans)
{
	unsigned int udp_off, qend;
	struct sk_buff *skb;
	struct udphdr *uh;
	__be16 app_port;
	u8 *dns;
	int n, udp_len;

	uh = udp_hdr(query);
	dns = (u8 *)(uh + 1);
	n = dn_skipname(dns + NS_HFIXEDSZ, (u8 *)uh + ntohs(uh->len));
	if (n < 0)
		return NULL;
	qend = NS_HFIXEDSZ + n + NS_QFIXEDSZ;
	udp_off = skb_transport_offset(query);

	skb = skb_copy_expand(query, skb_headroom(query), ans->len + skb_tailroom(query),
			      GFP_ATOMIC);
	if (!skb)
		return NULL;
	skb->dev = NULL;
	skb_trim(skb, udp_off + sizeof(*uh) + qend);
	skb_put_data(skb, ans->buf, ans->len);
	skb_reset_mac_header(skb);

	udp_len = skb->len - udp_off;
	if (skb->protocol == htons(ETH_P_IPV6)) {
		struct ipv6hdr *ip6h = ipv6_hdr(skb);

		swap(ip6h->saddr, ip6h->daddr);
		ip6h->payload_len = htons(udp_len);
	} else {
		struct iphdr *iph = ip_hdr(skb);

		swap(iph->saddr, iph->daddr);
		iph->tot_len = htons(skb->len - skb_network_offset(skb));
		ip_send_check(iph);
	}

	uh = udp_hdr(skb);
	app_port = uh->source;
	uh->source = htons(53);
	uh->dest = app_port;
	uh->len = htons(udp_len);
	uh->check = 0;
	dns = (u8 *)(uh + 1);
	dns[2] = 0x81;				/* QR | RD */
	dns[3] = 0x80;				/* RA, NOERROR */
	put_unaligned_be16(ans->count, dns + 6);
	memset(dns + 8, 0, 4);			/* no authority/additional */

	if (skb->protocol == htons(ETH_P_IPV6))
		uh->check = csum_ipv6_magic(&ipv6_hdr(skb)->saddr, &ipv6_hdr(skb)->daddr,
					    udp_len, IPPROTO_UDP, csum_partial(uh, udp_len, 0));
	else
		uh->check = csum_tcpudp_magic(ip_hdr(skb)->saddr, ip_hdr(skb)->daddr,
					      udp_len, IPPROTO_UDP, csum_partial(uh, udp_len, 0));
	if (!uh->check)
		uh->check = CSUM_MANGLED_0;
	nf_ct_attach(skb, query);
	return skb;
}

static void send_response_skb(struct sk_buff *skb, struct sock *sk)
{
	struct net *net = sock_net(sk);
	int ret;

	skb->mark |= RESERVE_RESENT_MARK;
	if (skb->protocol == htons(ETH_P_IPV6)) {
		if (ip6_route_me_harder(net, sk, skb)) {
			kfree_skb(skb);
			return;
		}
		ret = ip6_local_out(net, sk, skb);
		pr_info("[%s]:send_response_skb v6 ret=%d\n", TAG, ret);
	} else {
		if (ip_route_me_harder(net, sk, skb, RTN_UNSPEC)) {
			kfree_skb(skb);
			return;
		}
		ret = ip_local_out(net, sk, skb);
		pr_info("[%s]:send_response_skb v4 ret=%d\n", TAG, ret);
	}
}

int request_dns_reserve(const char *domain, size_t len, u32 uid, u16 type)
{
	struct reserve_key key = { .uid = uid };
	struct dns_reserve_query *q;
	struct dns_reserve_cache *c;
	const struct dns_answers *ans;
	struct sk_buff *query, *rsp = NULL;
	struct sock *sk = NULL;

	if (!s_dns_reserve_enable) {
		rsv_dbg("request_dns_reserve: dns reserve is disable\n");
		return -1;
	}
	if (!domain || !len || (type != ns_t_a && type != ns_t_aaaa)) {
		rsv_dbg("request_dns_reserve: param is invalid\n");
		return -1;
	}
	if (!uid_is_foreground(uid)) {
		rsv_dbg("request_dns_reserve: uid is not foreground\n");
		return -1;
	}
	if (len >= DNS_DOMAIN_LEN) {
		rsv_dbg("request_dns_reserve: domain length is too long\n");
		return -1;
	}
	memcpy(key.domain, domain, len);

	spin_lock_bh(&s_dns_reserve_lock);
	c = find_cache_locked(&key);
	q = find_query_locked(&key);
	if (!c || !q) {
		pr_info("[%s]:request_dns_reserve: cache or query is not found\n", TAG);
		spin_unlock_bh(&s_dns_reserve_lock);
		return -1;
	}
	query = type == ns_t_a ? q->skb_a : q->skb_aaaa;
	ans = type == ns_t_a ? &c->a : &c->aaaa;
	if (query && query->sk && ans->buf && ans->len > 0) {
		rsp = build_dns_response(query, ans);
		if (rsp) {
			sk = query->sk;
			sock_hold(sk);
		}
	}
	spin_unlock_bh(&s_dns_reserve_lock);
	if (!rsp)
		return -1;

	send_response_skb(rsp, sk);
	sock_put(sk);
	spin_lock_bh(&s_dns_reserve_lock);
	s_hit_times++;
	spin_unlock_bh(&s_dns_reserve_lock);
	rsv_dbg("request_dns_reserve: send response, uid=%d, domain=%s, type=%d\n",
		uid, key.domain, type);
	return 0;
}

/* ---- uplink: keep queries --------------------------------------------------- */

static void oplus_dns_reserve_uplink_stat(struct sk_buff *skb, struct sock *sk)
{
	struct reserve_key key = {};
	struct reserve_dns_info info;
	struct dns_reserve_query *q;
	struct sk_buff *copy;
	u32 uid;

	if (!sk || !sk_fullsock(sk) || !sk->sk_socket)
		return;
	uid = __kuid_val(sk->sk_uid);
	if (!uid || !uid_is_foreground(uid))
		return;
	key.uid = uid;
	if (parse_dns_data(skb, &key, &info, false))
		return;

	spin_lock_bh(&s_dns_reserve_lock);
	q = find_query_locked(&key);
	if (!q) {
		q = kzalloc(sizeof(*q), GFP_ATOMIC);
		if (!q)
			goto out;
		q->key = key;
		hash_add(s_dns_reserve_query_map, &q->node, dns_key_hash(&key));
	}
	copy = skb_copy(skb, GFP_ATOMIC);
	if (copy) {
		copy->dev = NULL;
		nf_reset_ct(copy);
		nf_ct_set(copy, NULL, IP_CT_UNTRACKED);
		sock_hold(sk);
		copy->sk = sk;
	}
	if (info.type == ns_t_aaaa) {
		rsv_free_skb(&q->skb_aaaa);
		q->skb_aaaa = copy;
		q->time_aaaa = rsv_now_ms();
		q->txn_aaaa = info.txn_id;
	} else {
		rsv_free_skb(&q->skb_a);
		q->skb_a = copy;
		q->time_a = rsv_now_ms();
		q->txn_a = info.txn_id;
	}
	rsv_dbg("upsert_query_node_locked: uid=%d, domain=%s, type=%d, trans_id=%04x\n",
		uid, key.domain, info.type, info.txn_id);
out:
	spin_unlock_bh(&s_dns_reserve_lock);
}

/* ---- downlink: cache answers ------------------------------------------------ */

static void cache_lru_update_locked(struct dns_reserve_cache *c, u16 type)
{
	bool fresh = list_empty(&c->lru);

	list_move_tail(&c->lru, &s_cache_lru_list);
	rsv_dbg("cache_lru_update_locked: %s lru tail uid=%d, domain=%s, type=%d\n",
		fresh ? "add to" : "move to", c->key.uid, c->key.domain, type);
}

static void upsert_cache_answers_locked(const struct reserve_key *key,
					const struct reserve_dns_info *info)
{
	struct dns_reserve_cache *c = find_cache_locked(key);
	struct dns_answers *ans;

	if (!c) {
		c = kzalloc(sizeof(*c), GFP_ATOMIC);
		if (!c)
			return;
		c->key = *key;
		INIT_LIST_HEAD(&c->lru);
		c->create_time = rsv_now_ms();
		hash_add(s_dns_reserve_cache_map, &c->node, dns_key_hash(key));
		rsv_dbg("upsert_cache_answers_locked: insert cache node\n");
	}
	ans = info->type == ns_t_aaaa ? &c->aaaa : &c->a;
	if (ans->buf) {
		kfree(ans->buf);
		s_cache_addr_count--;
	}
	ans->buf = kmemdup(info->answers, info->answers_len, GFP_ATOMIC);
	if (!ans->buf) {
		ans->len = 0;
		ans->count = 0;
		return;
	}
	ans->len = info->answers_len;
	ans->count = info->answers_count;
	s_cache_addr_count++;
	cache_lru_update_locked(c, info->type);
	rsv_dbg("upsert_cache_answers_locked insert new answers: uid=%d, domain=%s, answers_len=%d, answers_count=%d, s_cache_addr_count=%d\n",
		key->uid, key->domain, ans->len, ans->count, s_cache_addr_count);

	while (s_cache_addr_count >= RESERVE_CACHE_MAX && !list_empty(&s_cache_lru_list)) {
		remove_cache_node_locked(list_first_entry(&s_cache_lru_list,
							  struct dns_reserve_cache, lru));
		rsv_dbg("cache_capacity_check_locked: remove cache node\n");
	}
}

/* test mode: answer from cache shortly, as fast retransmit would */
struct dns_send_work {
	struct delayed_work work;
	struct list_head list;		/* s_send_works, for unload */
	u32 uid;
	char domain[DNS_DOMAIN_LEN];
	u16 type;
};

static LIST_HEAD(s_send_works);

static void dns_send_work_fn(struct work_struct *work)
{
	struct dns_send_work *w = container_of(to_delayed_work(work),
					       struct dns_send_work, work), *it;

	request_dns_reserve(w->domain, strnlen(w->domain, DNS_DOMAIN_LEN), w->uid, w->type);
	/* free ourselves unless unload has already taken the list */
	spin_lock_bh(&s_dns_reserve_lock);
	list_for_each_entry(it, &s_send_works, list) {
		if (it == w) {
			list_del(&w->list);
			kfree(w);
			break;
		}
	}
	spin_unlock_bh(&s_dns_reserve_lock);
}

/* returns false when the real answer must be dropped (test mode) */
static bool oplus_dns_reserve_downlink_stat(struct sk_buff *skb, struct sock *sk)
{
	struct reserve_key key = {};
	struct reserve_dns_info info;
	struct dns_reserve_query *q;
	struct dns_reserve_cache *c;
	struct dns_send_work *w;
	bool cached;
	u32 uid;

	if (skb->mark & RESERVE_RESENT_MARK) {
		rsv_dbg("oplus_dns_reserve_downlink_stat: skb enter multiple times\n");
		return true;
	}
	if (!sk || !sk_fullsock(sk) || !sk->sk_socket)
		return true;
	uid = __kuid_val(sk->sk_uid);
	if (!uid || !uid_is_foreground(uid))
		return true;
	key.uid = uid;
	if (parse_dns_data(skb, &key, &info, true))
		return true;

	if (s_test_mode) {
		spin_lock_bh(&s_dns_reserve_lock);
		c = find_cache_locked(&key);
		cached = c && (info.type == ns_t_aaaa ?
			       c->aaaa.buf && c->aaaa.count : c->a.buf && c->a.count);
		spin_unlock_bh(&s_dns_reserve_lock);
		if (cached) {
			w = kzalloc(sizeof(*w), GFP_ATOMIC);
			if (w) {
				INIT_DELAYED_WORK(&w->work, dns_send_work_fn);
				w->uid = uid;
				w->type = info.type;
				strscpy(w->domain, key.domain, sizeof(w->domain));
				spin_lock_bh(&s_dns_reserve_lock);
				list_add(&w->list, &s_send_works);
				spin_unlock_bh(&s_dns_reserve_lock);
				queue_delayed_work(system_wq, &w->work, RESERVE_TEST_DELAY);
			}
			return false;
		}
	}

	spin_lock_bh(&s_dns_reserve_lock);
	q = find_query_locked(&key);
	if (q) {
		if (info.type == ns_t_a && q->txn_a == info.txn_id) {
			rsv_dbg("oplus_dns_reserve_downlink_stat: uid=%d, domain=%s, type=A, trans_id=%04x, remove A skb\n",
				uid, key.domain, info.txn_id);
			rsv_free_skb(&q->skb_a);
		}
		if (info.type == ns_t_aaaa && q->txn_aaaa == info.txn_id) {
			rsv_dbg("oplus_dns_reserve_downlink_stat: uid=%d, domain=%s, type=AAAA, trans_id=%04x, remove AAAA skb\n",
				uid, key.domain, info.txn_id);
			rsv_free_skb(&q->skb_aaaa);
		}
		if (!q->skb_a && !q->skb_aaaa) {
			rsv_dbg("oplus_dns_reserve_downlink_stat: uid=%d, domain=%s query end, remove query node\n",
				uid, key.domain);
			remove_query_node_locked(q);
		}
	}
	if (info.has_answer && info.answers_len > 0 && info.answers_count)
		upsert_cache_answers_locked(&key, &info);
	else
		rsv_dbg("oplus_dns_reserve_downlink_stat: uid=%d, domain=%s, no valid answers\n",
			uid, key.domain);
	spin_unlock_bh(&s_dns_reserve_lock);
	return true;
}

/* ---- hooks ------------------------------------------------------------------- */

/* the app socket of a port-53 UDP packet */
static struct sock *rsv_dns_sock(struct sk_buff *skb, bool v6, bool uplink)
{
	struct sock *sk = skb_to_full_sk(skb);
	struct net *net = dev_net(skb->dev);
	struct udphdr *uh = udp_hdr(skb);

	if (sk)
		return sk;
	if (v6)
		return __udp6_lib_lookup(net, &ipv6_hdr(skb)->saddr, uh->source,
					 &ipv6_hdr(skb)->daddr, uh->dest, inet6_iif(skb),
					 0, &udp_table, skb);
	return __udp4_lib_lookup(net, ip_hdr(skb)->saddr, uh->source,
				 ip_hdr(skb)->daddr, uh->dest, inet_iif(skb), 0,
				 &udp_table, skb);
}

static bool rsv_dns_check(struct sk_buff *skb, bool v6, bool uplink)
{
	struct udphdr *uh;
	u8 proto;

	if (!skb || !s_dns_reserve_enable || !skb->dev)
		return false;
	if (v6 ? skb->protocol != htons(ETH_P_IPV6) : skb->protocol != htons(ETH_P_IP))
		return false;
	proto = v6 ? ipv6_hdr(skb)->nexthdr : ip_hdr(skb)->protocol;
	if (proto != IPPROTO_UDP)
		return false;
	uh = udp_hdr(skb);
	return (uplink ? uh->dest : uh->source) == htons(53);
}

static unsigned int oplus_dns_reserve_local_in_hook4(void *priv, struct sk_buff *skb,
						     const struct nf_hook_state *state)
{
	if (rsv_dns_check(skb, false, false) &&
	    !oplus_dns_reserve_downlink_stat(skb, rsv_dns_sock(skb, false, false)))
		return NF_DROP;
	return NF_ACCEPT;
}

static unsigned int oplus_dns_reserve_local_in_hook6(void *priv, struct sk_buff *skb,
						     const struct nf_hook_state *state)
{
	if (rsv_dns_check(skb, true, false) &&
	    !oplus_dns_reserve_downlink_stat(skb, rsv_dns_sock(skb, true, false)))
		return NF_DROP;
	return NF_ACCEPT;
}

static unsigned int oplus_dns_reserve_postrouting_hook4(void *priv, struct sk_buff *skb,
							const struct nf_hook_state *state)
{
	if (rsv_dns_check(skb, false, true))
		oplus_dns_reserve_uplink_stat(skb, rsv_dns_sock(skb, false, true));
	return NF_ACCEPT;
}

static unsigned int oplus_dns_reserve_postrouting_hook6(void *priv, struct sk_buff *skb,
							const struct nf_hook_state *state)
{
	if (rsv_dns_check(skb, true, true))
		oplus_dns_reserve_uplink_stat(skb, rsv_dns_sock(skb, true, true));
	return NF_ACCEPT;
}

static const struct nf_hook_ops oplus_dns_reserve_netfilter_ops[] = {
	{ .hook = oplus_dns_reserve_local_in_hook4, .pf = NFPROTO_IPV4,
	  .hooknum = NF_INET_LOCAL_IN, .priority = 1 },
	{ .hook = oplus_dns_reserve_local_in_hook6, .pf = NFPROTO_IPV6,
	  .hooknum = NF_INET_LOCAL_IN, .priority = 1 },
	{ .hook = oplus_dns_reserve_postrouting_hook4, .pf = NFPROTO_IPV4,
	  .hooknum = NF_INET_POST_ROUTING, .priority = 1 },
	{ .hook = oplus_dns_reserve_postrouting_hook6, .pf = NFPROTO_IPV6,
	  .hooknum = NF_INET_POST_ROUTING, .priority = 1 },
};

/* ---- timers ------------------------------------------------------------------ */

/* drop query copies older than 10 s, and nodes left without any */
static void dns_reserve_query_timeout_timer_fn(struct timer_list *t)
{
	struct dns_reserve_query *q;
	struct hlist_node *tmp;
	u64 now = rsv_now_ms();
	int bkt;

	spin_lock_bh(&s_dns_reserve_lock);
	hash_for_each_safe(s_dns_reserve_query_map, bkt, tmp, q, node) {
		if (q->skb_a && now - q->time_a >= RESERVE_QUERY_TTL_MS) {
			rsv_dbg("dns_reserve_query_timeout_timer_fn: uid=%d, domain=%s, type=A, trans_id=%04x timeout, remove A skb\n",
				q->key.uid, q->key.domain, q->txn_a);
			rsv_free_skb(&q->skb_a);
		}
		if (q->skb_aaaa && now - q->time_aaaa >= RESERVE_QUERY_TTL_MS) {
			rsv_dbg("dns_reserve_query_timeout_timer_fn: uid=%d, domain=%s, type=AAAA, trans_id=%04x timeout, remove AAAA skb\n",
				q->key.uid, q->key.domain, q->txn_aaaa);
			rsv_free_skb(&q->skb_aaaa);
		}
		if (!q->skb_a && !q->skb_aaaa) {
			rsv_dbg("dns_reserve_query_timeout_timer_fn: uid=%d, domain=%s timeout, remove query node\n",
				q->key.uid, q->key.domain);
			remove_query_node_locked(q);
		}
	}
	spin_unlock_bh(&s_dns_reserve_lock);
	mod_timer(&s_dns_reserve_query_timer, jiffies + RESERVE_QUERY_PERIOD);
}

typedef struct {
	ProtobufCMessage base;
	u32 hit_times;			/* +0x18 */
	u32 deleted_cache_count;	/* +0x1c */
	u64 cache_lifetime_total_ms;	/* +0x20 */
} NetlinkProtoNotifyDnsReserveRecord;

typedef struct {
	ProtobufCMessage base;
	NetlinkProtoMessageHeader *header;
	u32 payload_case;
	void *payload;
} NetlinkProtoNotifyMessage;

extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_dns_reserve_record__descriptor;

static void dns_reserve_report_timer_fn(struct timer_list *t)
{
	NetlinkProtoNotifyDnsReserveRecord rec = {
		.base = { .descriptor = &netlink__proto__notify_dns_reserve_record__descriptor },
	};
	NetlinkProtoMessageHeader header = {
		.base = { .descriptor = &netlink__proto__message_header__descriptor },
		.type = RESERVE_EVENT,
	};
	NetlinkProtoNotifyMessage msg = {
		.base = { .descriptor = &netlink__proto__notify_message__descriptor },
		.header = &header,
		.payload_case = 0x1e,
		.payload = &rec,
	};
	size_t len;
	void *buf;

	spin_lock_bh(&s_dns_reserve_lock);
	rec.hit_times = s_hit_times;
	rec.deleted_cache_count = s_deleted_cache_count;
	rec.cache_lifetime_total_ms = s_cache_lifetime_total_ms;
	s_hit_times = s_deleted_cache_count = 0;
	s_cache_lifetime_total_ms = 0;
	spin_unlock_bh(&s_dns_reserve_lock);

	rsv_dbg("report_dns_reserve_data\n");
	len = netlink__proto__notify_message__get_packed_size(&msg);
	buf = kzalloc(len, GFP_ATOMIC);
	if (buf) {
		len = netlink__proto__notify_message__pack(&msg, buf);
		notify_netlink_event(buf, len);
		kfree(buf);
		pr_info("[%s]:report_dns_reserve_data: success, hit_times=%u, total_lifetime_ms=%llu, deleted_cache_count=%u\n",
			TAG, rec.hit_times, rec.cache_lifetime_total_ms, rec.deleted_cache_count);
	} else {
		pr_info("[%s]:report_dns_reserve_data: kzalloc buffer failed!\n", TAG);
	}
	mod_timer(&s_dns_reserve_report_timer, jiffies + RESERVE_REPORT_PERIOD);
}

/* ---- control ------------------------------------------------------------------ */

struct reserve_enable_info {
	ProtobufCMessage base;
	u32 enable;			/* +0x18 */
};

struct reserve_fg_uids_info {
	ProtobufCMessage base;
	size_t n_uid;			/* +0x18 */
	u32 *uid;			/* +0x20 */
};

static int request_set_dns_reserve_enable_fun(u32 cmd, NetlinkProtoRequestMessage *req_v,
					      char **out_buf, u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct reserve_enable_info *in = req->payload;

	if (req->payload_case != 0x38 || !in)
		return 3;
	s_dns_reserve_enable = in->enable;
	pr_info("[%s]:request_set_dns_reserve_enable_fun: %d\n\n", TAG, s_dns_reserve_enable);
	return 0;
}

static int request_set_dns_reserve_fg_uids_fun(u32 cmd, NetlinkProtoRequestMessage *req_v,
					       char **out_buf, u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct reserve_fg_uids_info *in = req->payload;
	struct dns_reserve_query *q;
	struct hlist_node *tmp;
	int n, i, bkt;

	if (!s_dns_reserve_enable) {
		pr_info("[%s]:request_set_dns_reserve_fg_uids_fun: dns reserve is disabled\n", TAG);
		return 3;
	}
	if (req->payload_case != 0x39 || !in)
		return 3;
	n = in->n_uid;
	if (n > RESERVE_MAX_UIDS) {
		pr_info("[%s]:request_set_dns_reserve_fg_uids_fun: n_uid is too large, set to %d\n",
			TAG, RESERVE_MAX_UIDS);
		n = RESERVE_MAX_UIDS;
	}
	if (n < 0 || (n && !in->uid))
		n = 0;

	spin_lock_bh(&s_dns_reserve_lock);
	memset(s_uids, 0, sizeof(s_uids));
	for (i = 0; i < n; i++) {
		s_uids[i] = in->uid[i];
		pr_info("[%s]:request_set_dns_reserve_fg_uids_fun: add uid %d\n", TAG, s_uids[i]);
	}
	s_uid_count = n;
	/* forget queries of apps that left the foreground */
	hash_for_each_safe(s_dns_reserve_query_map, bkt, tmp, q, node) {
		for (i = 0; i < n; i++)
			if (s_uids[i] == q->key.uid)
				break;
		if (i < n)
			continue;
		rsv_dbg("request_set_dns_reserve_fg_uids_fun: remove query node for uid %d\n",
			q->key.uid);
		remove_query_node_locked(q);
	}
	spin_unlock_bh(&s_dns_reserve_lock);
	return 0;
}

static void data_free(void *data)
{
	kfree(data);
}

static struct ctl_table oplus_dns_reserve_sysctl_table[] = {
	{
		.procname	= "s_debug",
		.data		= &s_oplus_dns_reserve_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "test_mode",
		.data		= &s_test_mode,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};

int oplus_dns_reserve_init(void)
{
	int ret;

	ret = nf_register_net_hooks(&init_net, oplus_dns_reserve_netfilter_ops,
				    ARRAY_SIZE(oplus_dns_reserve_netfilter_ops));
	if (ret) {
		pr_info("[%s]:register oplus_dns_reserve_netfilter_ops fail, ret=%d\n\n", TAG, ret);
		return ret;
	}
	ret = register_netlink_request(RESERVE_ENABLE_CMD, request_set_dns_reserve_enable_fun,
				       data_free);
	if (ret) {
		pr_info("[%s]:register_netlink_request request_set_dns_reserve_enable failed, ret=%d\n\n",
			TAG, ret);
		goto err_hooks;
	}
	ret = register_netlink_request(RESERVE_FG_UIDS_CMD, request_set_dns_reserve_fg_uids_fun,
				       data_free);
	if (ret) {
		pr_info("[%s]:register_netlink_request request_set_dns_reserve_fg_uids  failed, ret=%d\n\n",
			TAG, ret);
		unregister_netlink_request(RESERVE_ENABLE_CMD);
		goto err_hooks;
	}
	s_oplus_dns_reserve_table_hrd = register_net_sysctl(&init_net, "net/oplus_dns_reserve",
							    oplus_dns_reserve_sysctl_table);
	if (!s_oplus_dns_reserve_table_hrd)
		pr_info("[%s]:register s_oplus_dns_reserve_table_hrd fail!\n\n", TAG);
	timer_setup(&s_dns_reserve_query_timer, dns_reserve_query_timeout_timer_fn, 0);
	mod_timer(&s_dns_reserve_query_timer, jiffies + RESERVE_QUERY_PERIOD);
	timer_setup(&s_dns_reserve_report_timer, dns_reserve_report_timer_fn, 0);
	mod_timer(&s_dns_reserve_report_timer, jiffies + RESERVE_REPORT_PERIOD);
	pr_info("[%s]:dns reserve module initialized successfully\n\n", TAG);
	return 0;

err_hooks:
	nf_unregister_net_hooks(&init_net, oplus_dns_reserve_netfilter_ops,
				ARRAY_SIZE(oplus_dns_reserve_netfilter_ops));
	return ret;
}

void oplus_dns_reserve_exit(void)
{
	struct dns_reserve_query *q;
	struct dns_reserve_cache *c;
	struct dns_send_work *w, *wtmp;
	struct hlist_node *tmp;
	LIST_HEAD(works);
	int bkt;

	nf_unregister_net_hooks(&init_net, oplus_dns_reserve_netfilter_ops,
				ARRAY_SIZE(oplus_dns_reserve_netfilter_ops));
	unregister_netlink_request(RESERVE_ENABLE_CMD);
	unregister_netlink_request(RESERVE_FG_UIDS_CMD);
	timer_delete_sync(&s_dns_reserve_query_timer);
	timer_delete_sync(&s_dns_reserve_report_timer);
	spin_lock_bh(&s_dns_reserve_lock);
	list_splice_init(&s_send_works, &works);
	spin_unlock_bh(&s_dns_reserve_lock);
	list_for_each_entry_safe(w, wtmp, &works, list) {
		cancel_delayed_work_sync(&w->work);
		kfree(w);
	}
	spin_lock_bh(&s_dns_reserve_lock);
	hash_for_each_safe(s_dns_reserve_query_map, bkt, tmp, q, node)
		remove_query_node_locked(q);
	hash_for_each_safe(s_dns_reserve_cache_map, bkt, tmp, c, node)
		remove_cache_node_locked(c);
	spin_unlock_bh(&s_dns_reserve_lock);
	if (s_oplus_dns_reserve_table_hrd) {
		unregister_net_sysctl_table(s_oplus_dns_reserve_table_hrd);
		s_oplus_dns_reserve_table_hrd = NULL;
	}
	pr_info("[%s]:dns reserve module exit.\n\n", TAG);
}
