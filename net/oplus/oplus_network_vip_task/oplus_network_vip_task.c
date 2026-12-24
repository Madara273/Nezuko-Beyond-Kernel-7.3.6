// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/hashtable.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/sched.h>
#include <linux/sysctl.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/udp.h>
#include <linux/tcp.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/sock.h>
#include <net/inet_sock.h>
#include <net/net_namespace.h>

#include "../include/oplus_network_data_module.h"

#define LOG_TAG			"VIP_TASK"
#define VIP_TASK_ENABLE_CMD	480	/* payload case 0x23 */
#define VIP_TASK_DPI_INFO_CMD	481	/* payload case 0x24 */
#define VIP_TASK_CLEAR_CMD	482	/* payload case 0x25 */
#define VIP_TASK_DATA_EVENT	483	/* notify payload case 0x16 */
#define VIP_TASK_RECORD_EVENT	484	/* notify payload case 0x17 */
#define VIP_DPI_MAX		8
#define THREAD_STREAM_MAX	16
#define STREAM_STALE_NS		(2 * NSEC_PER_SEC)
#define RECV_TIME_BITS		10	/* 1024 buckets / entries */
#define RECV_TIME_MAX		(1 << RECV_TIME_BITS)
#define WAIT_MIN_NS		(10 * NSEC_PER_MSEC)
#define WAIT_MAX_NS		(2 * NSEC_PER_SEC)

#define vip_dbg(fmt, ...) \
	do { if (s_debug) pr_info("[%s]:" fmt, LOG_TAG, ##__VA_ARGS__); } while (0)

static int s_debug;
static int s_vip_task_enable;

/* DPI list, thread streams and wait-time record, under s_thread_stream_lock */
static DEFINE_SPINLOCK(s_thread_stream_lock);
static int s_ux_work_time = -1;		/* recording window, seconds */
static int s_dpi_count;
static u32 s_dpi_id[VIP_DPI_MAX];
static struct {
	u32 tgid;
	u32 pid;
	u64 time;			/* ktime of last read */
} s_thread_stream_info[THREAD_STREAM_MAX];
static int s_thread_stream_num;
static bool s_is_record;
static u32 s_over_ten_times;
static u32 s_top_wait_time[3];		/* ascending, [2] is the longest */

/* skb arrival timestamps, under s_point_lock */
struct vip_task_time {
	struct hlist_node node;
	const struct sk_buff *skb;
	u64 time;
};
static DEFINE_SPINLOCK(s_point_lock);
static DEFINE_HASHTABLE(s_recv_time_map, RECV_TIME_BITS);
static int s_recv_time_count;
static bool work_runing;
static struct work_struct s_clean_work;

static struct timer_list oplus_vip_task_report_timer;
static struct workqueue_struct *vip_task_wq;
static struct ctl_table_header *oplus_vip_task_ctl_header;

/* ---- protobuf messages (layouts from the .rodata templates) ------------- */

typedef struct {
	ProtobufCMessage base;
	u32 dpi;
	u32 tgid;
	u32 pid;
} NetlinkProtoNotifyVipTaskData;		/* 0x28 */

typedef struct {
	ProtobufCMessage base;
	u32 over_ten_times;
	size_t n_wait_time;
	u32 *wait_time;
} NetlinkProtoNotifyVipTaskRecordData;		/* 0x30 */

typedef struct {
	ProtobufCMessage base;
	NetlinkProtoMessageHeader *header;
	u32 payload_case;
	void *payload;
} NetlinkProtoNotifyMessage;

extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_vip_task_data__descriptor;
extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_vip_task_record_data__descriptor;

static void vip_task_notify(u32 event, u32 payload_case, void *payload,
			    const char *fn)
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

	if (!buf) {
		vip_dbg("%s: kzalloc buffer failed!\n", fn);
		return;
	}
	len = netlink__proto__notify_message__pack(&msg, buf);
	notify_netlink_event(buf, len);
	kfree(buf);
	vip_dbg("%s: success\n", fn);
}

static void report_vip_task_data(u32 dpi, u32 tgid, u32 pid)
{
	NetlinkProtoNotifyVipTaskData data = {
		.base = { .descriptor = &netlink__proto__notify_vip_task_data__descriptor },
		.dpi = dpi, .tgid = tgid, .pid = pid,
	};

	vip_dbg("report_vip_task_data\n");
	vip_task_notify(VIP_TASK_DATA_EVENT, 0x16, &data, __func__);
}

static void report_vip_task_record_data(void)
{
	NetlinkProtoNotifyVipTaskRecordData rec = {
		.base = { .descriptor = &netlink__proto__notify_vip_task_record_data__descriptor },
		.n_wait_time = ARRAY_SIZE(s_top_wait_time),
	};
	u32 top[3];
	unsigned long flags;

	spin_lock_irqsave(&s_thread_stream_lock, flags);
	memcpy(top, s_top_wait_time, sizeof(top));
	rec.over_ten_times = s_over_ten_times;
	s_is_record = false;
	memset(s_top_wait_time, 0, sizeof(s_top_wait_time));
	s_over_ten_times = 0;
	spin_unlock_irqrestore(&s_thread_stream_lock, flags);

	vip_dbg("report_vip_task_record_data\n");
	rec.wait_time = top;
	vip_task_notify(VIP_TASK_RECORD_EVENT, 0x17, &rec, __func__);
}

static void oplus_vip_task_timer_function(struct timer_list *t)
{
	report_vip_task_record_data();
}

struct vip_task_report_work {
	struct work_struct work;
	u32 dpi, tgid, pid;
};

static void report_vip_task_data_work_handler(struct work_struct *work)
{
	struct vip_task_report_work *w =
		container_of(work, struct vip_task_report_work, work);

	report_vip_task_data(w->dpi, w->tgid, w->pid);
	kfree(w);
}

/* ---- matching ----------------------------------------------------------- */

static bool is_vip_dpi(u32 dpi)
{
	unsigned long flags;
	bool ret = false;
	int i;

	spin_lock_irqsave(&s_thread_stream_lock, flags);
	for (i = 0; i < s_dpi_count && i < VIP_DPI_MAX; i++) {
		if (s_dpi_id[i] == dpi) {
			ret = true;
			break;
		}
	}
	spin_unlock_irqrestore(&s_thread_stream_lock, flags);
	return ret;
}

static bool is_vip_sock(const struct sock *sk)
{
	return sk && sk_fullsock(sk) && is_vip_dpi((u32)sk->android_oem_data1);
}

/*
 * Remember the reading thread. Returns true when it is a new stream (an
 * empty slot, or one idle for over 2 s, was taken) and must be reported.
 */
static bool judge_and_record_thread_stream(void)
{
	u32 tgid = current->tgid, pid = current->pid;
	u64 now = ktime_get();
	unsigned long flags;
	int i;

	spin_lock_irqsave(&s_thread_stream_lock, flags);
	for (i = 0; i < THREAD_STREAM_MAX; i++) {
		if (!s_thread_stream_info[i].tgid && !s_thread_stream_info[i].pid) {
			s_thread_stream_num++;
			vip_dbg("judge_and_record_thread_stream: new thread stream: task=%s,tgid=%u,pid=%u,s_thread_stream_num=%d,i=%d\n",
				current->comm, tgid, pid, s_thread_stream_num, i);
			goto take;
		}
		if (s_thread_stream_info[i].tgid == tgid &&
		    s_thread_stream_info[i].pid == pid) {
			s_thread_stream_info[i].time = ktime_get();
			spin_unlock_irqrestore(&s_thread_stream_lock, flags);
			return false;
		}
	}
	for (i = 0; i < THREAD_STREAM_MAX; i++) {
		if (now - s_thread_stream_info[i].time > STREAM_STALE_NS) {
			vip_dbg("judge_and_record_thread_stream: new thread_stream:task=%s,tgid=%u,pid=%u,s_thread_stream_num=%d,i=%d\n",
				current->comm, tgid, pid, s_thread_stream_num, i);
			goto take;
		}
	}
	vip_dbg("judge_and_record_thread_stream: s_thread_stream_num overflow:task=%s,tgid=%u,pid=%u,s_thread_stream_num=%d,i=%d\n",
		current->comm, tgid, pid, s_thread_stream_num, THREAD_STREAM_MAX);
	spin_unlock_irqrestore(&s_thread_stream_lock, flags);
	return false;

take:
	s_thread_stream_info[i].tgid = tgid;
	s_thread_stream_info[i].pid = pid;
	s_thread_stream_info[i].time = ktime_get();
	spin_unlock_irqrestore(&s_thread_stream_lock, flags);
	return true;
}

/* kprobe pre-handler on __skb_recv_udp / tcp_recvmsg (arg0 = sk) */
static int kprobe_oplus_vip_task_recvmsg_hook(struct kprobe *p,
					      struct pt_regs *regs)
{
	struct sock *sk = (struct sock *)regs->regs[0];
	struct vip_task_report_work *w;
	unsigned long flags;
	int work_time;

	if (!s_vip_task_enable || !is_vip_sock(sk))
		return 0;
	if (!judge_and_record_thread_stream())
		return 0;

	w = kmalloc(sizeof(*w), GFP_ATOMIC);
	if (!w) {
		pr_info("[VIP_TASK]: report_work kmlloc faild");
		return 0;
	}
	INIT_WORK(&w->work, report_vip_task_data_work_handler);
	w->dpi = (u32)sk->android_oem_data1;
	w->tgid = current->tgid;
	w->pid = current->pid;
	queue_work(vip_task_wq, &w->work);

	spin_lock_irqsave(&s_thread_stream_lock, flags);
	s_is_record = true;
	work_time = s_ux_work_time;
	spin_unlock_irqrestore(&s_thread_stream_lock, flags);
	if (work_time != 0 && work_time != -1)
		mod_timer(&oplus_vip_task_report_timer, jiffies + work_time * HZ);
	return 0;
}

/* insert @ms into the ascending top-3 */
static void record_wait_time(u32 ms)
{
	if (ms <= s_top_wait_time[0])
		return;
	s_top_wait_time[0] = ms;
	if (s_top_wait_time[0] > s_top_wait_time[1])
		swap(s_top_wait_time[0], s_top_wait_time[1]);
	if (s_top_wait_time[1] > s_top_wait_time[2])
		swap(s_top_wait_time[1], s_top_wait_time[2]);
}

/* the app is reading @skb: close its arrival timestamp */
static void oplus_thread_time_info(const struct sk_buff *skb)
{
	struct vip_task_time *t, *found = NULL;
	unsigned long flags;
	u64 now, gap;

	if (!is_vip_sock(skb_to_full_sk(skb)))
		return;
	vip_dbg("oplus_thread_time_info: skb=0x%p app recvtime=%lld\n", skb, ktime_get());

	spin_lock_irqsave(&s_point_lock, flags);
	hash_for_each_possible(s_recv_time_map, t, node, (unsigned long)skb) {
		if (t->skb == skb) {
			found = t;
			hash_del(&t->node);
			s_recv_time_count--;
			break;
		}
	}
	spin_unlock_irqrestore(&s_point_lock, flags);
	if (!found)
		return;

	now = ktime_get();
	gap = now - found->time;
	if (gap >= WAIT_MIN_NS && gap < WAIT_MAX_NS) {
		vip_dbg("oplus_thread_time_info: netfilter recv to recvmsg %lld >= %ld ns gap=%llu cur=%lld recv=%lld\n",
			gap, (long)WAIT_MIN_NS, gap, now, found->time);
		spin_lock_irqsave(&s_thread_stream_lock, flags);
		if (s_is_record) {
			s_over_ten_times++;
			record_wait_time((u32)gap / NSEC_PER_MSEC);
			vip_dbg("record_wait_time: cur top 3: %d ,%d, %d\n",
				s_top_wait_time[0], s_top_wait_time[1],
				s_top_wait_time[2]);
		}
		spin_unlock_irqrestore(&s_thread_stream_lock, flags);
	}
	kfree(found);
}

/* kprobe pre-handler on skb_copy_datagram_iter (arg0 = skb) */
static int kprobe_oplus_vip_task_timeinfo_hook(struct kprobe *p,
					       struct pt_regs *regs)
{
	const struct sk_buff *skb = (const struct sk_buff *)regs->regs[0];

	if (s_vip_task_enable && skb)
		oplus_thread_time_info(skb);
	return 0;
}

/* kretprobe on __skb_recv_udp (returns the dequeued skb) */
static int kretprobe_oplus_vip_task_timeinfo_hook(struct kretprobe_instance *ri,
						  struct pt_regs *regs)
{
	const struct sk_buff *skb = (const struct sk_buff *)regs_return_value(regs);

	if (s_vip_task_enable && !IS_ERR_OR_NULL(skb))
		oplus_thread_time_info(skb);
	return 0;
}

/* ---- arrival timestamps ------------------------------------------------- */

/* L4 payload length of a UDP/TCP skb, 0 if none or not UDP/TCP */
static int vip_payload_len(struct sk_buff *skb)
{
	unsigned int nhoff = skb_network_offset(skb), l4off;
	u8 proto;
	int l3len;

	if (skb->protocol == htons(ETH_P_IPV6)) {
		if (!pskb_may_pull(skb, nhoff + sizeof(struct ipv6hdr)))
			return 0;
		proto = ipv6_hdr(skb)->nexthdr;
		l4off = nhoff + sizeof(struct ipv6hdr);
		l3len = ntohs(ipv6_hdr(skb)->payload_len);
	} else if (skb->protocol == htons(ETH_P_IP)) {
		if (!pskb_may_pull(skb, nhoff + sizeof(struct iphdr)))
			return 0;
		proto = ip_hdr(skb)->protocol;
		l4off = nhoff + ip_hdr(skb)->ihl * 4;
		l3len = ntohs(ip_hdr(skb)->tot_len) - ip_hdr(skb)->ihl * 4;
	} else {
		return 0;
	}

	if (proto == IPPROTO_UDP) {
		if (!pskb_may_pull(skb, l4off + sizeof(struct udphdr)))
			return 0;
		return ntohs(((struct udphdr *)(skb->data + l4off))->len) -
		       (int)sizeof(struct udphdr);
	}
	if (proto == IPPROTO_TCP) {
		if (!pskb_may_pull(skb, l4off + sizeof(struct tcphdr)))
			return 0;
		return l3len - ((struct tcphdr *)(skb->data + l4off))->doff * 4;
	}
	return 0;
}

static unsigned int oplus_rx_thread_info_input_hook(void *priv,
						    struct sk_buff *skb,
						    const struct nf_hook_state *state)
{
	struct vip_task_time *t;
	unsigned long flags;

	if (!s_vip_task_enable || !is_vip_sock(skb_to_full_sk(skb)))
		return NF_ACCEPT;
	if (vip_payload_len(skb) <= 0)
		return NF_ACCEPT;

	t = kzalloc(sizeof(*t), GFP_ATOMIC);
	if (!t) {
		vip_dbg("kzalloc vip_task_time_t error\n");
		return NF_ACCEPT;
	}
	t->skb = skb;
	t->time = ktime_get();
	vip_dbg("rx_thread_info_input_hook: skb=0x%p netfilter recvtime=%lld\n",
		skb, t->time);

	spin_lock_irqsave(&s_point_lock, flags);
	if (s_recv_time_count >= RECV_TIME_MAX && !work_runing) {
		queue_work(vip_task_wq, &s_clean_work);
		work_runing = true;
	}
	if (s_recv_time_count < RECV_TIME_MAX) {
		hash_add(s_recv_time_map, &t->node, (unsigned long)skb);
		s_recv_time_count++;
		t = NULL;
	}
	spin_unlock_irqrestore(&s_point_lock, flags);
	kfree(t);
	return NF_ACCEPT;
}

/* drop timestamps older than 2 s (skbs the app never read) */
static void try_clean_hash_time_table(struct work_struct *work)
{
	struct vip_task_time *t;
	struct hlist_node *tmp;
	u64 now = ktime_get();
	unsigned long flags;
	int bkt;

	spin_lock_irqsave(&s_point_lock, flags);
	hash_for_each_safe(s_recv_time_map, bkt, tmp, t, node) {
		if (now - t->time > WAIT_MAX_NS) {
			vip_dbg("try_clean_hash_time_table: clean time table for timeout\n");
			hash_del(&t->node);
			kfree(t);
			s_recv_time_count--;
		}
	}
	spin_unlock_irqrestore(&s_point_lock, flags);
	work_runing = false;
}

static void free_recv_time_map(void)
{
	struct vip_task_time *t;
	struct hlist_node *tmp;
	unsigned long flags;
	int bkt;

	spin_lock_irqsave(&s_point_lock, flags);
	hash_for_each_safe(s_recv_time_map, bkt, tmp, t, node) {
		hash_del(&t->node);
		kfree(t);
	}
	s_recv_time_count = 0;
	spin_unlock_irqrestore(&s_point_lock, flags);
}

/* ---- requests ----------------------------------------------------------- */

struct vip_task_enable_info {
	ProtobufCMessage base;
	u32 enable;			/* +0x18 */
};

struct vip_task_dpi_info {
	ProtobufCMessage base;
	u32 work_time;			/* +0x18, seconds */
	size_t n_dpi;			/* +0x20 */
	u32 *dpi;			/* +0x28 */
};

struct vip_task_clear_info {
	ProtobufCMessage base;
	u32 clear;			/* +0x18 */
	u32 clear_dpi;			/* +0x1c */
};

static int set_vip_task_enable(u32 cmd, NetlinkProtoRequestMessage *req_v, char **out_buf,
			       u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct vip_task_enable_info *in = req->payload;

	if (req->payload_case != 0x23 || !in)
		return 3;
	s_vip_task_enable = in->enable;
	vip_dbg("set_vip_task_enable:%d\n\n", s_vip_task_enable);
	return 0;
}

static int set_vip_task_dip_info(u32 cmd, NetlinkProtoRequestMessage *req_v, char **out_buf,
				 u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct vip_task_dpi_info *in = req->payload;
	unsigned long flags;
	int i;

	if (req->payload_case != 0x24 || !in)
		return 3;
	if (!in->dpi || in->n_dpi > VIP_DPI_MAX) {
		pr_info("set_vip_task_dip_info failed: over max count");
		return 3;
	}

	spin_lock_irqsave(&s_thread_stream_lock, flags);
	s_ux_work_time = in->work_time;
	s_dpi_count = in->n_dpi;
	vip_dbg("set_vip_task_dip_info: work time=%d, dpi count=%d\n\n",
		s_ux_work_time, s_dpi_count);
	for (i = 0; i < s_dpi_count; i++) {
		s_dpi_id[i] = in->dpi[i];
		vip_dbg("set_vip_task_dip_info:[%d] = 0x%X\n", i, s_dpi_id[i]);
	}
	spin_unlock_irqrestore(&s_thread_stream_lock, flags);
	return 0;
}

static int clear_vip_task_info(u32 cmd, NetlinkProtoRequestMessage *req_v, char **out_buf,
			       u32 *out_len)
{
	NetlinkProtoRequestMessage *req = req_v;
	struct vip_task_clear_info *in = req->payload;
	bool was_recording = false;
	unsigned long flags;

	if (req->payload_case != 0x25 || !in)
		return 3;
	vip_dbg("clear_vip_task_info\n");
	if (!in->clear)
		return 0;

	if (in->clear_dpi) {
		spin_lock_irqsave(&s_thread_stream_lock, flags);
		was_recording = s_is_record;
		s_ux_work_time = -1;
		s_thread_stream_num = 0;
		s_dpi_count = 0;
		memset(s_dpi_id, 0, sizeof(s_dpi_id));
		memset(s_thread_stream_info, 0, sizeof(s_thread_stream_info));
		spin_unlock_irqrestore(&s_thread_stream_lock, flags);
		vip_dbg("clear_vip_task_info: clear dpi list\n");
	}
	free_recv_time_map();
	if (was_recording) {
		timer_delete_sync(&oplus_vip_task_report_timer);
		report_vip_task_record_data();
	}
	return 0;
}

static void data_free(void *data)
{
	kfree(data);
}

/* ---- registration ------------------------------------------------------- */

static struct kprobe oplus_thread_kp[] = {
	{ .symbol_name = "__skb_recv_udp", .pre_handler = kprobe_oplus_vip_task_recvmsg_hook },
	{ .symbol_name = "tcp_recvmsg", .pre_handler = kprobe_oplus_vip_task_recvmsg_hook },
	{ .symbol_name = "skb_copy_datagram_iter", .pre_handler = kprobe_oplus_vip_task_timeinfo_hook },
};

static struct kretprobe oplus_thread_kretp = {
	.kp.symbol_name	= "__skb_recv_udp",
	.handler	= kretprobe_oplus_vip_task_timeinfo_hook,
};

static const struct nf_hook_ops oplus_tx_class_netfilter_ops[] = {
	{
		.hook		= oplus_rx_thread_info_input_hook,
		.pf		= NFPROTO_IPV4,
		.hooknum	= NF_INET_LOCAL_IN,
		.priority	= 1,
	},
	{
		.hook		= oplus_rx_thread_info_input_hook,
		.pf		= NFPROTO_IPV6,
		.hooknum	= NF_INET_LOCAL_IN,
		.priority	= 1,
	},
};

static struct ctl_table oplus_vip_task_sysctl_table[] = {
	{
		.procname	= "s_debug",
		.data		= &s_debug,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
};

static void unregister_kprobes_func(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(oplus_thread_kp); i++)
		unregister_kprobe(&oplus_thread_kp[i]);
	unregister_kretprobe(&oplus_thread_kretp);
}

static int register_kprobes_func(void)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(oplus_thread_kp); i++) {
		ret = register_kprobe(&oplus_thread_kp[i]);
		if (ret < 0) {
			vip_dbg("register_kprobes error\n");
			goto err;
		}
	}
	ret = register_kretprobe(&oplus_thread_kretp);
	if (ret < 0) {
		vip_dbg("register_kretprobe error\n");
		goto err;
	}
	return 0;
err:
	while (--i >= 0)
		unregister_kprobe(&oplus_thread_kp[i]);
	return ret;
}

static const struct {
	int cmd;
	netlink_request_handler_t fn;
	const char *what;
} vip_requests[] = {
	{ VIP_TASK_ENABLE_CMD,   set_vip_task_enable,   "vip task enable" },
	{ VIP_TASK_DPI_INFO_CMD, set_vip_task_dip_info, "vip task dip info" },
	{ VIP_TASK_CLEAR_CMD,    clear_vip_task_info,   "clear vip task info" },
};

static int __init oplus_vip_task_init(void)
{
	int ret, i;

	INIT_WORK(&s_clean_work, try_clean_hash_time_table);
	timer_setup(&oplus_vip_task_report_timer, oplus_vip_task_timer_function, 0);
	vip_task_wq = alloc_workqueue("oplus_vip_task", WQ_PERCPU, 0);
	if (!vip_task_wq)
		return -ENOMEM;

	ret = register_kprobes_func();
	if (ret) {
		vip_dbg("oplus_vip_task_init: register_kprobes_func fail, return %d\n", ret);
		goto err_wq;
	}
	oplus_vip_task_ctl_header = register_net_sysctl(&init_net, "net/oplus_vip_task",
							oplus_vip_task_sysctl_table);
	if (!oplus_vip_task_ctl_header) {
		ret = -ENOMEM;
		vip_dbg("oplus_vip_task_init: init_oplus_vip_task_ctl fail, return %d\n", ret);
		goto err_kprobes;
	}
	ret = nf_register_net_hooks(&init_net, oplus_tx_class_netfilter_ops,
				    ARRAY_SIZE(oplus_tx_class_netfilter_ops));
	if (ret < 0)
		goto err_sysctl;
	for (i = 0; i < ARRAY_SIZE(vip_requests); i++) {
		ret = register_netlink_request(vip_requests[i].cmd, vip_requests[i].fn,
					       data_free);
		if (ret) {
			vip_dbg("oplus_vip_task_init: register_netlink_request %s fail, return %d\n",
				vip_requests[i].what, ret);
			goto err_requests;
		}
	}
	vip_dbg("oplus_vip_task_init: success\n");
	return 0;

err_requests:
	while (--i >= 0)
		unregister_netlink_request(vip_requests[i].cmd);
	nf_unregister_net_hooks(&init_net, oplus_tx_class_netfilter_ops,
				ARRAY_SIZE(oplus_tx_class_netfilter_ops));
err_sysctl:
	unregister_net_sysctl_table(oplus_vip_task_ctl_header);
err_kprobes:
	unregister_kprobes_func();
err_wq:
	destroy_workqueue(vip_task_wq);
	return ret;
}

static void __exit oplus_vip_task_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(vip_requests); i++)
		unregister_netlink_request(vip_requests[i].cmd);
	unregister_kprobes_func();
	nf_unregister_net_hooks(&init_net, oplus_tx_class_netfilter_ops,
				ARRAY_SIZE(oplus_tx_class_netfilter_ops));
	unregister_net_sysctl_table(oplus_vip_task_ctl_header);
	timer_delete_sync(&oplus_vip_task_report_timer);
	cancel_work_sync(&s_clean_work);
	destroy_workqueue(vip_task_wq);
	free_recv_time_map();
	vip_dbg("oplus_vip_task_exit\n");
}

module_init(oplus_vip_task_init);
module_exit(oplus_vip_task_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("oplus_network_vip_task");
