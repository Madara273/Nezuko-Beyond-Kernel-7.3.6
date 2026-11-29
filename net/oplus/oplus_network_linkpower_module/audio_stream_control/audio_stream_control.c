#include "../system_state_monitor/system_state_monitor.h"
// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/sysctl.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <net/tcp.h>
#include <net/ipv6.h>
#include "../linkpower_proto.h"

extern void sk_pid_hook_dsc_block_dns(int uid, int type);
struct audio_config {
	u32 uid, param, type, logical;
	u16 n_code;
	char code[4][32];
	char collect_prefix[32], collect_suffix[32], prefix_offset[32], suffix_offset[32];
};
struct audio_content {
	u16 port, state;
	u32 uid, duration, bitrate, expected, received, next_seq, last_seq;
};
static struct audio_config asi;
static struct audio_content content[5];
static DEFINE_SPINLOCK(asc_lock);
static bool asc_block;
static int debug_log;
static struct ctl_table_header *asc_sysctl;
static struct ctl_table asc_ctl[] = {
	{ .procname = "log", .data = &debug_log, .maxlen = sizeof(debug_log),
	  .mode = 0644, .proc_handler = proc_dointvec },
};
static void send_msg_to_user(u32 event, u32 uid, u32 error, u32 audio, u32 buffer)
{
	Netlink__Proto__MessageHeader header = NETLINK__PROTO__MESSAGE_HEADER__INIT;
	Netlink__Proto__NotifyMessage msg = NETLINK__PROTO__NOTIFY_MESSAGE__INIT;
	Netlink__Proto__NotifyAscCtrl ctrl = NETLINK__PROTO__NOTIFY_ASC_CTRL__INIT;
	header.eventid = event;
	ctrl.uid = uid;
	ctrl.err = error;
	ctrl.audio = audio;
	ctrl.buffer = buffer;
	msg.header = &header;
	msg.notify_data_case = NETLINK__PROTO__NOTIFY_MESSAGE__NOTIFY_DATA_NOTIFY_ASC_CTRL;
	msg.notifyascctrl = &ctrl;
	linkpower_notify(&msg);
}
static void copy_code(char *destination, const char *source)
{
	if (source && strnlen(source, 32) < 32)
		strscpy(destination, source, 32);
}
static int request_add_asi(u32 event, Netlink__Proto__RequestMessage *req, char **data, u32 *len)
{
	Netlink__Proto__RequestAddAsi *request;
	Netlink__Proto__RequestMsiStreamCode *code;
	struct audio_config config = { 0 };
	int i, error = 0;
	if (!req || req->request_data_case != NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_ADD_ASI ||
		!(request = req->requestaddasi))
		return COMM_NETLINK_ERR_PARAM;
	if (request->n_stream_code != 1 || !request->stream_code ||
		!(code = request->stream_code[0]) || !code->n_code || code->n_code > 4 ||
		!code->code || code->type > 2) {
		error = 1;
	} else {
		config.uid = request->uid;
		config.param = request->param;
		config.type = code->type;
		config.logical = code->code_logical;
		config.n_code = code->n_code;
		for (i = 0; i < code->n_code; i++)
			copy_code(config.code[i], code->code[i]);
		copy_code(config.collect_prefix, code->collect_prefix);
		copy_code(config.collect_suffix, code->collect_suffix);
		copy_code(config.prefix_offset, code->prefix_offset);
		copy_code(config.suffix_offset, code->suffix_offset);
	}
	spin_lock_bh(&asc_lock);
	if (asc_block) {
		asc_block = false;
		error = 3;
		sk_pid_hook_dsc_block_dns(0, 0);
	}
	asi = config;
	if (error)
		memset(&asi, 0, sizeof(asi));
	spin_unlock_bh(&asc_lock);
	send_msg_to_user(0x203, error ? 0 : config.uid, error, 0, 0);
	return linkpower_response(req, data, len);
}
static int request_del_asi(u32 event, Netlink__Proto__RequestMessage *req, char **data, u32 *len)
{
	u32 error = 0;
	if (!req || req->request_data_case != NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_DEL_ASI ||
		!req->requestdelasi)
		return COMM_NETLINK_ERR_PARAM;
	spin_lock_bh(&asc_lock);
	if (asc_block) {
		error = 3;
		asc_block = false;
		sk_pid_hook_dsc_block_dns(0, 0);
	} else if (!asi.uid) {
		error = 2;
	} else if (req->requestdelasi->uid != asi.uid) {
		error = 4;
	}
	memset(&asi, 0, sizeof(asi));
	if (!error)
		memset(content, 0, sizeof(content));
	spin_unlock_bh(&asc_lock);
	send_msg_to_user(0x204, 0, error, 0, 0);
	return linkpower_response(req, data, len);
}
static int request_asc_block(u32 event, Netlink__Proto__RequestMessage *req, char **data, u32 *len)
{
	u32 error = 0, uid;
	if (!req || req->request_data_case != NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_ASC_BLOCK ||
		!req->requestascblock)
		return COMM_NETLINK_ERR_PARAM;
	spin_lock_bh(&asc_lock);
	uid = asi.uid;
	if (asc_block == (req->requestascblock->type == 1))
		goto out;
	if (!uid)
		error = 2;
	else if (uid != req->requestascblock->uid)
		error = 4;
	if (error) {
		asc_block = false;
		memset(&asi, 0, sizeof(asi));
		sk_pid_hook_dsc_block_dns(0, 0);
		uid = 0;
	} else {
		asc_block = req->requestascblock->type == 1;
		if (asc_block) {
			enable_firewall(4);
			sk_pid_hook_dsc_block_dns(uid, 4);
		} else {
			sk_pid_hook_dsc_block_dns(0, 0);
		}
	}
 out:
	spin_unlock_bh(&asc_lock);
	send_msg_to_user(0x205, uid, error, 0, 0);
	return linkpower_response(req, data, len);
}
static unsigned long parse_number(const char *start, const char *end)
{
	unsigned long value = 0;
	while (start < end && (*start == ' ' || *start == '\t'))
		start++;
	while (start < end && *start >= '0' && *start <= '9') {
		if (value > (U32_MAX - (*start - '0')) / 10)
			return 0;
		value = value * 10 + *start++ - '0';
	}
	return value;
}
static u32 collect_value(char *buffer, const char *prefix, const char *suffix)
{
	char *start, *end;
	if (!*prefix || !*suffix)
		return 0;
	start = strstr(buffer, prefix);
	if (!start)
		return 0;
	start += strlen(prefix);
	end = strstr(start, suffix);
	return end ? parse_number(start, end) : 0;
}
static unsigned int asc_hook(void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	struct sock *sk;
	struct tcphdr tcp_buffer, *tcp;
	struct audio_content *entry = NULL;
	unsigned int offset, payload_len, copied, port;
	bool output = state->hook == NF_INET_LOCAL_OUT, loopback;
	char *buffer = NULL, *start, *end, *body;
	u32 uid, total, old_percent, percent;
	int i, matches = 0, ret = NF_ACCEPT;
	u8 protocol;
	if (!skb)
		return NF_ACCEPT;
	uid = 0;
	/* Ingress buffering needs no socket UID. In particular, do not take
	 * sk_callback_lock from receive hooks: socket teardown can hold it. */
	if (output) {
		sk = skb_to_full_sk(skb);
		if (!sk || !sk_fullsock(sk) || !sk->sk_socket)
			return NF_ACCEPT;
		uid = from_kuid(&init_user_ns, READ_ONCE(sk->sk_uid));
		if (!uid)
			return NF_ACCEPT;
	}
	if (state->pf == NFPROTO_IPV6) {
		protocol = ipv6_hdr(skb)->nexthdr;
		loopback = ipv6_addr_loopback(&ipv6_hdr(skb)->saddr) || ipv6_addr_loopback(&ipv6_hdr(skb)->daddr);
		offset = sizeof(struct ipv6hdr);
	} else {
		protocol = ip_hdr(skb)->protocol;
		loopback = ip_hdr(skb)->saddr == htonl(INADDR_LOOPBACK) ||
			ip_hdr(skb)->daddr == htonl(INADDR_LOOPBACK);
		offset = ip_hdrlen(skb);
	}
	spin_lock_bh(&asc_lock);
	if (output && uid && uid == asi.uid && !loopback && is_allow_firewall(4) &&
		((asc_block && (protocol == IPPROTO_TCP || protocol == IPPROTO_UDP)) ||
		 ((asi.param & 1) && protocol == IPPROTO_UDP))) {
		if (protocol == IPPROTO_TCP) {
			tcp = skb_header_pointer(skb, offset, sizeof(tcp_buffer), &tcp_buffer);
			ret = tcp && tcp->rst ? NF_ACCEPT : NF_DROP;
		} else {
			ret = NF_DROP;
		}
		goto out;
	}
	if (state->pf != NFPROTO_IPV4 || !loopback || protocol != IPPROTO_TCP ||
		(output && uid != asi.uid))
		goto out;
	tcp = skb_header_pointer(skb, offset, sizeof(tcp_buffer), &tcp_buffer);
	if (!tcp || tcp->doff < 5 || skb->len < offset + tcp->doff * 4)
		goto out;
	offset += tcp->doff * 4;
	payload_len = skb->len - offset;
	port = ntohs(output ? tcp->source : tcp->dest);
	for (i = 0; i < ARRAY_SIZE(content); i++)
		if (content[i].state && content[i].port == port) {
			entry = &content[i];
			break;
		}
	if (!payload_len) {
		if (output && entry && entry->state == 3 && ntohl(tcp->ack_seq) == entry->next_seq) {
			send_msg_to_user(0x206, entry->uid, 0, entry->duration, 100);
			memset(entry, 0, sizeof(*entry));
		}
		goto out;
	}
	copied = min(payload_len, 2048U);
	buffer = kmalloc(copied + 1, GFP_ATOMIC);
	if (!buffer || skb_copy_bits(skb, offset, buffer, copied))
		goto out;
	buffer[copied] = 0;
	if (output) {
		if (!asi.uid || !asi.n_code)
			goto out;
		for (i = 0; i < asi.n_code; i++)
			if (*asi.code[i] && strstr(buffer, asi.code[i]))
				matches++;
		if ((asi.logical == 0 && matches != asi.n_code) || (asi.logical != 0 && !matches))
			goto out;
		if (!entry)
			for (i = 0; i < ARRAY_SIZE(content); i++)
				if (!content[i].state) { entry = &content[i]; break; }
		if (!entry)
			goto out;
		memset(entry, 0, sizeof(*entry));
		entry->uid = asi.uid;
		entry->port = port;
		entry->state = 1;
		total = collect_value(buffer, asi.collect_prefix, asi.collect_suffix);
		if (asi.type == 0)
			entry->bitrate = total;
		else
			entry->duration = total;
	} else if (entry && entry->state == 1) {
		start = strstr(buffer, "Content-Range: ");
		if (start) {
			start = strchr(start, '/');
			if (start)
				start++;
		} else {
			start = strstr(buffer, "Content-Length: ");
			if (start)
				start += strlen("Content-Length: ");
		}
		body = strstr(buffer, "\r\n\r\n");
		if (!start || !body || !(end = strstr(start, "\r\n")))
			goto out;
		total = parse_number(start, end);
		if (!total || total > 100 * 1024 * 1024)
			goto out;
		entry->expected = total;
		entry->received = payload_len - (body + 4 - buffer);
		entry->last_seq = ntohl(tcp->seq);
		entry->next_seq = entry->last_seq + payload_len + !!tcp->fin;
		if (!asi.type && entry->bitrate >= 8)
			entry->duration = div_u64((u64)total * 8000, entry->bitrate);
		entry->state = entry->received >= total ? 3 : 2;
	} else if (entry && entry->state == 2 && ntohl(tcp->seq) == entry->next_seq) {
		old_percent = div_u64((u64)entry->received * 100, entry->expected);
		entry->received += payload_len;
		entry->last_seq = ntohl(tcp->seq);
		entry->next_seq = entry->last_seq + payload_len + !!tcp->fin;
		percent = div_u64((u64)entry->received * 100, entry->expected);
		if (percent >= 100)
			entry->state = 3;
		else if (percent != old_percent)
			send_msg_to_user(0x206, entry->uid, 0, entry->duration, percent);
	}
 out:
	kfree(buffer);
	spin_unlock_bh(&asc_lock);
	return ret;
}
static struct nf_hook_ops asc_ops[] = {
	{ .hook = asc_hook, .pf = NFPROTO_IPV4, .hooknum = NF_INET_LOCAL_IN, .priority = -150 },
	{ .hook = asc_hook, .pf = NFPROTO_IPV4, .hooknum = NF_INET_LOCAL_OUT, .priority = -150 },
	{ .hook = asc_hook, .pf = NFPROTO_IPV6, .hooknum = NF_INET_LOCAL_OUT, .priority = -150 },
};
int audio_stream_control_init(void)
{
	int ret = nf_register_net_hooks(&init_net, asc_ops, ARRAY_SIZE(asc_ops));
	if (ret)
		return ret;
	ret = register_netlink_request(0x200, request_add_asi, linkpower_data_free);
	if (ret)
		goto fail_hooks;
	ret = register_netlink_request(0x201, request_del_asi, linkpower_data_free);
	if (ret)
		goto fail_add;
	ret = register_netlink_request(0x202, request_asc_block, linkpower_data_free);
	if (ret)
		goto fail_del;
	asc_sysctl = register_net_sysctl(&init_net, "net/oplus_asc", asc_ctl);
	if (asc_sysctl)
		return 0;
	ret = -ENODEV;
	unregister_netlink_request(0x202);
 fail_del:
	unregister_netlink_request(0x201);
 fail_add:
	unregister_netlink_request(0x200);
 fail_hooks:
	nf_unregister_net_hooks(&init_net, asc_ops, ARRAY_SIZE(asc_ops));
	return ret;
}
void audio_stream_control_fini(void)
{
	unregister_netlink_request(0x200);
	unregister_netlink_request(0x201);
	unregister_netlink_request(0x202);
	if (asc_sysctl)
		unregister_net_sysctl_table(asc_sysctl);
	nf_unregister_net_hooks(&init_net, asc_ops, ARRAY_SIZE(asc_ops));
}
