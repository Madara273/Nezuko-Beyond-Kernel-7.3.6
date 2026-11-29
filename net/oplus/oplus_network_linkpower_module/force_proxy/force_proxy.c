// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <linux/ktime.h>
#include <net/inet_sock.h>
#include <net/ipv6.h>
#include <net/sock.h>
#include "../linkpower_proto.h"

#define HBI_MAX 10
struct hbi_entry {
	u32 uid, match_type;
	u16 send_len, reply_len, send_code_len, reply_code_len;
	u8 send_code[64], reply_code[64];
	s64 send_time;
	struct sock *send_sk, *identified_sk;
	u16 send_port, identified_port;
	bool identified;
};
static struct hbi_entry hbi[HBI_MAX];
static DEFINE_SPINLOCK(hbi_lock);
static struct workqueue_struct *hbi_wq;
struct hbi_notice {
	struct work_struct work;
	bool closed;
	u32 uid, ipv6, sport, dport;
	u32 saddr[4], daddr[4];
};
static void hbi_notify_work(struct work_struct *work)
{
	struct hbi_notice *notice = container_of(work, struct hbi_notice, work);
	Netlink__Proto__MessageHeader header = NETLINK__PROTO__MESSAGE_HEADER__INIT;
	Netlink__Proto__NotifyMessage msg = NETLINK__PROTO__NOTIFY_MESSAGE__INIT;
	Netlink__Proto__NotifyHbiIdentified identified = NETLINK__PROTO__NOTIFY_HBI_IDENTIFIED__INIT;
	Netlink__Proto__NotifyHbiClosed closed = NETLINK__PROTO__NOTIFY_HBI_CLOSED__INIT;
	msg.header = &header;
	if (notice->closed) {
		header.eventid = 0x14f;
		msg.notify_data_case = NETLINK__PROTO__NOTIFY_MESSAGE__NOTIFY_DATA_NOTIFY_HBI_CLOSED;
		closed.uid = notice->uid;
		msg.notifyhbiclosed = &closed;
	} else {
		header.eventid = 0x14e;
		msg.notify_data_case = NETLINK__PROTO__NOTIFY_MESSAGE__NOTIFY_DATA_NOTIFY_HBI_IDENTIFIED;
		identified.uid = notice->uid;
		identified.is_ipv6 = notice->ipv6;
		identified.sport = notice->sport;
		identified.dport = notice->dport;
		identified.n_saddr32 = identified.n_daddr32 = 4;
		identified.saddr32 = notice->saddr;
		identified.daddr32 = notice->daddr;
		msg.notifyhbiidentified = &identified;
	}
	linkpower_notify(&msg);
	kfree(notice);
}
static void hbi_queue_notice(struct hbi_entry *entry, struct sock *sk, bool closed)
{
	struct hbi_notice *notice = kzalloc(sizeof(*notice), GFP_ATOMIC);
	if (!notice)
		return;
	INIT_WORK(&notice->work, hbi_notify_work);
	notice->closed = closed;
	notice->uid = entry->uid;
	if (!closed) {
		notice->sport = ntohs(inet_sk(sk)->inet_sport);
		notice->dport = ntohs(inet_sk(sk)->inet_dport);
		if (sk->sk_family == AF_INET6 && !ipv6_addr_v4mapped(&sk->sk_v6_daddr)) {
			notice->ipv6 = 1;
			memcpy(notice->saddr, &sk->sk_v6_rcv_saddr, 16);
			memcpy(notice->daddr, &sk->sk_v6_daddr, 16);
		} else {
			notice->saddr[0] = inet_sk(sk)->inet_saddr;
			notice->daddr[0] = inet_sk(sk)->inet_daddr;
		}
	}
	queue_work(hbi_wq, &notice->work);
}
static int request_add_hbi(u32 event, Netlink__Proto__RequestMessage *req,
		char **data, u32 *len)
{
	Netlink__Proto__RequestAddHbi *request;
	int i, empty = -1;
	if (!req || req->request_data_case != NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_ADD_HBI ||
		!(request = req->requestaddhbi) || !request->uid ||
		(request->has_send_code && (!request->send_code.data || request->send_code.len > 64)) ||
		(request->has_reply_code && (!request->reply_code.data || request->reply_code.len > 64)))
		return COMM_NETLINK_ERR_PARAM;
	spin_lock_bh(&hbi_lock);
	for (i = 0; i < HBI_MAX; i++) {
		if (hbi[i].uid == request->uid)
			goto out;
		if (!hbi[i].uid && empty < 0)
			empty = i;
	}
	if (empty < 0)
		goto out;
	memset(&hbi[empty], 0, sizeof(hbi[empty]));
	hbi[empty].uid = request->uid;
	hbi[empty].match_type = request->match_type;
	hbi[empty].send_len = request->send_msg_len;
	hbi[empty].reply_len = request->reply_msg_len;
	hbi[empty].send_code_len = request->send_code_len;
	hbi[empty].reply_code_len = request->reply_code_len;
	if (request->has_send_code)
		memcpy(hbi[empty].send_code, request->send_code.data, request->send_code.len);
	if (request->has_reply_code)
		memcpy(hbi[empty].reply_code, request->reply_code.data, request->reply_code.len);
 out:
	spin_unlock_bh(&hbi_lock);
	return linkpower_response(req, data, len);
}
static int request_del_hbi(u32 event, Netlink__Proto__RequestMessage *req,
		char **data, u32 *len)
{
	int i;
	if (!req || req->request_data_case != NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_DEL_HBI ||
		!req->requestdelhbi)
		return COMM_NETLINK_ERR_PARAM;
	spin_lock_bh(&hbi_lock);
	for (i = 0; i < HBI_MAX; i++)
		if (hbi[i].uid == req->requestdelhbi->uid) {
			memset(&hbi[i], 0, sizeof(hbi[i]));
			break;
		}
	spin_unlock_bh(&hbi_lock);
	return linkpower_response(req, data, len);
}
static unsigned int hbi_hook(void *priv, struct sk_buff *skb,
		const struct nf_hook_state *state)
{
	struct tcphdr tcp_buffer, *tcp;
	struct sock *sk;
	struct hbi_entry *entry = NULL;
	bool output = state->hook == NF_INET_LOCAL_OUT;
	bool ipv6 = state->pf == NFPROTO_IPV6;
	unsigned int offset, payload_len, code_len;
	u16 port;
	u8 buffer[64];
	s64 now;
	int i;
	if (!skb)
		return NF_ACCEPT;
	sk = skb_to_full_sk(skb);
	if (!sk || !sk_fullsock(sk) || sk->sk_protocol != IPPROTO_TCP)
		return NF_ACCEPT;
	if (ipv6) {
		u8 next = ipv6_hdr(skb)->nexthdr;
		__be16 frag;
		i = ipv6_skip_exthdr(skb, sizeof(struct ipv6hdr), &next, &frag);
		if (i < 0 || next != IPPROTO_TCP)
			return NF_ACCEPT;
		offset = i;
	} else {
		if (ip_hdr(skb)->protocol != IPPROTO_TCP)
			return NF_ACCEPT;
		offset = ip_hdrlen(skb);
	}
	tcp = skb_header_pointer(skb, offset, sizeof(tcp_buffer), &tcp_buffer);
	if (!tcp || tcp->doff < 5 || skb->len < offset + tcp->doff * 4)
		return NF_ACCEPT;
	port = ntohs(output ? tcp->source : tcp->dest);
	payload_len = skb->len - offset - tcp->doff * 4;
	spin_lock_bh(&hbi_lock);
	for (i = 0; i < HBI_MAX; i++)
		if (hbi[i].uid && hbi[i].uid == from_kuid(&init_user_ns, READ_ONCE(sk->sk_uid))) {
			entry = &hbi[i];
			break;
		}
	if (!entry)
		goto out;
	if (!tcp->ack) {
		if ((tcp->fin || tcp->rst) && entry->identified &&
			entry->identified_sk == sk && entry->identified_port == port) {
			hbi_queue_notice(entry, sk, true);
			entry->identified = false;
			entry->identified_sk = entry->send_sk = NULL;
			entry->send_time = 0;
		}
		goto out;
	}
	if (!payload_len || (output && entry->match_type == 2) ||
		(!output && entry->match_type == 1))
		goto out;
	code_len = output ? entry->send_code_len : entry->reply_code_len;
	if (!code_len || code_len > sizeof(buffer) || payload_len < code_len ||
		payload_len != (output ? entry->send_len : entry->reply_len))
		goto out;
	if (skb_copy_bits(skb, offset + tcp->doff * 4, buffer, code_len) ||
		memcmp(buffer, output ? entry->send_code : entry->reply_code, code_len))
		goto out;
	now = div_u64(ktime_get_real_ns(), NSEC_PER_MSEC);
	if (output) {
		entry->send_sk = sk;
		entry->send_port = port;
		entry->send_time = now;
		if (entry->match_type != 1)
			goto out;
	} else if (entry->match_type == 3 &&
		(entry->send_sk != sk || entry->send_port != port ||
		 !entry->send_time || now == entry->send_time || now - entry->send_time > 2999)) {
		goto out;
	} else if (entry->match_type != 2 && entry->match_type != 3) {
		goto out;
	}
	if (entry->identified_sk != sk || entry->identified_port != port) {
		entry->identified_sk = sk;
		entry->identified_port = port;
		entry->identified = true;
		hbi_queue_notice(entry, sk, false);
	}
 out:
	spin_unlock_bh(&hbi_lock);
	return NF_ACCEPT;
}
static struct nf_hook_ops hbi_ops[] = {
	{ .hook = hbi_hook, .pf = NFPROTO_IPV4, .hooknum = NF_INET_LOCAL_IN, .priority = 0 },
	{ .hook = hbi_hook, .pf = NFPROTO_IPV6, .hooknum = NF_INET_LOCAL_IN, .priority = 0 },
	{ .hook = hbi_hook, .pf = NFPROTO_IPV4, .hooknum = NF_INET_LOCAL_OUT, .priority = 0 },
	{ .hook = hbi_hook, .pf = NFPROTO_IPV6, .hooknum = NF_INET_LOCAL_OUT, .priority = 0 },
};
int force_proxy_init(void)
{
	int ret;
	hbi_wq = alloc_ordered_workqueue("oplus_hbi", WQ_MEM_RECLAIM);
	if (!hbi_wq)
		return -ENOMEM;
	ret = nf_register_net_hooks(&init_net, hbi_ops, ARRAY_SIZE(hbi_ops));
	if (ret)
		goto fail_wq;
	ret = register_netlink_request(0x14c, request_add_hbi, linkpower_data_free);
	if (ret)
		goto fail_hooks;
	ret = register_netlink_request(0x14d, request_del_hbi, linkpower_data_free);
	if (!ret)
		return 0;
	unregister_netlink_request(0x14c);
 fail_hooks:
	nf_unregister_net_hooks(&init_net, hbi_ops, ARRAY_SIZE(hbi_ops));
 fail_wq:
	destroy_workqueue(hbi_wq);
	return ret;
}
void force_proxy_fini(void)
{
	unregister_netlink_request(0x14c);
	unregister_netlink_request(0x14d);
	nf_unregister_net_hooks(&init_net, hbi_ops, ARRAY_SIZE(hbi_ops));
	destroy_workqueue(hbi_wq);
	memset(hbi, 0, sizeof(hbi));
}
