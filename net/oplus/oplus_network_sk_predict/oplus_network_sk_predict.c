// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/hashtable.h>
#include <linux/kprobes.h>
#include <linux/sysctl.h>
#include <linux/file.h>
#include <linux/net.h>
#include <linux/socket.h>
#include <linux/uidgid.h>
#include <net/sock.h>
#include <net/net_namespace.h>

#include "../include/oplus_network_data_module.h"

#define LOG_TAG			"SK_PREDICT"
#define SK_PREDICT_EVENTID	1001	/* MessageHeader.type */
#define SK_PREDICT_REQ_CMD	1002	/* 0x3ea: set-activity request */





#define sk_dpiid(sk)		((sk)->android_oem_data1)

static int g_skpre_debug;
static u64 activity_dpi;		/* current target dpiid, 0 = none */
static u32 activity_uid;		/* current target uid */

#define SKP_HASH_BITS		10	/* 1024 buckets (binary: tracked_socks[1024]) */
static DEFINE_SPINLOCK(tracked_socks_lock);
static DEFINE_HASHTABLE(tracked_socks, SKP_HASH_BITS);

struct tracked_sock {
	struct hlist_node node;
	struct sock *sk;
	u64 dpiid;
};






typedef struct {
	ProtobufCMessage base;
	u32 has_dpiid;
	u64 dpiid;
	u32 has_activity;
	u32 activity;
} NetlinkProtoNotifySkPredictResult;

extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_sk_predict_result__descriptor;

typedef struct {
	ProtobufCMessage base;
	NetlinkProtoMessageHeader *header;
	u32 payload_case;		/* 0x21: sk_predict_result */
	NetlinkProtoNotifySkPredictResult *sk_predict_result;
} NetlinkProtoNotifyMessage;

static void notify_sk_predict_result(u64 dpiid, u32 activity)
{
	NetlinkProtoNotifySkPredictResult result = {
		.base = { .descriptor = &netlink__proto__notify_sk_predict_result__descriptor },
		.has_dpiid = 1, .dpiid = dpiid,
		.has_activity = 1, .activity = activity,
	};
	NetlinkProtoMessageHeader header = {
		.base = { .descriptor = &netlink__proto__message_header__descriptor },
		.type = SK_PREDICT_EVENTID,
	};
	NetlinkProtoNotifyMessage msg = {
		.base = { .descriptor = &netlink__proto__notify_message__descriptor },
		.header = &header,
		.payload_case = 0x21,
		.sk_predict_result = &result,
	};
	size_t len = netlink__proto__notify_message__get_packed_size(&msg);
	void *buf = kmalloc(len, GFP_ATOMIC);

	if (!buf) {
		pr_info("[%-10s][%-5u] notify_sk_predict_result: kmalloc failed\n",
			LOG_TAG, 147);
		return;
	}
	len = netlink__proto__notify_message__pack(&msg, buf);
	notify_netlink_event(buf, len);
	kfree(buf);
	if (g_skpre_debug)
		pr_info("[%-10s][%-5u] notify_sk_predict_result: success\n",
			LOG_TAG, 153);
}

/*
 * data_module request handler for SK_PREDICT_REQ_CMD: payload case 0x3f
 * carries the activity sub-message; action 1 sets (uid, dpiid), 0 clears.
 */
struct sk_predict_activity {
	ProtobufCMessage base;
	u32 action;		/* +0x18: 0 = clear, 1 = set */
	u32 _pad;
	u32 uid;		/* +0x20 */
	u64 dpiid;		/* +0x28 */
};

static int set_sk_predict_activity_info(u32 cmd, NetlinkProtoRequestMessage *req_v,
					 char **out_buf, u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct sk_predict_activity *a;

	if (req->payload_case != 0x3f || !req->payload)
		return 3;
	a = req->payload;

	if (a->action == 0) {
		if (g_skpre_debug)
			pr_info("[%-10s][%-5u] clear_sk_predict_info from uid = %d, dpi = 0x%llx\n",
				LOG_TAG, 162, a->uid, activity_dpi);
		activity_dpi = 0;
		activity_uid = 0;
	} else if (a->action == 1) {
		activity_dpi = a->dpiid;
		activity_uid = a->uid;
		if (g_skpre_debug)
			pr_info("[%-10s][%-5u] set_sk_predict_info: uid = %d, dpi = 0x%llx\n",
				LOG_TAG, 160, a->uid, a->dpiid);
	}
	return 0;
}

static void data_free(void *data)
{
	kfree(data);
}

/* ---- socket tracking ---------------------------------------------------- */

static void add_tracked_sock(struct sock *sk, u64 dpiid)
{
	struct tracked_sock *ts = kmalloc(sizeof(*ts), GFP_ATOMIC);
	unsigned long flags;

	if (!ts) {
		pr_info("[%-10s][%-5u] add_tracked_sock: kmalloc failed\n", LOG_TAG, 69);
		return;
	}
	ts->sk = sk;
	ts->dpiid = dpiid;
	spin_lock_irqsave(&tracked_socks_lock, flags);
	hash_add(tracked_socks, &ts->node, (unsigned long)sk);
	spin_unlock_irqrestore(&tracked_socks_lock, flags);
	if (g_skpre_debug)
		pr_info("[%-10s][%-5u] add_tracked_sock: sk=%p, dpiid=0x%llx\n",
			LOG_TAG, 80, sk, dpiid);
}

/* kretprobe on __sys_socket: tag a freshly created matching socket */
static int handler_sys_socket_exit(struct kretprobe_instance *ri,
				   struct pt_regs *regs)
{
	u64 dpiid = activity_dpi;
	int fd = (int)regs_return_value(regs);
	struct socket *sock;
	struct sock *sk;
	int err, uid;

	if (!dpiid || fd < 0)
		return 0;
	sock = sockfd_lookup(fd, &err);
	if (!sock)
		return 0;
	sk = sock->sk;
	if (!sk)
		goto out;

	uid = from_kuid_munged(sock_net(sk)->user_ns, READ_ONCE(sk->sk_uid));
	if (uid == -1)
		uid = (int)overflowuid;
	if (uid != activity_uid)
		goto out;
	/* AF_INET or AF_INET6 */
	if ((sk->sk_family | 8) != AF_INET6)
		goto out;
	if (sk->sk_protocol != IPPROTO_UDP && sk->sk_protocol != IPPROTO_TCP)
		goto out;

	smp_rmb();
	if (sk_dpiid(sk))
		goto out;
	sk_dpiid(sk) = dpiid;
	smp_wmb();

	add_tracked_sock(sk, dpiid);
	if (g_skpre_debug)
		pr_info("[%-10s][%-5u] handler_sys_socket_exit: dpiid = 0x%llx, fd = %d, family=%d, protocol=%d, uid=%d, sk_addr=%p\n",
			LOG_TAG, 313, dpiid, fd, sk->sk_family, sk->sk_protocol, uid, sk);
	notify_sk_predict_result(dpiid, 1);
out:
	sockfd_put(sock);
	return 0;
}

/* kprobe on inet_release(struct socket *): untag on close */
static int handler_inet_release(struct kprobe *p, struct pt_regs *regs)
{
	struct socket *sock = (struct socket *)regs->regs[0];
	struct sock *sk;
	struct tracked_sock *ts;
	unsigned long flags;
	u64 dpiid;

	if (!sock)
		return 0;
	sk = sock->sk;
	if (!sk)
		return 0;
	smp_rmb();
	dpiid = sk_dpiid(sk);
	if (!dpiid)
		return 0;

	spin_lock_irqsave(&tracked_socks_lock, flags);
	hash_for_each_possible(tracked_socks, ts, node, (unsigned long)sk) {
		if (ts->sk == sk) {
			if (g_skpre_debug)
				pr_info("[%-10s][%-5u] remove_tracked_sock: sk=%p, dpiid=0x%llx\n",
					LOG_TAG, 96, sk, ts->dpiid);
			hash_del(&ts->node);
			kfree(ts);
			break;
		}
	}
	spin_unlock_irqrestore(&tracked_socks_lock, flags);

	if (g_skpre_debug)
		pr_info("[%-10s][%-5u] handler_inet_release: socket closed, dpiid = 0x%llx, sk_addr=%p, family=%d, protocol=%d\n",
			LOG_TAG, 350, dpiid, sk, sk->sk_family, sk->sk_protocol);
	notify_sk_predict_result(dpiid, 0);
	sk_dpiid(sk) = 0;
	smp_wmb();
	return 0;
}

static int handler_sys_socket(struct kprobe *p, struct pt_regs *regs)
{
	return 0;
}

static struct kprobe oplus_sk_predict[] = {
	{ .symbol_name = "__sys_socket", .pre_handler = handler_sys_socket },
	{ .symbol_name = "inet_release", .pre_handler = handler_inet_release },
};

static struct kretprobe oplus_sk_predict_kretp = {
	.kp.symbol_name = "__sys_socket",
	.handler = handler_sys_socket_exit,
	.maxactive = 0,
};

static struct ctl_table oplus_sk_predict_table[] = {
	{
		.procname	= "debug",
		.data		= &g_skpre_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};
static struct ctl_table_header *oplus_sk_predict_table_hrd;

static void cleanup_tracked_socks(void)
{
	struct tracked_sock *ts;
	struct hlist_node *tmp;
	unsigned long flags;
	int bkt;

	spin_lock_irqsave(&tracked_socks_lock, flags);
	hash_for_each_safe(tracked_socks, bkt, tmp, ts, node) {
		hash_del(&ts->node);
		kfree(ts);
	}
	spin_unlock_irqrestore(&tracked_socks_lock, flags);
	if (g_skpre_debug)
		pr_info("[%-10s][%-5u] cleanup_tracked_socks: all entries cleared\n",
			LOG_TAG, 122);
}

static int __init sk_predict_init(void)
{
	int ret, i;

	oplus_sk_predict_table_hrd =
		register_net_sysctl(&init_net, "net/oplus_sk_predict",
				    oplus_sk_predict_table);
	if (!oplus_sk_predict_table_hrd) {
		pr_info("[%-10s][%-5u] register_net_sysctl failed\n", LOG_TAG, 419);
		return 0;
	}

	ret = register_netlink_request(SK_PREDICT_REQ_CMD,
				       set_sk_predict_activity_info, data_free);
	if (ret < 0) {
		pr_info("[%-10s][%-5u] register_netlink_request failed, ret = %d\n",
			LOG_TAG, 425, ret);
		goto err_sysctl;
	}

	for (i = 0; i < ARRAY_SIZE(oplus_sk_predict); i++) {
		ret = register_kprobe(&oplus_sk_predict[i]);
		pr_info("[%-10s][%-5u] register_kprobe success, ret = %d\n",
			LOG_TAG, 432, ret);
		if (ret < 0) {
			pr_info("[%-10s][%-5u] register_kprobe failed, ret = %d\n",
				LOG_TAG, 434, ret);
			while (--i >= 0)
				unregister_kprobe(&oplus_sk_predict[i]);
			goto err_req;
		}
	}

	ret = register_kretprobe(&oplus_sk_predict_kretp);
	pr_info("[%-10s][%-5u] register_kretprobe success, ret = %d\n",
		LOG_TAG, 440, ret);
	if (ret < 0) {
		pr_info("[%-10s][%-5u] register_kretprobe failed, ret = %d\n",
			LOG_TAG, 442, ret);
		for (i = 0; i < ARRAY_SIZE(oplus_sk_predict); i++)
			unregister_kprobe(&oplus_sk_predict[i]);
		goto err_req;
	}

	pr_info("[%-10s][%-5u] sk_predict_init success\n", LOG_TAG, 448);
	return 0;

err_req:
	unregister_netlink_request(SK_PREDICT_REQ_CMD);
err_sysctl:
	unregister_net_sysctl_table(oplus_sk_predict_table_hrd);
	oplus_sk_predict_table_hrd = NULL;
	return ret;
}

static void __exit sk_predict_exit(void)
{
	int i;

	unregister_kretprobe(&oplus_sk_predict_kretp);
	for (i = 0; i < ARRAY_SIZE(oplus_sk_predict); i++)
		unregister_kprobe(&oplus_sk_predict[i]);
	unregister_netlink_request(SK_PREDICT_REQ_CMD);
	cleanup_tracked_socks();
	if (oplus_sk_predict_table_hrd) {
		unregister_net_sysctl_table(oplus_sk_predict_table_hrd);
		oplus_sk_predict_table_hrd = NULL;
	}
	pr_info("[%-10s][%-5u] sk_predict_exit\n", LOG_TAG, 496);
}

module_init(sk_predict_init);
module_exit(sk_predict_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("oplus_network_sk_predict");
