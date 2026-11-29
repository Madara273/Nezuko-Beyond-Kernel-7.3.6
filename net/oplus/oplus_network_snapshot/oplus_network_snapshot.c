// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/hashtable.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/sysctl.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/icmp.h>
#include <linux/udp.h>
#include <linux/tcp.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/sock.h>
#include <net/inet_sock.h>
#include <net/tcp.h>
#include <net/udp.h>
#include <net/net_namespace.h>

#include "../include/oplus_network_data_module.h"

#define SNAP_TAG		"oplus_network_snapshot"
#define DNS_TAG			"oplus_dns_hook_data"

#define snap_log(line, fmt, ...) \
	pr_info("[%-10s][%-5u] " fmt, SNAP_TAG, line, ##__VA_ARGS__)
#define snap_dbg(line, fmt, ...) \
	do { if (oplus_snapshot_debug) snap_log(line, fmt, ##__VA_ARGS__); } while (0)
#define dns_log(fmt, ...)	pr_info("[%s]:" fmt, DNS_TAG, ##__VA_ARGS__)
#define dns_dbg(fmt, ...) \
	do { if (s_debug) dns_log(fmt, ##__VA_ARGS__); } while (0)

/* OPLUS DPI classifier (exported by the OPLUS network stack) */
extern u64 get_skb_dpi_id(struct sk_buff *skb, int is_out, int is_in);

/* ---- shared protobuf envelope ------------------------------------------- */

typedef struct {
	ProtobufCMessage base;
	NetlinkProtoMessageHeader *header;
	u32 payload_case;
	void *payload;
} NetlinkProtoNotifyMessage;

static void snapshot_notify(u32 event, u32 payload_case, void *payload,
			    bool *sent)
{
	NetlinkProtoMessageHeader header = {
		.base = { .descriptor = &netlink__proto__message_header__descriptor },
		.type = event,
	};
	NetlinkProtoNotifyMessage msg = {
		.base = { .descriptor = &netlink__proto__notify_message__descriptor },
		.header = &header,
		.payload_case = payload_case,
		.payload = payload,
	};
	size_t len = netlink__proto__notify_message__get_packed_size(&msg);
	void *buf = kzalloc(len, GFP_ATOMIC);

	*sent = false;
	if (!buf)
		return;
	len = netlink__proto__notify_message__pack(&msg, buf);
	notify_netlink_event(buf, len);
	kfree(buf);
	*sent = true;
}

/* ======================================================================== */
/* 1. network snapshot                                                      */
/* ======================================================================== */

#define SNAPSHOT_REQ_CMD	401	/* payload case 0x1b */
#define SNAPSHOT_EVENT		402	/* notify payload case 0x11 */
#define SNAPSHOT_IDLE_NS	(5ULL * NSEC_PER_SEC)
#define SNAPSHOT_CHECK_MS	5000
#define SPEED_WINDOW_SLACK_NS	(100 * NSEC_PER_MSEC)
#define RTT_MIN_US		11000

static int oplus_snapshot_debug;
static int s_oplus_snapshot_enable_flag;
static unsigned long s_oplus_snapshot_report_threshold = 50;	/* bps */
static unsigned long s_snapshot_report_interval = 1000;	/* ms */
static unsigned long s_speed_calc_interval = 1000;		/* ms */

/* per-direction counters; the *_rate fields are filled by the speed timer */
struct snap_dir {
	u64 bytes, bps;
	u64 pkts, pps;
	u64 tcp_bytes, tcp_bps;
	u64 tcp_clean_bytes, tcp_clean_bps;
	u64 udp_bytes, udp_bps;
	u64 rtt_sum, rtt_cnt, rtt_avg;		/* ms, outgoing only */
};

/* first unacked outgoing segment of a flow, used to detect stalls */
struct snap_sample {
	u8 idle;			/* 1: no probe outstanding */
	u16 proto;
	u32 saddr[4];			/* v4: host-order address in [0] */
	u32 daddr[4];
	u16 sport, dport;		/* host order */
	u32 seq;
	unsigned long jiffies;
};

enum { DIR_IN, DIR_OUT };

struct snap_stat {
	struct snap_dir dir[2];
	struct snap_sample sample;
	u64 last_calc;			/* ns of the last rate update */
	u64 last_active;		/* ns of the last packet */
};

struct snap_stream {
	struct hlist_node node;
	u64 dpi_id;
	struct snap_stat st;
};

struct snap_uid {
	struct hlist_head streams;
	struct hlist_node node;
	u32 uid;
	struct snap_stat st;
};

struct snap_net {
	struct hlist_head uids;
	struct hlist_node node;
	u32 index;			/* ifindex */
	struct snap_stat st;
};

struct snap_index {
	struct hlist_node node;
	int index;
};

static DEFINE_SPINLOCK(s_network_snapshot_lock);
static HLIST_HEAD(s_net_stat_info_head);
static DEFINE_SPINLOCK(s_network_snapshot_index_lock);
static HLIST_HEAD(s_network_index_head);
static struct timer_list s_snapshot_report_timer;
static struct timer_list s_check_timeout_timer;
static struct ctl_table_header *s_oplus_snapshot_table_hrd;

static u64 snap_now(void)
{
	struct timespec64 ts;

	ktime_get_raw_ts64(&ts);
	return timespec64_to_ns(&ts);
}

/* ---- interface list ------------------------------------------------------ */

static bool snapshot_index_watched(int index)
{
	struct snap_index *i;
	bool ret = false;

	spin_lock_bh(&s_network_snapshot_index_lock);
	hlist_for_each_entry(i, &s_network_index_head, node)
		if (i->index == index) {
			ret = true;
			break;
		}
	spin_unlock_bh(&s_network_snapshot_index_lock);
	return ret;
}

static void snapshot_add_index(int index)
{
	struct snap_index *i;

	spin_lock_bh(&s_network_snapshot_index_lock);
	hlist_for_each_entry(i, &s_network_index_head, node)
		if (i->index == index)
			goto out;
	i = kzalloc(sizeof(*i), GFP_ATOMIC);
	if (!i) {
		snap_log(0x66, "malloc index_info_node buff failed\n");
		goto out;
	}
	i->index = index;
	hlist_add_head(&i->node, &s_network_index_head);
	snap_log(0x6d, "add snapshot index success!, index = %u\n", index);
out:
	spin_unlock_bh(&s_network_snapshot_index_lock);
}

static void snapshot_clear_index(void)
{
	struct snap_index *i;
	struct hlist_node *tmp;

	spin_lock_bh(&s_network_snapshot_index_lock);
	hlist_for_each_entry_safe(i, tmp, &s_network_index_head, node) {
		hlist_del(&i->node);
		kfree(i);
	}
	snap_log(0x7b, "clear snapshot index success!\n");
	spin_unlock_bh(&s_network_snapshot_index_lock);
}

/* ---- per-packet accounting ---------------------------------------------- */

static void snap_count(struct snap_stat *st, int dir, u32 len, u64 now)
{
	st->last_active = now;
	st->dir[dir].pkts++;
	st->dir[dir].bytes += len;
}

static void snap_stat_init(struct snap_stat *st)
{
	st->sample.idle = 1;
}

static struct snap_net *snap_get_net(u32 index)
{
	struct snap_net *n;

	hlist_for_each_entry(n, &s_net_stat_info_head, node)
		if (n->index == index)
			return n;
	n = kzalloc(sizeof(*n), GFP_ATOMIC);
	if (!n) {
		snap_log(0x204, "kzalloc net_stats_info_st failed!\n");
		return NULL;
	}
	n->index = index;
	snap_stat_init(&n->st);
	hlist_add_head(&n->node, &s_net_stat_info_head);
	snap_log(0x20d, "add net_stat_info node success, index = %u\n", index);
	return n;
}

static struct snap_uid *snap_get_uid(struct snap_net *n, u32 uid)
{
	struct snap_uid *u;

	hlist_for_each_entry(u, &n->uids, node)
		if (u->uid == uid)
			return u;
	u = kzalloc(sizeof(*u), GFP_ATOMIC);
	if (!u) {
		snap_log(0x221, "kzalloc uid_stats_info_st failed!\n");
		snap_log(0x372, "get uid stat failed, uid = %u\n", uid);
		return NULL;
	}
	u->uid = uid;
	snap_stat_init(&u->st);
	hlist_add_head(&u->node, &n->uids);
	snap_log(0x22a, "add uid_stats_info node success, uid = %u\n", uid);
	return u;
}

static struct snap_stream *snap_get_stream(struct snap_uid *u, u64 dpi_id)
{
	struct snap_stream *s;

	hlist_for_each_entry(s, &u->streams, node)
		if (s->dpi_id == dpi_id)
			return s;
	s = kzalloc(sizeof(*s), GFP_ATOMIC);
	if (!s) {
		snap_log(0x23d, "kzalloc stream_stats_info_st failed!\n");
		snap_log(0x37e, "get stream stat failed, stream_id = %llu\n", dpi_id);
		return NULL;
	}
	s->dpi_id = dpi_id;
	snap_stat_init(&s->st);
	hlist_add_head(&s->node, &u->streams);
	snap_log(0x245, "add stream_stats_info node success, dpi_id = %llu\n", dpi_id);
	return s;
}

/* does @skb belong to @smp's flow (out: same direction, in: the reply)? */
static bool compare_skb_with_tcp_sample(const struct sk_buff *skb,
					const struct snap_sample *smp, int out)
{
	const struct tcphdr *th = tcp_hdr(skb);
	u16 sport = ntohs(th->source), dport = ntohs(th->dest);
	const u32 *sa = smp->saddr, *da = smp->daddr;
	u8 proto;

	if (!out) {		/* a reply travels the other way */
		swap(sa, da);
		swap(sport, dport);
	}
	if (skb->protocol == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6h = ipv6_hdr(skb);

		if (memcmp(&ip6h->saddr, sa, 16) || memcmp(&ip6h->daddr, da, 16))
			return false;
		proto = ip6h->nexthdr;
	} else if (skb->protocol == htons(ETH_P_IP)) {
		const struct iphdr *iph = ip_hdr(skb);

		if (ntohl(iph->saddr) != sa[0] || ntohl(iph->daddr) != da[0])
			return false;
		proto = iph->protocol;
	} else {
		return false;
	}
	return sport == smp->sport && dport == smp->dport && proto == smp->proto;
}

/*
 * Track one outstanding data segment per flow: an outgoing segment with
 * payload opens a probe, the peer's ACK beyond it (or FIN/RST either way)
 * closes it. The speed timer turns a probe open for over 1 s into an RTT
 * sample.
 */
static void tcp_ack_status_check(const struct sk_buff *skb,
				 struct snap_stat *st, int out)
{
	const struct tcphdr *th = tcp_hdr(skb);
	struct snap_sample *smp = &st->sample;

	if (!out) {
		if (smp->idle || !compare_skb_with_tcp_sample(skb, smp, 0))
			return;
		if (!th->fin && !th->rst &&
		    (!th->ack || ntohl(th->ack_seq) <= smp->seq))
			return;
		smp->idle = 1;
		return;
	}

	if (!smp->idle) {
		if (compare_skb_with_tcp_sample(skb, smp, 1) && (th->fin || th->rst))
			smp->idle = 1;
		return;
	}

	/* open a probe on a segment that carries payload */
	if (skb->protocol == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6h = ipv6_hdr(skb);

		if (ntohs(ip6h->payload_len) <= th->doff * 4)
			return;
		smp->proto = ip6h->nexthdr;
		memcpy(smp->saddr, &ip6h->saddr, 16);
		memcpy(smp->daddr, &ip6h->daddr, 16);
	} else if (skb->protocol == htons(ETH_P_IP)) {
		const struct iphdr *iph = ip_hdr(skb);

		if (ntohs(iph->tot_len) <= (th->doff + iph->ihl) * 4)
			return;
		smp->proto = iph->protocol;
		smp->saddr[0] = ntohl(iph->saddr);
		smp->daddr[0] = ntohl(iph->daddr);
	} else {
		return;
	}
	smp->sport = ntohs(th->source);
	smp->dport = ntohs(th->dest);
	smp->seq = ntohl(th->seq);
	smp->jiffies = jiffies;
	smp->idle = 0;
}

/*
 * Is this TCP segment "clean" for the TCP-quality counters? Outgoing: not
 * a retransmission below high_seq while in Recovery/Loss. Incoming: not the
 * hole-filling segment that arrives over ~12.75 ms after the last one while
 * the out-of-order queue is non-empty. A RST is never clean.
 */
static bool snap_tcp_clean(struct sock *sk, const struct tcphdr *th, int out)
{
	struct tcp_sock *tp = tcp_sk(sk);
	u32 seq = ntohl(th->seq);

	if (out) {
		if (inet_csk(sk)->icsk_ca_state < TCP_CA_Recovery || !tp->high_seq)
			return true;
		if ((s32)(seq - tp->high_seq) < 0)
			return false;
	} else if (sk->sk_state != TCP_SYN_SENT) {
		if (tp->rcv_nxt == seq && !RB_EMPTY_ROOT(&tp->out_of_order_queue) &&
		    tp->srtt_us) {
			int m = (int)(jiffies - inet_csk(sk)->icsk_ack.lrcvtime) * 1000;

			if (m >= 12750) {
				snap_dbg(0x2b1, "now=%u,lrcttime=%u,half_rtt=%d,m=%d,Hz=%u,rtt=%u,seq=%u\n\n",
					 (u32)jiffies, inet_csk(sk)->icsk_ack.lrcvtime,
					 tp->srtt_us / 16000, m / HZ, HZ, tp->srtt_us, seq);
				return false;
			}
		}
	} else {
		return true;
	}
	return !th->rst;
}

/* RTT sample in ms for an outgoing segment, 0 if none (< 11 ms) */
static u64 snap_tcp_rtt_ms(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	u32 rack = tp->rack.rtt_us;

	if (rack >= RTT_MIN_US && rack - RTT_MIN_US <= 0x23c31b07)
		return rack / 1000;
	if (rack < 1000 && tp->srtt_us >> 6 >= 0x55f)	/* srtt_us is <<3 */
		return tp->srtt_us / 8000;
	return 0;
}

static struct sock *snap_lookup_udp(struct sk_buff *skb)
{
	struct net *net = dev_net(skb->dev);
	const struct udphdr *uh = udp_hdr(skb);

	if (skb->protocol == htons(ETH_P_IPV6))
		return __udp6_lib_lookup(net, &ipv6_hdr(skb)->saddr, uh->source,
					 &ipv6_hdr(skb)->daddr, uh->dest,
					 inet6_iif(skb), 0, &udp_table, skb);
	return __udp4_lib_lookup(net, ip_hdr(skb)->saddr, uh->source,
				 ip_hdr(skb)->daddr, uh->dest, inet_iif(skb), 0,
				 &udp_table, skb);
}

static void hook_fun(struct sk_buff *skb, int out)
{
	struct snap_stream *stream = NULL;
	struct snap_net *net;
	struct snap_uid *u;
	struct sock *sk;
	u32 len, index;
	u64 now, dpi;
	u8 l4proto;

	if (!skb || !skb->dev || !s_oplus_snapshot_enable_flag)
		return;
	index = skb->dev->ifindex;
	if (!snapshot_index_watched(index))
		return;

	if (skb->protocol == htons(ETH_P_IPV6))
		l4proto = ipv6_hdr(skb)->nexthdr;
	else if (skb->protocol == htons(ETH_P_IP))
		l4proto = ip_hdr(skb)->protocol;
	else
		return;
	if (l4proto != IPPROTO_TCP && l4proto != IPPROTO_UDP)
		return;

	sk = skb_to_full_sk(skb);
	if (!sk && l4proto == IPPROTO_UDP)
		sk = snap_lookup_udp(skb);
	if (!sk || !sk_fullsock(sk) || !sk->sk_socket || !__kuid_val(sk->sk_uid))
		return;

	len = skb->len;
	now = snap_now();
	spin_lock_bh(&s_network_snapshot_lock);
	net = snap_get_net(index);
	if (!net)
		goto out;
	snap_count(&net->st, out, len, now);
	u = snap_get_uid(net, __kuid_val(sk->sk_uid));
	if (!u)
		goto out;
	snap_count(&u->st, out, len, now);

	dpi = get_skb_dpi_id(skb, out, !out);
	if (dpi & 0xff) {
		stream = snap_get_stream(u, (u32)dpi);
		if (!stream)
			goto out;
		snap_count(&stream->st, out, len, now);
	}

	if (l4proto == IPPROTO_UDP) {
		net->st.dir[out].udp_bytes += len;
		u->st.dir[out].udp_bytes += len;
		if (stream)
			stream->st.dir[out].udp_bytes += len;
		goto out;
	}

	if (snap_tcp_clean(sk, tcp_hdr(skb), out)) {
		u->st.dir[out].tcp_clean_bytes += len;
		if (stream)
			stream->st.dir[out].tcp_clean_bytes += len;
	}
	net->st.dir[out].tcp_bytes += len;
	u->st.dir[out].tcp_bytes += len;
	if (stream)
		stream->st.dir[out].tcp_bytes += len;

	if (out) {
		u64 rtt = snap_tcp_rtt_ms(sk);

		if (rtt) {
			u->st.dir[DIR_OUT].rtt_sum += rtt;
			u->st.dir[DIR_OUT].rtt_cnt++;
			if (stream) {
				stream->st.dir[DIR_OUT].rtt_sum += rtt;
				stream->st.dir[DIR_OUT].rtt_cnt++;
			}
		}
	}
	tcp_ack_status_check(skb, &u->st, out);
	if (stream)
		tcp_ack_status_check(skb, &stream->st, out);
out:
	spin_unlock_bh(&s_network_snapshot_lock);
}

static unsigned int network_stat_output_hook(void *priv, struct sk_buff *skb,
					     const struct nf_hook_state *state)
{
	hook_fun(skb, DIR_OUT);
	return NF_ACCEPT;
}

static unsigned int network_stat_input_hook(void *priv, struct sk_buff *skb,
					    const struct nf_hook_state *state)
{
	hook_fun(skb, DIR_IN);
	return NF_ACCEPT;
}

static const struct nf_hook_ops network_snapshot_netfilter_ops[] = {
	{ .hook = network_stat_output_hook, .pf = NFPROTO_IPV4,
	  .hooknum = NF_INET_POST_ROUTING, .priority = -1 },
	{ .hook = network_stat_input_hook, .pf = NFPROTO_IPV4,
	  .hooknum = NF_INET_LOCAL_IN, .priority = -1 },
	{ .hook = network_stat_output_hook, .pf = NFPROTO_IPV6,
	  .hooknum = NF_INET_POST_ROUTING, .priority = -1 },
	{ .hook = network_stat_input_hook, .pf = NFPROTO_IPV6,
	  .hooknum = NF_INET_LOCAL_IN, .priority = -1 },
};

/* ---- rates -------------------------------------------------------------- */

static void update_snapshot_dir_stat(struct snap_stat *st, int dir, u64 elapsed)
{
	struct snap_dir *d = &st->dir[dir];

	if (!elapsed)
		return;
	d->bps = d->bytes * 8 * NSEC_PER_SEC / elapsed;
	d->tcp_bps = d->tcp_bytes * 8 * NSEC_PER_SEC / elapsed;
	d->tcp_clean_bps = d->tcp_clean_bytes * 8 * NSEC_PER_SEC / elapsed;
	d->udp_bps = d->udp_bytes * 8 * NSEC_PER_SEC / elapsed;
	d->pps = d->pkts * NSEC_PER_SEC / elapsed;

	if (dir == DIR_OUT) {
		if (!st->sample.idle) {
			u64 m = (u64)(jiffies - st->sample.jiffies) * 1000;

			snap_dbg(0x16e, "sample_seq = %u, sample_rtt = %llu\n",
				 st->sample.seq, m / HZ);
			if (m >= 1000 * HZ) {		/* stalled for 1 s+ */
				d->rtt_sum += m / HZ;
				d->rtt_cnt++;
				if (m >= 10000 * HZ) {
					st->sample.idle = 1;
					snap_dbg(0x174, "sample seq:%u timeout close\n\n",
						 st->sample.seq);
				}
			}
		}
		d->rtt_avg = d->rtt_cnt ? d->rtt_sum / d->rtt_cnt : 0;
		d->rtt_sum = 0;
		d->rtt_cnt = 0;
	}
	d->bytes = d->pkts = d->tcp_bytes = d->tcp_clean_bytes = d->udp_bytes = 0;
}

/* rates are refreshed when the node's window (s_speed_calc_interval) is due */
static bool snap_calc_due(struct snap_stat *st, u64 now)
{
	s64 off;

	if (!st->last_calc)
		return true;
	off = (s64)(now - st->last_calc) - (s64)s_speed_calc_interval * NSEC_PER_MSEC;
	return abs(off) < SPEED_WINDOW_SLACK_NS;
}

static void snap_calc(struct snap_stat *st, u64 now)
{
	u64 elapsed = now - st->last_calc;

	update_snapshot_dir_stat(st, DIR_OUT, elapsed);
	update_snapshot_dir_stat(st, DIR_IN, elapsed);
	st->last_calc = now;
}

static void oplus_snapshot_update_speed(u64 now)
{
	struct snap_stream *s;
	struct snap_net *n;
	struct snap_uid *u;

	hlist_for_each_entry(n, &s_net_stat_info_head, node) {
		if (!snap_calc_due(&n->st, now))
			continue;
		snap_calc(&n->st, now);
		hlist_for_each_entry(u, &n->uids, node) {
			if (!snap_calc_due(&u->st, now))
				continue;
			snap_calc(&u->st, now);
			hlist_for_each_entry(s, &u->streams, node)
				if (snap_calc_due(&s->st, now))
					snap_calc(&s->st, now);
		}
	}
	snap_dbg(0x1c6, "oplus_snapshot_update_speed succ\n");
}

/* ---- report ------------------------------------------------------------- */

/* NetworkSnapshotApp / NetworkSnapshotStream share this tail */
struct snap_report_rates {
	u64 out_kbps, out_tcp_kbps, out_tcp_clean_kbps;
	u32 out_rtt_ms;
	u64 out_udp_kbps, out_pps;
	u64 in_kbps, in_tcp_kbps, in_tcp_clean_kbps, in_udp_kbps, in_pps;
};

typedef struct {
	ProtobufCMessage base;
	u64 dpi_id;					/* +0x18 */
	struct snap_report_rates r;			/* +0x20 */
} NetlinkProtoNotifyNetworkSnapshotStream;		/* 0x78 */

typedef struct {
	ProtobufCMessage base;
	u32 uid;					/* +0x18 */
	struct snap_report_rates r;			/* +0x20 */
	size_t n_stream;				/* +0x78 */
	NetlinkProtoNotifyNetworkSnapshotStream **stream;	/* +0x80 */
} NetlinkProtoNotifyNetworkSnapshotApp;		/* 0x88 */

typedef struct {
	ProtobufCMessage base;
	u32 index;					/* +0x18 */
	u64 out_kbps;					/* +0x20 */
	u64 in_kbps;					/* +0x28 */
	size_t n_app;					/* +0x30 */
	NetlinkProtoNotifyNetworkSnapshotApp **app;	/* +0x38 */
} NetlinkProtoNotifyNetworkSnapshotNet;		/* 0x40 */

typedef struct {
	ProtobufCMessage base;
	u64 timestamp;					/* +0x18, ns */
	size_t n_net;					/* +0x20 */
	NetlinkProtoNotifyNetworkSnapshotNet **net;	/* +0x28 */
} NetlinkProtoNotifyNetworkSnapshot;		/* 0x30 */

/* sizes of the original's message structs (its allocation strides) */
static_assert(sizeof(NetlinkProtoNotifyNetworkSnapshotStream) == 0x78);
static_assert(sizeof(NetlinkProtoNotifyNetworkSnapshotApp) == 0x88);
static_assert(sizeof(NetlinkProtoNotifyNetworkSnapshotNet) == 0x40);
static_assert(sizeof(NetlinkProtoNotifyNetworkSnapshot) == 0x30);

extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_network_snapshot__descriptor;
extern void netlink__proto__notify_network_snapshot_net__init(NetlinkProtoNotifyNetworkSnapshotNet *m);
extern void netlink__proto__notify_network_snapshot_app__init(NetlinkProtoNotifyNetworkSnapshotApp *m);
extern void netlink__proto__notify_network_snapshot_stream__init(NetlinkProtoNotifyNetworkSnapshotStream *m);

/* recently updated and above the threshold in either direction */
static bool snap_reportable(const struct snap_stat *st, u64 now)
{
	unsigned long thr = s_oplus_snapshot_report_threshold;

	if (now - st->last_calc > (u64)s_speed_calc_interval * NSEC_PER_MSEC)
		return false;
	return !thr || st->dir[DIR_IN].bps >= thr || st->dir[DIR_OUT].bps >= thr;
}

static void snap_fill_rates(struct snap_report_rates *r, const struct snap_stat *st)
{
	const struct snap_dir *o = &st->dir[DIR_OUT], *i = &st->dir[DIR_IN];

	r->out_kbps = o->bps / 1000;
	r->out_tcp_kbps = o->tcp_bps / 1000;
	r->out_tcp_clean_kbps = o->tcp_clean_bps / 1000;
	r->out_rtt_ms = o->rtt_avg;
	r->out_udp_kbps = o->udp_bps / 1000;
	r->out_pps = o->pps;
	r->in_kbps = i->bps / 1000;
	r->in_tcp_kbps = i->tcp_bps / 1000;
	r->in_tcp_clean_kbps = i->tcp_clean_bps / 1000;
	r->in_udp_kbps = i->udp_bps / 1000;
	r->in_pps = i->pps;
}

/*
 * One allocation per level, laid out as the original: n pointers followed by
 * the n messages they point at.
 */
#define snap_alloc_array(n, type) ({						\
	type **__p = kzalloc((n) * (sizeof(type *) + sizeof(type)), GFP_ATOMIC); \
	size_t __i;								\
	if (__p)								\
		for (__i = 0; __i < (n); __i++)					\
			__p[__i] = (type *)(__p + (n)) + __i;			\
	__p; })

static void snap_free_report(NetlinkProtoNotifyNetworkSnapshot *rep)
{
	size_t i, j;

	if (!rep->net)
		return;
	for (i = 0; i < rep->n_net; i++) {
		NetlinkProtoNotifyNetworkSnapshotNet *n = rep->net[i];

		if (!n->app)
			continue;
		for (j = 0; j < n->n_app; j++)
			kfree(n->app[j]->stream);
		kfree(n->app);
	}
	kfree(rep->net);
}

/* build the report from the reportable nodes; called with the lock held */
static int snap_build_report(NetlinkProtoNotifyNetworkSnapshot *rep, u64 now)
{
	struct snap_stream *s;
	struct snap_net *n;
	struct snap_uid *u;
	size_t ni = 0;

	hlist_for_each_entry(n, &s_net_stat_info_head, node)
		ni += snap_reportable(&n->st, now);
	if (!ni)
		return 0;
	rep->net = snap_alloc_array(ni, NetlinkProtoNotifyNetworkSnapshotNet);
	if (!rep->net) {
		snap_log(199, "malloc size %u failed!\n", (u32)(ni * 0x48));
		return -ENOMEM;
	}
	rep->n_net = ni;

	ni = 0;
	hlist_for_each_entry(n, &s_net_stat_info_head, node) {
		NetlinkProtoNotifyNetworkSnapshotNet *pn;
		size_t ai = 0;

		if (!snap_reportable(&n->st, now))
			continue;
		pn = rep->net[ni++];
		netlink__proto__notify_network_snapshot_net__init(pn);
		pn->index = n->index;
		pn->out_kbps = n->st.dir[DIR_OUT].bps / 1000;
		pn->in_kbps = n->st.dir[DIR_IN].bps / 1000;

		hlist_for_each_entry(u, &n->uids, node)
			ai += snap_reportable(&u->st, now);
		if (!ai) {
			snap_dbg(0xe3, "uid_count = 0, skip process uid_stat, net_index = %u\n",
				 pn->index);
			continue;
		}
		pn->app = snap_alloc_array(ai, NetlinkProtoNotifyNetworkSnapshotApp);
		if (!pn->app) {
			snap_log(0xeb, "malloc app buffer failed!, app_buf_len = %u\n",
				 (u32)(ai * 0x90));
			return -ENOMEM;
		}
		pn->n_app = ai;

		ai = 0;
		hlist_for_each_entry(u, &n->uids, node) {
			NetlinkProtoNotifyNetworkSnapshotApp *pa;
			size_t si = 0;

			if (!snap_reportable(&u->st, now))
				continue;
			pa = pn->app[ai++];
			netlink__proto__notify_network_snapshot_app__init(pa);
			pa->uid = u->uid;
			snap_fill_rates(&pa->r, &u->st);

			hlist_for_each_entry(s, &u->streams, node)
				si += snap_reportable(&s->st, now);
			if (!si) {
				snap_dbg(0x10f, "stream_count = 0, skip process stream_stat, uid = %u\n",
					 pa->uid);
				continue;
			}
			pa->stream = snap_alloc_array(si, NetlinkProtoNotifyNetworkSnapshotStream);
			if (!pa->stream) {
				snap_log(0x118, "malloc stream buffer failed!, stream_buf_len = %u\n",
					 (u32)(si * 0x80));
				return -ENOMEM;
			}
			pa->n_stream = si;

			si = 0;
			hlist_for_each_entry(s, &u->streams, node) {
				NetlinkProtoNotifyNetworkSnapshotStream *ps;

				if (!snap_reportable(&s->st, now))
					continue;
				ps = pa->stream[si++];
				netlink__proto__notify_network_snapshot_stream__init(ps);
				ps->dpi_id = s->dpi_id;
				snap_fill_rates(&ps->r, &s->st);
			}
		}
	}
	snap_dbg(0x144, "oplus_snapshot_calc done!\n");
	return 1;
}

static void snapshot_report_timer_function(struct timer_list *t)
{
	NetlinkProtoNotifyNetworkSnapshot rep = {
		.base = { .descriptor = &netlink__proto__notify_network_snapshot__descriptor },
	};
	bool sent;
	int ret;

	rep.timestamp = snap_now();
	spin_lock_bh(&s_network_snapshot_lock);
	oplus_snapshot_update_speed(rep.timestamp);
	ret = snap_build_report(&rep, rep.timestamp);
	spin_unlock_bh(&s_network_snapshot_lock);

	if (ret > 0) {
		snapshot_notify(SNAPSHOT_EVENT, 0x11, &rep, &sent);
		if (!sent)
			snap_log(0x14e, "malloc oplus_snapshot_report buffer failed!\n");
		else
			snap_dbg(0x166, "oplus_snapshot_report done!\n");
	}
	snap_free_report(&rep);
	mod_timer(&s_snapshot_report_timer,
		  jiffies + msecs_to_jiffies(s_snapshot_report_interval));
}

/* drop nodes idle for 5 s (everything once disabled) */
static void snapshot_clear_stat_list(bool all)
{
	struct snap_stream *s;
	struct snap_net *n;
	struct snap_uid *u;
	struct hlist_node *t1, *t2, *t3;
	u64 now = snap_now();

	spin_lock_bh(&s_network_snapshot_lock);
	hlist_for_each_entry_safe(n, t1, &s_net_stat_info_head, node) {
		hlist_for_each_entry_safe(u, t2, &n->uids, node) {
			hlist_for_each_entry_safe(s, t3, &u->streams, node) {
				if (!all && now - s->st.last_active <= SNAPSHOT_IDLE_NS)
					continue;
				snap_dbg(0x1e1, "clear stream_stat info, stream_id = %llu\n",
					 s->dpi_id);
				hlist_del(&s->node);
				kfree(s);
			}
			if (!all && now - u->st.last_active <= SNAPSHOT_IDLE_NS)
				continue;
			hlist_for_each_entry_safe(s, t3, &u->streams, node)
				kfree(s);	/* only reached when the uid itself goes */
			snap_dbg(0x1e8, "clear uid_stat info, uid = %u\n", u->uid);
			hlist_del(&u->node);
			kfree(u);
		}
		if (!all && now - n->st.last_active <= SNAPSHOT_IDLE_NS)
			continue;
		hlist_for_each_entry_safe(u, t2, &n->uids, node) {
			hlist_for_each_entry_safe(s, t3, &u->streams, node)
				kfree(s);
			kfree(u);
		}
		snap_dbg(0x1ef, "clear network_stat info, index = %u\n", n->index);
		hlist_del(&n->node);
		kfree(n);
	}
	spin_unlock_bh(&s_network_snapshot_lock);
}

static void snapshot_check_timeout_fun(struct timer_list *t)
{
	snapshot_clear_stat_list(!s_oplus_snapshot_enable_flag);
	mod_timer(&s_check_timeout_timer,
		  jiffies + msecs_to_jiffies(SNAPSHOT_CHECK_MS));
}

/* ---- control ------------------------------------------------------------ */

struct snapshot_enable_info {
	ProtobufCMessage base;
	u32 enable;				/* +0x18 */
	size_t n_index;				/* +0x20 */
	u32 *index;				/* +0x28 */
	u32 has_report_interval;		/* +0x30 */
	u32 report_interval;			/* +0x34, ms */
	u32 has_threshold;			/* +0x38 */
	u32 threshold;				/* +0x3c, bps */
	u32 has_speed_calc_interval;		/* +0x40 */
	u32 speed_calc_interval;		/* +0x44, ms */
};

static int set_snapshot_report_enable(u32 cmd, NetlinkProtoRequestMessage *req_v, char **out_buf,
				      u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct snapshot_enable_info *in = req->payload;
	size_t i;

	if (req->payload_case != 0x1b || !in)
		return 3;
	snap_log(0x415, "receive set_snapshot_report_enable message, enable_flag = %u\n",
		 in->enable);

	if (!in->enable) {
		timer_delete_sync(&s_snapshot_report_timer);
		timer_delete_sync(&s_check_timeout_timer);
		snapshot_clear_index();
	} else {
		snapshot_clear_index();
		for (i = 0; i < in->n_index; i++)
			snapshot_add_index(in->index[i]);
		if (in->has_report_interval)
			s_snapshot_report_interval = in->report_interval;
		spin_lock_bh(&s_network_snapshot_lock);
		if (in->has_threshold)
			s_oplus_snapshot_report_threshold = in->threshold;
		if (in->has_speed_calc_interval)
			s_speed_calc_interval = in->speed_calc_interval;
		spin_unlock_bh(&s_network_snapshot_lock);
		if (s_oplus_snapshot_enable_flag != in->enable) {
			mod_timer(&s_snapshot_report_timer,
				  jiffies + msecs_to_jiffies(s_snapshot_report_interval));
			mod_timer(&s_check_timeout_timer,
				  jiffies + msecs_to_jiffies(SNAPSHOT_CHECK_MS));
		}
	}
	s_oplus_snapshot_enable_flag = in->enable;
	if (!in->enable)
		snapshot_clear_stat_list(true);
	return oplus_netlink_ack(req, out_buf, out_len);
}

static void data_free(void *data)
{
	kfree(data);
}

static struct ctl_table oplus_snapshot_sysctl_table[] = {
	{
		.procname	= "oplus_snapshot_debug",
		.data		= &oplus_snapshot_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "s_oplus_snapshot_enable_flag",
		.data		= &s_oplus_snapshot_enable_flag,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "s_oplus_snapshot_report_threshold",
		.data		= &s_oplus_snapshot_report_threshold,
		.maxlen		= sizeof(unsigned long),
		.mode		= 0644,
		.proc_handler	= proc_doulongvec_minmax,
	},
	{
		.procname	= "s_snapshot_report_interval",
		.data		= &s_snapshot_report_interval,
		.maxlen		= sizeof(unsigned long),
		.mode		= 0644,
		.proc_handler	= proc_doulongvec_minmax,
	},
	{
		.procname	= "s_speed_calc_interval",
		.data		= &s_speed_calc_interval,
		.maxlen		= sizeof(unsigned long),
		.mode		= 0644,
		.proc_handler	= proc_doulongvec_minmax,
	},
};

/* ======================================================================== */
/* 2. DNS latency                                                           */
/* ======================================================================== */

#define DNS_REQ_CMD		403	/* payload case 0x22 */
#define DNS_EVENT		41	/* notify payload case 0x15 */
#define DNS_REPORT_MAX		50
#define DNS_TIMEOUT_NS		(5ULL * NSEC_PER_SEC)
#define DNS_FAIL_LATENCY_MS	8000
#define DNS_MISSING_PER_TICK	10
#define DNS_MAX_PAGED		500

static int s_debug;
static int s_dns_report_enbled;
static DEFINE_SPINLOCK(s_dns_data_hook_lock);
static DEFINE_HASHTABLE(query_table, 10);
static struct timer_list timer;
static struct ctl_table_header *oplus_dns_hook_table_hdr;

struct dns_query {
	struct hlist_node node;
	u16 id;				/* raw (network order) DNS id */
	u32 uid;
	u32 ifindex;
	u64 time;			/* ktime ns */
};

typedef struct {
	ProtobufCMessage base;
	u32 has_uid, uid;			/* +0x18 */
	u32 has_ra, ra;				/* +0x20: response RA bit (0x80) */
	u64 _unused28;
	u32 has_latency;			/* +0x30 */
	u64 latency;				/* +0x38, ms */
	u32 has_ifindex, ifindex;		/* +0x40 */
	u32 has_rcode, rcode;			/* +0x48: RCODE or icmp type*100+code */
} NetlinkProtoDnsNormalData;			/* 0x50 */

typedef struct {
	ProtobufCMessage base;
	size_t n_data;
	NetlinkProtoDnsNormalData **data;
} NetlinkProtoNotifyDnsNormalData;		/* 0x28 */

static_assert(sizeof(NetlinkProtoDnsNormalData) == 0x50);

extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_dns_normal_data__descriptor;
extern void netlink__proto__dns_normal_data__init(NetlinkProtoDnsNormalData *m);

static NetlinkProtoDnsNormalData *s_dns_report_array[DNS_REPORT_MAX];
static int s_dns_report_size;

/* send and free the queued records; called with s_dns_data_hook_lock held */
static void report_dns_data(void)
{
	NetlinkProtoNotifyDnsNormalData data = {
		.base = { .descriptor = &netlink__proto__notify_dns_normal_data__descriptor },
		.n_data = s_dns_report_size,
		.data = s_dns_report_array,
	};
	bool sent;
	int i;

	dns_dbg("dns report\n");
	snapshot_notify(DNS_EVENT, 0x15, &data, &sent);
	if (!sent)
		dns_dbg("malloc oplus_report buffer failed!\n");
	for (i = 0; i < s_dns_report_size; i++) {
		kfree(s_dns_report_array[i]);
		s_dns_report_array[i] = NULL;
	}
	s_dns_report_size = 0;
	dns_log("netlink_notify_dns_normal_data_report end\n");
}

/* queue one record; called with s_dns_data_hook_lock held */
static void dns_queue(u32 uid, u32 ra, u64 latency, u32 ifindex, u32 rcode)
{
	NetlinkProtoDnsNormalData *d = kzalloc(sizeof(*d), GFP_ATOMIC);

	if (!d) {
		dns_dbg("data is null\n\n");
		return;
	}
	netlink__proto__dns_normal_data__init(d);
	d->has_uid = 1;
	d->uid = uid;
	d->has_ra = 1;
	d->ra = ra;
	d->has_latency = 1;
	d->latency = latency;
	d->has_ifindex = 1;
	d->ifindex = ifindex;
	d->has_rcode = 1;
	d->rcode = rcode;
	s_dns_report_array[s_dns_report_size++] = d;
	if (s_dns_report_size == DNS_REPORT_MAX)
		report_dns_data();
}

/* the socket, uid and ifindex of a DNS skb, or false */
static bool dns_skb_owner(struct sk_buff *skb, u32 *uid, u32 *ifindex)
{
	struct sock *sk = skb_to_full_sk(skb);

	if (!sk || !sk_fullsock(sk)) {
		dns_dbg("sk is NULL\n\n");
		return false;
	}
	if (!skb->dev) {
		dns_dbg("dev is NULL\n\n");
		return false;
	}
	*uid = __kuid_val(READ_ONCE(sk->sk_uid));
	*ifindex = skb->dev->ifindex;
	return true;
}

static u8 dns_l4proto(const struct sk_buff *skb)
{
	if (skb->protocol == htons(ETH_P_IPV6))
		return ipv6_hdr(skb)->nexthdr;
	if (skb->protocol == htons(ETH_P_IP))
		return ip_hdr(skb)->protocol;
	return 0;
}

/* POST_ROUTING: remember outgoing UDP queries to port 53 */
static unsigned int oplus_dns_data_output_hook(void *priv, struct sk_buff *skb,
					       const struct nf_hook_state *state)
{
	unsigned int off = skb_transport_offset(skb);
	struct udphdr _uh, *uh;
	struct dns_query *q;
	__be16 _id, *id;
	u32 uid, ifindex;

	if (!s_dns_report_enbled || dns_l4proto(skb) != IPPROTO_UDP ||
	    skb->data_len > DNS_MAX_PAGED)
		return NF_ACCEPT;
	uh = skb_header_pointer(skb, off, sizeof(_uh), &_uh);
	if (!uh || uh->dest != htons(53))
		return NF_ACCEPT;
	if (!dns_skb_owner(skb, &uid, &ifindex))
		return NF_ACCEPT;
	id = skb_header_pointer(skb, off + sizeof(*uh), sizeof(_id), &_id);
	if (!id)
		return NF_ACCEPT;

	q = kzalloc(sizeof(*q), GFP_ATOMIC);
	if (!q)
		return NF_ACCEPT;
	q->id = *id;
	q->uid = uid;
	q->ifindex = ifindex;
	q->time = ktime_get();
	dns_dbg("DNS Query: id=%u,sendLatency=%lld ns, \n\n", ntohs(q->id), q->time);

	spin_lock_bh(&s_dns_data_hook_lock);
	hash_add(query_table, &q->node, q->id);
	spin_unlock_bh(&s_dns_data_hook_lock);
	return NF_ACCEPT;
}

/* an ICMP error quoting one of our DNS queries: report icmp type*100+code */
static void dns_icmp_error(struct sk_buff *skb, u32 uid, u32 ifindex, bool v6)
{
	unsigned int off = skb_transport_offset(skb);
	u8 _icmp[2], *icmp;
	struct udphdr _uh, *uh;
	unsigned int udp_off;

	icmp = skb_header_pointer(skb, off, sizeof(_icmp), _icmp);
	if (!icmp)
		return;
	if (v6) {
		struct ipv6hdr _ip6, *ip6;

		ip6 = skb_header_pointer(skb, off + 8, sizeof(_ip6), &_ip6);
		if (!ip6 || ip6->nexthdr != IPPROTO_UDP)
			return;
		udp_off = off + 8 + sizeof(*ip6);
	} else {
		struct iphdr _iph, *iph;

		iph = skb_header_pointer(skb, off + 8, sizeof(_iph), &_iph);
		if (!iph || iph->protocol != IPPROTO_UDP)
			return;
		udp_off = off + 8 + iph->ihl * 4;
	}
	uh = skb_header_pointer(skb, udp_off, sizeof(_uh), &_uh);
	if (!uh || uh->dest != htons(53))
		return;

	spin_lock_bh(&s_dns_data_hook_lock);
	dns_queue(uid, 0, DNS_FAIL_LATENCY_MS, ifindex, icmp[0] * 100 + icmp[1]);
	spin_unlock_bh(&s_dns_data_hook_lock);
}

/* LOCAL_IN: match DNS responses (and ICMP errors) to queued queries */
static unsigned int oplus_dns_data_input_hook(void *priv, struct sk_buff *skb,
					      const struct nf_hook_state *state)
{
	unsigned int off = skb_transport_offset(skb);
	struct { __be16 id, flags; } _dh, *dh;
	struct udphdr _uh, *uh;
	struct dns_query *q;
	u32 uid, ifindex;
	u64 now, latency;
	u8 l4proto, f;

	if (!s_dns_report_enbled || skb->data_len > DNS_MAX_PAGED)
		return NF_ACCEPT;
	l4proto = dns_l4proto(skb);
	if (l4proto == IPPROTO_ICMP || l4proto == IPPROTO_ICMPV6) {
		if (dns_skb_owner(skb, &uid, &ifindex))
			dns_icmp_error(skb, uid, ifindex, l4proto == IPPROTO_ICMPV6);
		return NF_ACCEPT;
	}
	if (l4proto != IPPROTO_UDP)
		return NF_ACCEPT;
	uh = skb_header_pointer(skb, off, sizeof(_uh), &_uh);
	if (!uh || uh->source != htons(53))
		return NF_ACCEPT;
	if (!dns_skb_owner(skb, &uid, &ifindex))
		return NF_ACCEPT;
	dh = skb_header_pointer(skb, off + sizeof(*uh), sizeof(_dh), &_dh);
	if (!dh)
		return NF_ACCEPT;
	dns_dbg("dns msg %u , %u  flags %u , \n\n", ntohs(dh->id), dh->id, ntohs(dh->flags));

	now = ktime_get();
	spin_lock_bh(&s_dns_data_hook_lock);
	hash_for_each_possible(query_table, q, node, dh->id) {
		if (q->id != dh->id || now - q->time >= DNS_TIMEOUT_NS)
			continue;
		latency = (now - q->time) / NSEC_PER_MSEC;
		hash_del(&q->node);
		kfree(q);

		f = ntohs(dh->flags) & 0xff;	/* RA | Z | AD | CD | RCODE */
		dns_dbg("DNS Response: Query ID=%u, Latency=%lldns, RCODE=%u\n\n",
			ntohs(dh->id), latency, f & 0xf);
		if (((f & 0xf) == 0 || (f & 0xf) == 1 || (f & 0xf) == 3) && (f & 0x80))
			dns_queue(uid, f & 0x80, latency, ifindex, f & 0xf);
		else
			dns_queue(uid, 0, DNS_FAIL_LATENCY_MS, ifindex, 0);
		break;
	}
	spin_unlock_bh(&s_dns_data_hook_lock);
	return NF_ACCEPT;
}

/* every second: report (up to 10) and drop queries unanswered for 5 s */
static void dns_query_timeout(struct timer_list *t)
{
	struct dns_query *q;
	struct hlist_node *tmp;
	u64 now = ktime_get();
	int bkt, missing = 0;

	spin_lock_bh(&s_dns_data_hook_lock);
	hash_for_each_safe(query_table, bkt, tmp, q, node) {
		if (now - q->time < DNS_TIMEOUT_NS)
			continue;
		if (missing < DNS_MISSING_PER_TICK) {
			dns_queue(q->uid, 0, (now - q->time) / NSEC_PER_MSEC,
				  q->ifindex, 0);
			missing++;
		}
		hash_del(&q->node);
		kfree(q);
	}
	spin_unlock_bh(&s_dns_data_hook_lock);
	if (missing)
		dns_log("DNS Response missing counts =%d\n\n", missing);
	mod_timer(&timer, jiffies + HZ);
}

struct dns_enable_info {
	ProtobufCMessage base;
	u32 enable;				/* +0x18 */
};

static int set_dns_report_enable(u32 cmd, NetlinkProtoRequestMessage *req_v, char **out_buf,
				 u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct dns_enable_info *in = req->payload;

	if (req->payload_case != 0x22 || !in)
		return 3;
	s_dns_report_enbled = in->enable;
	dns_log("dns_report_enbled = %d \n", s_dns_report_enbled);
	return 0;
}

static const struct nf_hook_ops oplus_network_dnsdata_ops[] = {
	{ .hook = oplus_dns_data_output_hook, .pf = NFPROTO_IPV4,
	  .hooknum = NF_INET_POST_ROUTING, .priority = 0 },
	{ .hook = oplus_dns_data_output_hook, .pf = NFPROTO_IPV6,
	  .hooknum = NF_INET_POST_ROUTING, .priority = NF_IP6_PRI_FIRST },
	{ .hook = oplus_dns_data_input_hook, .pf = NFPROTO_IPV4,
	  .hooknum = NF_INET_LOCAL_IN, .priority = 0 },
	{ .hook = oplus_dns_data_input_hook, .pf = NFPROTO_IPV6,
	  .hooknum = NF_INET_LOCAL_IN, .priority = 0 },
};

static struct ctl_table oplus_net_hook_sysctl_table[] = {
	{
		.procname	= "debug",
		.data		= &s_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};

static int oplus_dnsdata_hook_init(void)
{
	int ret;

	ret = nf_register_net_hooks(&init_net, oplus_network_dnsdata_ops,
				    ARRAY_SIZE(oplus_network_dnsdata_ops));
	if (ret < 0) {
		dns_log("oplus_dns_hook_data_init netfilter register failed, ret=%d\n", ret);
		return ret;
	}
	dns_log("oplus_dns_hook_data_init netfilter register successfully.\n");
	ret = register_netlink_request(DNS_REQ_CMD, set_dns_report_enable, data_free);
	if (ret < 0) {
		dns_log("oplus_dns_hook_data_init netlink register failed, ret=%d\n", ret);
		nf_unregister_net_hooks(&init_net, oplus_network_dnsdata_ops,
					ARRAY_SIZE(oplus_network_dnsdata_ops));
		return ret;
	}
	dns_log("oplus_dns_hook_data_init netlink register successfully.\n");
	timer_setup(&timer, dns_query_timeout, 0);
	mod_timer(&timer, jiffies + HZ);
	oplus_dns_hook_table_hdr = register_net_sysctl(&init_net, "net/oplus_dnsdata_hook",
						       oplus_net_hook_sysctl_table);
	return 0;
}

static void oplus_dnsdata_hook_fini(void)
{
	struct dns_query *q;
	struct hlist_node *tmp;
	int bkt, i;

	dns_log("oplus_dns_hook_fini.\n");
	unregister_netlink_request(DNS_REQ_CMD);
	nf_unregister_net_hooks(&init_net, oplus_network_dnsdata_ops,
				ARRAY_SIZE(oplus_network_dnsdata_ops));
	timer_delete_sync(&timer);
	spin_lock_bh(&s_dns_data_hook_lock);
	hash_for_each_safe(query_table, bkt, tmp, q, node) {
		hash_del(&q->node);
		kfree(q);
	}
	dns_dbg("query table cleared\n\n");
	for (i = 0; i < s_dns_report_size; i++)
		kfree(s_dns_report_array[i]);
	s_dns_report_size = 0;
	spin_unlock_bh(&s_dns_data_hook_lock);
	if (oplus_dns_hook_table_hdr)
		unregister_net_sysctl_table(oplus_dns_hook_table_hdr);
}

/* ======================================================================== */

static int __init oplus_network_snapshot_init(void)
{
	int ret;

	timer_setup(&s_snapshot_report_timer, snapshot_report_timer_function, 0);
	timer_setup(&s_check_timeout_timer, snapshot_check_timeout_fun, 0);

	s_oplus_snapshot_table_hrd = register_net_sysctl(&init_net, "net/oplus_snapshot",
							 oplus_snapshot_sysctl_table);
	if (!s_oplus_snapshot_table_hrd) {
		snap_log(0x48d, "oplus_snapshot_sysctl_init faied, return %d\n", -ENOMEM);
		return -ENOMEM;
	}
	ret = nf_register_net_hooks(&init_net, network_snapshot_netfilter_ops,
				    ARRAY_SIZE(network_snapshot_netfilter_ops));
	if (ret) {
		snap_log(0x493, "nf_register_net_hooks faied, return %d\n", ret);
		goto err_sysctl;
	}
	ret = register_netlink_request(SNAPSHOT_REQ_CMD, set_snapshot_report_enable,
				       data_free);
	if (ret) {
		snap_log(0x499, "nf_register_net_hooks faied, return %d\n", ret);
		goto err_hooks;
	}
	ret = oplus_dnsdata_hook_init();
	if (ret < 0)
		snap_log(0x49f, "oplus_dnsdata_hook faied, return %d\n", ret);
	snap_log(0x4a2, "load network snapshot success\n");
	return 0;

err_hooks:
	nf_unregister_net_hooks(&init_net, network_snapshot_netfilter_ops,
				ARRAY_SIZE(network_snapshot_netfilter_ops));
err_sysctl:
	unregister_net_sysctl_table(s_oplus_snapshot_table_hrd);
	return ret;
}

static void __exit oplus_network_snapshot_exit(void)
{
	unregister_netlink_request(SNAPSHOT_REQ_CMD);
	nf_unregister_net_hooks(&init_net, network_snapshot_netfilter_ops,
				ARRAY_SIZE(network_snapshot_netfilter_ops));
	timer_delete_sync(&s_snapshot_report_timer);
	timer_delete_sync(&s_check_timeout_timer);
	unregister_net_sysctl_table(s_oplus_snapshot_table_hrd);
	snapshot_clear_stat_list(true);
	snapshot_clear_index();
	oplus_dnsdata_hook_fini();
}

module_init(oplus_network_snapshot_init);
module_exit(oplus_network_snapshot_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("network_snapshot");
