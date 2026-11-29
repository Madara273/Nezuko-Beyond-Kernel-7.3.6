// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/unaligned.h>
#include <net/tcp.h>
#include <net/ipv6.h>
#include "../../linkpower_proto.h"
#include "../../sk_pid_hook/sk_lookup.h"
#include "heartbeat_qmi_ei.h"

struct hba_node {
	struct list_head list;
	char key[128];
	sk_info_struct tuple;
	struct sock *sk;
	u32 handle, state;
	bool keepalive, force, sync_from_modem;
	u16 send_len, reply_len;
	struct sk_buff_head packets;
	int (*input_finish)(struct net *, struct sock *, struct sk_buff *);
	struct net *net;
	struct delayed_work timeout;
};
struct hba_job {
	struct work_struct work;
	unsigned int type;
	char key[128];
	u8 request[460];
	sk_info_struct tuple;
	u16 send_len, reply_len;
	bool force, keepalive;
	u32 handle;
	u32 indication[11];
};
struct hba_qmi {
	struct qmi_handle handle;
	struct sockaddr_qrtr address;
	struct mutex lock;
	bool ready, registered;
};
static struct hba_qmi *hba_qmi;
static struct platform_device *hba_device;
static struct workqueue_struct *hba_wq;
static LIST_HEAD(hba_nodes);
static DEFINE_SPINLOCK(hba_lock);
static unsigned int hba_count;

static void send_msg_to_hba_user(u32 event, const char *key, u32 error)
{
	Netlink__Proto__MessageHeader header = NETLINK__PROTO__MESSAGE_HEADER__INIT;
	Netlink__Proto__NotifyMessage msg = NETLINK__PROTO__NOTIFY_MESSAGE__INIT;
	Netlink__Proto__NotifyHbaCtrl ctrl = NETLINK__PROTO__NOTIFY_HBA_CTRL__INIT;
	header.eventid = event;
	ctrl.proxy_key = (char *)key;
	ctrl.err = error;
	msg.header = &header;
	msg.notify_data_case = NETLINK__PROTO__NOTIFY_MESSAGE__NOTIFY_DATA_NOTIFY_HBA_CTRL;
	msg.notifyhbactrl = &ctrl;
	linkpower_notify(&msg);
}
static struct hba_node *hba_find_key(const char *key)
{
	struct hba_node *node;
	list_for_each_entry(node, &hba_nodes, list)
		if (!strcmp(node->key, key))
			return node;
	return NULL;
}
static struct hba_node *hba_find_handle(u32 handle)
{
	struct hba_node *node;
	list_for_each_entry(node, &hba_nodes, list)
		if (node->handle == handle)
			return node;
	return NULL;
}
/* Called on the ordered QMI workqueue, after unlinking under hba_lock. */
static void hba_delete_node(struct hba_node *node)
{
	cancel_delayed_work_sync(&node->timeout);
	skb_queue_purge(&node->packets);
	if (node->sk)
		sock_gen_put(node->sk);
	kfree(node);
}
static void hba_unlink(struct hba_node *node)
{
	spin_lock_bh(&hba_lock);
	list_del(&node->list);
	hba_count--;
	spin_unlock_bh(&hba_lock);
	hba_delete_node(node);
}
static int hba_sync_seq(struct hba_node *node, u32 snd, u32 rcv, u32 wnd)
{
	struct sock *sk = node->sk;
	struct tcp_sock *tp;
	int ret = 0;
	if (node->keepalive)
		return 0;
	if (!sk || sk->sk_state != TCP_ESTABLISHED)
		return 41;
	bh_lock_sock(sk);
	if (sock_owned_by_user(sk)) {
		ret = 42;
	} else {
		tp = tcp_sk(sk);
		tp->copied_seq = tp->rcv_nxt = rcv;
		tp->snd_nxt = tp->snd_una = tp->write_seq = snd;
		tp->snd_wnd = wnd << tp->rx_opt.snd_wscale;
	}
	bh_unlock_sock(sk);
	return ret;
}
static int hba_transact(u32 id, size_t maximum, const struct qmi_elem_info *request_ei,
		const void *request, const struct qmi_elem_info *response_ei, void *response)
{
	struct qmi_txn txn;
	int ret;
	if (!hba_qmi)
		return -ENODEV;
	mutex_lock(&hba_qmi->lock);
	if (!hba_qmi->ready) {
		ret = -ENOTCONN;
		goto out;
	}
	ret = qmi_txn_init(&hba_qmi->handle, &txn, response_ei, response);
	if (ret)
		goto out;
	ret = qmi_send_request(&hba_qmi->handle, &hba_qmi->address, &txn,
		id, maximum, request_ei, request);
	if (ret < 0)
		qmi_txn_cancel(&txn);
	else
		ret = qmi_txn_wait(&txn, 25);
 out:
	mutex_unlock(&hba_qmi->lock);
	return ret;
}
static int hba_register_indication(void)
{
	u8 request[398] = { 0 };
	struct qmi_response_type_v01 response = { 0 };
	int ret;
	if (hba_qmi->registered)
		return 0;
	/* TLV 0x27: modem assisted keepalive status. */
	request[346] = request[347] = 1;
	ret = hba_transact(3, 0x1cc, wds_indication_register_req_msg_v01_ei,
		request, wds_indication_register_resp_msg_v01_ei, &response);
	if (!ret && response.result)
		ret = -EREMOTEIO;
	if (!ret)
		hba_qmi->registered = true;
	return ret;
}
static void hba_timeout_work(struct work_struct *work)
{
	struct hba_node *node = container_of(to_delayed_work(work), struct hba_node, timeout);
	spin_lock_bh(&hba_lock);
	if (node->state == 3) {
		node->state = 7;
		skb_queue_purge(&node->packets);
		spin_unlock_bh(&hba_lock);
		send_msg_to_hba_user(0x139, node->key, 46);
	} else {
		spin_unlock_bh(&hba_lock);
	}
}
static void hba_qmi_request_asyn(struct work_struct *work)
{
	struct hba_job *job = container_of(work, struct hba_job, work);
	struct hba_node *node;
	struct sk_buff *skb;
	int ret = 0, error = 0;
	u32 event;
	if (job->type == 1) {
		struct { struct qmi_response_type_v01 response; u8 valid; u8 padding[3]; u32 handle; } response = { 0 };
		struct tcp_sock *tp;
		spin_lock_bh(&hba_lock);
		node = hba_find_key(job->key);
		if (node || hba_count >= 6) {
			error = node ? 11 : 21;
			spin_unlock_bh(&hba_lock);
			goto establish_error;
		}
		spin_unlock_bh(&hba_lock);
		node = kzalloc(sizeof(*node), GFP_KERNEL);
		if (!node) {
			error = 3;
			goto establish_error;
		}
		node->tuple = job->tuple;
		node->sk = my_lookup_sk(&node->tuple);
		if (!node->sk || node->sk->sk_protocol != IPPROTO_TCP ||
			node->sk->sk_state != TCP_ESTABLISHED) {
			error = 15;
			goto free_establish;
		}
		lock_sock(node->sk);
		tp = tcp_sk(node->sk);
		if (!tcp_write_queue_empty(node->sk) || !RB_EMPTY_ROOT(&node->sk->tcp_rtx_queue)) {
			release_sock(node->sk);
			error = 15;
			goto free_establish;
		}
		put_unaligned(tp->snd_nxt, (u32 *)(job->request + 240));
		put_unaligned((u32)(tp->snd_wnd >> tp->rx_opt.snd_wscale), (u32 *)(job->request + 244));
		put_unaligned(tp->rcv_nxt, (u32 *)(job->request + 248));
		put_unaligned((u32)(tp->rcv_wnd >> tp->rx_opt.rcv_wscale), (u32 *)(job->request + 252));
		if (node->sk->sk_prot->keepalive)
			node->sk->sk_prot->keepalive(node->sk, 0);
		sock_reset_flag(node->sk, SOCK_KEEPOPEN);
		release_sock(node->sk);
		strscpy(node->key, job->key, sizeof(node->key));
		node->send_len = job->send_len;
		node->reply_len = job->reply_len;
		node->force = job->force;
		node->keepalive = job->keepalive;
		node->state = 1;
		skb_queue_head_init(&node->packets);
		INIT_DELAYED_WORK(&node->timeout, hba_timeout_work);
		ret = hba_register_indication();
		if (!ret)
			ret = hba_transact(0xd6, 0x1cc, wds_modem_assisted_ka_start_req_msg_v01_ei,
				job->request, wds_modem_assisted_ka_start_resp_msg_v01_ei, &response);
		if (ret || response.response.result || !response.valid) {
			error = 3;
			goto free_establish;
		}
		node->handle = response.handle;
		spin_lock_bh(&hba_lock);
		list_add(&node->list, &hba_nodes);
		hba_count++;
		spin_unlock_bh(&hba_lock);
		goto out;
 free_establish:
		if (node->sk)
			sock_gen_put(node->sk);
		kfree(node);
 establish_error:
		send_msg_to_hba_user(0x134, job->key, error);
	} else if (job->type == 2 || job->type == 4) {
		u8 request[12] = { 0 };
		struct qmi_response_type_v01 response = { 0 };
		spin_lock_bh(&hba_lock);
		node = hba_find_key(job->key);
		if (!node) {
			spin_unlock_bh(&hba_lock);
			if (job->type == 2)
				send_msg_to_hba_user(0x137, job->key, 31);
			goto out;
		}
		put_unaligned(node->handle, (u32 *)request);
		if (job->type == 2) {
			if (node->state == 6) {
				spin_unlock_bh(&hba_lock);
				send_msg_to_hba_user(0x137, job->key, 32);
				goto out;
			}
			node->sync_from_modem = node->state == 2;
			node->state = 6;
		}
		spin_unlock_bh(&hba_lock);
		request[4] = 1;
		put_unaligned((u32)2, (u32 *)(request + 8));
		ret = hba_transact(0xd8, 0x80, wds_modem_assisted_ka_stop_req_msg_v01_ei,
			request, wds_modem_assisted_ka_stop_resp_msg_v01_ei, &response);
		if (job->type == 4)
			hba_unlink(node);
		else if (ret || response.result)
			send_msg_to_hba_user(0x137, job->key, 3);
	} else if (job->type == 3) {
		u32 *ind = job->indication;
		spin_lock_bh(&hba_lock);
		node = hba_find_handle(ind[1]);
		if (!node) {
			spin_unlock_bh(&hba_lock);
			goto out;
		}
		strscpy(job->key, node->key, sizeof(job->key));
		if (node->state == 1) {
			error = ind[0] ? 50 : 0;
			if (!error)
				node->state = 2;
			spin_unlock_bh(&hba_lock);
			send_msg_to_hba_user(0x134, job->key, error);
			if (error)
				hba_unlink(node);
		} else if (node->state == 2) {
			spin_unlock_bh(&hba_lock);
			send_msg_to_hba_user(0x13a, job->key, ind[0] == 2 ? 54 : 56);
		} else if (node->state == 3 || node->state == 6) {
			if (!ind[0]) {
				spin_unlock_bh(&hba_lock);
				goto out;
			}
			event = node->state == 6 ? 0x137 : 0x139;
			error = ind[0] == 3 ? (ind[6] == 1 ? 0 : 47) : (node->state == 6 ? 53 : 51);
			if (!error && node->sync_from_modem)
				error = hba_sync_seq(node, ind[7], ind[9], ind[8]);
			node->state = error ? 7 : 0;
			spin_unlock_bh(&hba_lock);
			cancel_delayed_work_sync(&node->timeout);
			while ((skb = skb_dequeue(&node->packets))) {
				if (!error && node->input_finish)
					node->input_finish(node->net, node->sk, skb);
				else
					kfree_skb(skb);
			}
			send_msg_to_hba_user(event, job->key, error);
			if (!error)
				hba_unlink(node);
		} else {
			spin_unlock_bh(&hba_lock);
			send_msg_to_hba_user(0x13a, job->key, 56);
		}
	} else if (job->type == 5) {
		/* A payload woke the application while its modem proxy was active. */
		u8 request[12] = { 0 };
		struct qmi_response_type_v01 response = { 0 };
		put_unaligned(job->handle, (u32 *)request);
		request[4] = 1;
		put_unaligned((u32)2, (u32 *)(request + 8));
		ret = hba_transact(0xd8, 0x80, wds_modem_assisted_ka_stop_req_msg_v01_ei,
			request, wds_modem_assisted_ka_stop_resp_msg_v01_ei, &response);
		if (ret || response.result)
			send_msg_to_hba_user(0x139, job->key, 3);
	}
 out:
	kfree(job);
}
static struct hba_job *hba_alloc_job(unsigned int type)
{
	struct hba_job *job = kzalloc(sizeof(*job), GFP_ATOMIC);
	if (job) {
		INIT_WORK(&job->work, hba_qmi_request_asyn);
		job->type = type;
	}
	return job;
}
static int request_hba_establish(u32 event, Netlink__Proto__RequestMessage *req,
		char **data, u32 *len)
{
	Netlink__Proto__RequestHbaEstablis *r;
	struct hba_job *job;
	if (!req || req->request_data_case != NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_HBA_ESTABLIS ||
		!(r = req->requesthbaestablis) || !r->proxy_key || !r->apn_name ||
		strnlen(r->proxy_key, 128) >= 128 || strnlen(r->apn_name, 128) >= 128 ||
		!r->send_payload.data || r->send_payload.len > 100 ||
		!r->reply_payload.data || r->reply_payload.len > 100 ||
		!r->saddr32 || !r->daddr32 || r->n_saddr32 != (r->is_ipv6 ? 4 : 1) ||
		r->n_daddr32 != (r->is_ipv6 ? 4 : 1))
		return COMM_NETLINK_ERR_PARAM;
	if (r->is_ipv6) {
		/* The shipped QCOM implementation explicitly rejects IPv6 establishment. */
		send_msg_to_hba_user(0x134, r->proxy_key, 10);
		return linkpower_response(req, data, len);
	}
	job = hba_alloc_job(1);
	if (!job)
		return COMM_NETLINK_ERR_MEMORY;
	strscpy(job->key, r->proxy_key, sizeof(job->key));
	memcpy(job->tuple.v6_saddr32, r->saddr32, r->n_saddr32 * 4);
	memcpy(job->tuple.v6_daddr32, r->daddr32, r->n_daddr32 * 4);
	job->tuple.protocol = IPPROTO_TCP;
	job->tuple.sport = htons(r->sport);
	job->tuple.dport = htons(r->dport);
	job->send_len = r->send_payload.len;
	job->reply_len = r->reply_payload.len;
	job->force = r->is_force == 1;
	job->keepalive = r->is_keepalive == 1;
	put_unaligned((u32)2, (u32 *)job->request);
	job->request[4] = 1;
	put_unaligned((u32)(r->cycle * 1000), (u32 *)(job->request + 8));
	job->request[12] = 1;
	put_unaligned(ntohl(r->saddr32[0]), (u32 *)(job->request + 16));
	job->request[37] = 1;
	put_unaligned(ntohl(r->daddr32[0]), (u32 *)(job->request + 40));
	job->request[61] = job->request[64] = job->request[68] = 1;
	put_unaligned((u16)r->sport, (u16 *)(job->request + 62));
	put_unaligned((u16)r->dport, (u16 *)(job->request + 66));
	strscpy(job->request + 69, r->apn_name, 151);
	job->request[220] = 1;
	job->request[224] = 4;
	job->request[228] = 1;
	put_unaligned(r->default_phone_id, (u32 *)(job->request + 232));
	job->request[236] = job->request[256] = 1;
	job->request[257] = r->send_payload.len;
	memcpy(job->request + 258, r->send_payload.data, r->send_payload.len);
	job->request[358] = r->reply_payload.len;
	memcpy(job->request + 359, r->reply_payload.data, r->reply_payload.len);
	queue_work(hba_wq, &job->work);
	return linkpower_response(req, data, len);
}
static int hba_ctrl_request(unsigned int type, Netlink__Proto__RequestMessage *req,
		char **data, u32 *len)
{
	struct hba_job *job;
	if (!req || req->request_data_case != NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_HBA_CTRL ||
		!req->requesthbactrl || !req->requesthbactrl->proxy_key ||
		strnlen(req->requesthbactrl->proxy_key, 128) >= 128)
		return COMM_NETLINK_ERR_PARAM;
	job = hba_alloc_job(type);
	if (!job)
		return COMM_NETLINK_ERR_MEMORY;
	strscpy(job->key, req->requesthbactrl->proxy_key, sizeof(job->key));
	queue_work(hba_wq, &job->work);
	return linkpower_response(req, data, len);
}
static int request_hba_stop(u32 event, Netlink__Proto__RequestMessage *req, char **data, u32 *len)
{
	return hba_ctrl_request(2, req, data, len);
}
static int request_hba_delete(u32 event, Netlink__Proto__RequestMessage *req, char **data, u32 *len)
{
	return hba_ctrl_request(4, req, data, len);
}
static unsigned int hba_input_hook(void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
	struct hba_node *node;
	struct hba_job *job;
	struct tcphdr buffer, *tcp;
	struct sock *sk = skb_to_full_sk(skb);
	unsigned int offset;
	int ret = NF_ACCEPT, error;
	if (!sk || sk->sk_protocol != IPPROTO_TCP)
		return NF_ACCEPT;
	if (state->pf == NFPROTO_IPV6) {
		u8 protocol = ipv6_hdr(skb)->nexthdr;
		__be16 frag;
		int off = ipv6_skip_exthdr(skb, sizeof(struct ipv6hdr), &protocol, &frag);
		if (off < 0 || protocol != IPPROTO_TCP)
			return NF_ACCEPT;
		offset = off;
	} else {
		if (ip_hdr(skb)->protocol != IPPROTO_TCP)
			return NF_ACCEPT;
		offset = ip_hdrlen(skb);
	}
	tcp = skb_header_pointer(skb, offset, sizeof(buffer), &buffer);
	if (!tcp || tcp->doff < 5)
		return NF_ACCEPT;
	spin_lock_bh(&hba_lock);
	list_for_each_entry(node, &hba_nodes, list) {
		if ((node->state != 2 && node->state != 3) || node->sk != sk ||
			node->tuple.sport != tcp->dest)
			continue;
		if (skb->len <= offset + tcp->doff * 4)
			break;
		if (skb_queue_len(&node->packets) >= 10) {
			ret = NF_DROP;
			break;
		}
		if (node->state == 2) {
			error = hba_sync_seq(node, ntohl(tcp->ack_seq), ntohl(tcp->seq), ntohs(tcp->window));
			if (error) {
				ret = NF_DROP;
				break;
			}
			job = hba_alloc_job(5);
			if (!job) {
				ret = NF_DROP;
				break;
			}
			job->handle = node->handle;
			strscpy(job->key, node->key, sizeof(job->key));
			node->state = 3;
			node->sync_from_modem = false;
			queue_work(hba_wq, &job->work);
			queue_delayed_work(hba_wq, &node->timeout, 250);
		}
		node->input_finish = state->okfn;
		node->net = state->net;
		skb_queue_tail(&node->packets, skb);
		ret = NF_STOLEN;
		break;
	}
	spin_unlock_bh(&hba_lock);
	return ret;
}
static struct nf_hook_ops hba_nf_hook_ops[] = {
	{ .hook = hba_input_hook, .pf = NFPROTO_IPV4, .hooknum = NF_INET_LOCAL_IN, .priority = -150 },
	{ .hook = hba_input_hook, .pf = NFPROTO_IPV6, .hooknum = NF_INET_LOCAL_IN, .priority = -150 },
};
static int hba_qmi_new_server(struct qmi_handle *handle, struct qmi_service *service)
{
	struct hba_qmi *qmi = container_of(handle, struct hba_qmi, handle);
	mutex_lock(&qmi->lock);
	qmi->address.sq_family = AF_QIPCRTR;
	qmi->address.sq_node = service->node;
	qmi->address.sq_port = service->port;
	qmi->ready = true;
	mutex_unlock(&qmi->lock);
	return 0;
}
static void hba_qmi_del_server(struct qmi_handle *handle, struct qmi_service *service)
{
	struct hba_qmi *qmi = container_of(handle, struct hba_qmi, handle);
	mutex_lock(&qmi->lock);
	qmi->ready = qmi->registered = false;
	mutex_unlock(&qmi->lock);
}
static void hba_qmi_ind_handler(struct qmi_handle *handle, struct sockaddr_qrtr *address,
		struct qmi_txn *txn, const void *decoded)
{
	struct hba_job *job;
	if (!decoded || !hba_wq)
		return;
	job = hba_alloc_job(3);
	if (!job)
		return;
	memcpy(job->indication, decoded, sizeof(job->indication));
	queue_work(hba_wq, &job->work);
}
static const struct qmi_ops hba_qmi_ops = {
	.new_server = hba_qmi_new_server,
	.del_server = hba_qmi_del_server,
};
static const struct qmi_msg_handler hba_qmi_handlers[] = {
	{ .type = QMI_INDICATION, .msg_id = 0xd7,
	  .ei = wds_modem_assisted_ka_status_ind_msg_v01_ei,
	  .decoded_size = 44, .fn = hba_qmi_ind_handler },
	{ },
};
static int hba_qmi_device_probe(struct platform_device *device)
{
	int ret;
	hba_qmi = kzalloc(sizeof(*hba_qmi), GFP_KERNEL);
	if (!hba_qmi)
		return -ENOMEM;
	mutex_init(&hba_qmi->lock);
	ret = qmi_handle_init(&hba_qmi->handle, 0x1cc, &hba_qmi_ops, hba_qmi_handlers);
	if (ret)
		goto fail;
	ret = qmi_add_lookup(&hba_qmi->handle, 1, 1, 0);
	if (ret)
		qmi_handle_release(&hba_qmi->handle);
	if (!ret)
		return 0;
 fail:
	kfree(hba_qmi);
	hba_qmi = NULL;
	return ret;
}
static void hba_qmi_device_remove(struct platform_device *device)
{
	if (hba_qmi) {
		mutex_lock(&hba_qmi->lock);
		hba_qmi->ready = false;
		mutex_unlock(&hba_qmi->lock);
		flush_workqueue(hba_wq);
		qmi_handle_release(&hba_qmi->handle);
		flush_workqueue(hba_wq);
		kfree(hba_qmi);
		hba_qmi = NULL;
	}
}
static struct platform_driver qmi_device_driver = {
	.probe = hba_qmi_device_probe,
	.remove = hba_qmi_device_remove,
	.driver = { .name = "wds_hba_qmi" },
};
int hba_proxy_qcom_init(void)
{
	int ret;
	hba_wq = alloc_ordered_workqueue("wds_hba_qmi", WQ_MEM_RECLAIM);
	if (!hba_wq)
		return -ENOMEM;
	ret = platform_driver_register(&qmi_device_driver);
	if (ret)
		goto fail_wq;
	hba_device = platform_device_register_simple("wds_hba_qmi", -1, NULL, 0);
	if (IS_ERR(hba_device)) {
		ret = PTR_ERR(hba_device);
		goto fail_driver;
	}
	if (!hba_qmi) {
		ret = -ENODEV;
		goto fail_device;
	}
	ret = nf_register_net_hooks(&init_net, hba_nf_hook_ops, ARRAY_SIZE(hba_nf_hook_ops));
	if (ret)
		goto fail_device;
	ret = register_netlink_request(0x12e, request_hba_establish, linkpower_data_free);
	if (ret)
		goto fail_hooks;
	ret = register_netlink_request(0x131, request_hba_stop, linkpower_data_free);
	if (ret)
		goto fail_establish;
	ret = register_netlink_request(0x133, request_hba_delete, linkpower_data_free);
	if (!ret)
		return 0;
	unregister_netlink_request(0x131);
 fail_establish:
	unregister_netlink_request(0x12e);
 fail_hooks:
	nf_unregister_net_hooks(&init_net, hba_nf_hook_ops, ARRAY_SIZE(hba_nf_hook_ops));
 fail_device:
	platform_device_unregister(hba_device);
 fail_driver:
	platform_driver_unregister(&qmi_device_driver);
 fail_wq:
	destroy_workqueue(hba_wq);
	hba_wq = NULL;
	return ret;
}
void hba_proxy_qcom_fini(void)
{
	struct hba_node *node, *next;
	unregister_netlink_request(0x12e);
	unregister_netlink_request(0x131);
	unregister_netlink_request(0x133);
	nf_unregister_net_hooks(&init_net, hba_nf_hook_ops, ARRAY_SIZE(hba_nf_hook_ops));
	platform_device_unregister(hba_device);
	platform_driver_unregister(&qmi_device_driver);
	list_for_each_entry_safe(node, next, &hba_nodes, list)
		hba_unlink(node);
	destroy_workqueue(hba_wq);
	hba_wq = NULL;
}
