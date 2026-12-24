// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/rbtree.h>
#include <linux/hashtable.h>
#include <linux/crc32.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/netlink.h>
#include <net/pkt_sched.h>
#include <net/pkt_cls.h>
#include <net/sch_generic.h>

/* ======================================================================== */
/* ppq                                                                      */
/* ======================================================================== */

#define PPQ_MAX_BANDS	16
#define PPQ_MAX_DELTA_NS	(2 * NSEC_PER_SEC)

struct tc_ppq_qopt {
	u32 bands;
	u32 rate;		/* bytes per second */
};

struct ppq_sched_data {
	int bands;
	u64 rate;
	struct psched_ratecfg rate_prio;	/* 90%: band order */
	struct psched_ratecfg rate_rr;		/* 10%: round robin */
	s64 tokens_max;
	s64 max_delta;
	s64 tokens_prio;
	s64 tokens_rr;
	s64 last;
	int rr_next;
	struct tcf_proto __rcu *filter_list;
	struct tcf_block *block;
	struct Qdisc *queues[PPQ_MAX_BANDS];
	struct qdisc_watchdog watchdog;
};

static struct Qdisc *ppq_classify(struct sk_buff *skb, struct Qdisc *sch,
				  int *qerr)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	u32 band = skb->priority;
	struct tcf_result res;
	struct tcf_proto *fl;
	int err;

	*qerr = NET_XMIT_SUCCESS | __NET_XMIT_BYPASS;
	if (q->bands < 2 || q->bands > PPQ_MAX_BANDS)
		return NULL;
	if (TC_H_MAJ(skb->priority) != sch->handle) {
		fl = rcu_dereference_bh(q->filter_list);
		err = tcf_classify(skb, NULL, fl, &res, false);
		switch (err) {
		case TC_ACT_STOLEN:
		case TC_ACT_QUEUED:
		case TC_ACT_TRAP:
			*qerr = NET_XMIT_SUCCESS | __NET_XMIT_STOLEN;
			fallthrough;
		case TC_ACT_SHOT:
			return NULL;
		}
		if (!fl || err < 0)
			return q->queues[q->bands - 1];
		band = res.classid;
	}
	band = TC_H_MIN(band) - 1;
	if (band >= q->bands)
		band = q->bands - 1;
	return q->queues[band];
}

static int ppq_enqueue(struct sk_buff *skb, struct Qdisc *sch,
		       struct sk_buff **to_free)
{
	unsigned int len = qdisc_pkt_len(skb);
	struct Qdisc *qdisc;
	int ret;

	qdisc = ppq_classify(skb, sch, &ret);
	if (!qdisc) {
		if (ret & __NET_XMIT_BYPASS)
			qdisc_qstats_drop(sch);
		__qdisc_drop(skb, to_free);
		return ret;
	}
	ret = qdisc_enqueue(skb, qdisc, to_free);
	if (ret == NET_XMIT_SUCCESS) {
		sch->qstats.backlog += len;
		sch->q.qlen++;
		return NET_XMIT_SUCCESS;
	}
	if (net_xmit_drop_count(ret))
		qdisc_qstats_drop(sch);
	return ret;
}

/* charge @skb to a bucket; the floor keeps one max-delta of debt */
static void ppq_charge(struct ppq_sched_data *q, s64 *tokens,
		       const struct psched_ratecfg *r, struct sk_buff *skb)
{
	*tokens -= psched_l2t_ns(r, qdisc_pkt_len(skb));
	if (*tokens < -q->max_delta)
		*tokens = 1 - q->max_delta;
}

static struct sk_buff *ppq_dequeue(struct Qdisc *sch)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	s64 now = ktime_get(), delta = now - q->last;
	struct sk_buff *skb;
	int i;

	if (delta <= 0 || delta > q->max_delta)
		delta = q->max_delta;
	q->last = now;
	q->tokens_prio = min(q->tokens_prio + delta, q->tokens_max);
	q->tokens_rr = min(q->tokens_rr + delta, q->tokens_max);

	/* band 1 is strict priority */
	skb = q->queues[0]->dequeue(q->queues[0]);
	if (skb)
		goto prio;

	if (q->tokens_prio >= 0) {
		for (i = 1; i < q->bands; i++) {
			skb = q->queues[i]->dequeue(q->queues[i]);
			if (skb)
				goto prio;
		}
	} else if (q->tokens_rr >= 0) {
		for (i = 0; i < q->bands; i++) {
			int band = (q->rr_next + i) % q->bands;

			skb = q->queues[band]->dequeue(q->queues[band]);
			if (skb) {
				q->rr_next = (band + 1) % q->bands;
				ppq_charge(q, &q->tokens_rr, &q->rate_rr, skb);
				goto out;
			}
		}
	}
	goto out;
prio:
	ppq_charge(q, &q->tokens_prio, &q->rate_prio, skb);
out:
	if (max(q->tokens_prio, q->tokens_rr) < 0)
		qdisc_watchdog_schedule_range_ns(&q->watchdog,
			now - max(q->tokens_prio, q->tokens_rr), 0);
	if (skb) {
		qdisc_bstats_update(sch, skb);
		qdisc_qstats_backlog_dec(sch, skb);
		sch->q.qlen--;
	}
	return skb;
}

static void ppq_reset(struct Qdisc *sch)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	int i;

	qdisc_watchdog_cancel(&q->watchdog);
	for (i = 0; i < q->bands; i++)
		if (q->queues[i])
			qdisc_reset(q->queues[i]);
}

static void ppq_destroy(struct Qdisc *sch)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	int i;

	qdisc_watchdog_cancel(&q->watchdog);
	tcf_block_put(q->block);
	for (i = 0; i < q->bands; i++)
		if (q->queues[i])
			qdisc_put(q->queues[i]);
}

static int ppq_tune(struct Qdisc *sch, struct nlattr *opt,
		    struct netlink_ext_ack *extack)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	struct Qdisc *queues[PPQ_MAX_BANDS];
	struct tc_ratespec rspec = { .linklayer = TC_LINKLAYER_ETHERNET };
	int oldbands = q->bands, i;
	struct tc_ppq_qopt *qopt;

	if (!opt || nla_len(opt) < sizeof(*qopt))
		return -EINVAL;
	qopt = nla_data(opt);
	if (qopt->bands < 2 || qopt->bands > PPQ_MAX_BANDS)
		return -EINVAL;

	/* create the new bands before taking the tree lock */
	for (i = oldbands; i < qopt->bands; i++) {
		queues[i] = qdisc_create_dflt(sch->dev_queue, &pfifo_qdisc_ops,
					      TC_H_MAKE(sch->handle, i + 1), extack);
		if (!queues[i]) {
			while (i > oldbands)
				qdisc_put(queues[--i]);
			return -ENOMEM;
		}
	}

	sch_tree_lock(sch);
	q->bands = qopt->bands;
	q->rate = qopt->rate;
	psched_ratecfg_precompute(&q->rate_rr, &rspec, q->rate / 10);
	psched_ratecfg_precompute(&q->rate_prio, &rspec, q->rate - q->rate / 10);
	q->tokens_prio = 0;
	q->tokens_rr = 0;
	q->tokens_max = 0;
	q->max_delta = PPQ_MAX_DELTA_NS;
	q->last = ktime_get();
	q->rr_next = 0;
	for (i = q->bands; i < oldbands; i++)
		qdisc_purge_queue(q->queues[i]);
	for (i = oldbands; i < q->bands; i++) {
		q->queues[i] = queues[i];
		if (q->queues[i] != &noop_qdisc)
			qdisc_hash_add(q->queues[i], true);
	}
	sch_tree_unlock(sch);

	for (i = q->bands; i < oldbands; i++)
		qdisc_put(q->queues[i]);
	return 0;
}

static int ppq_init(struct Qdisc *sch, struct nlattr *opt,
		    struct netlink_ext_ack *extack)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	int err;

	qdisc_watchdog_init(&q->watchdog, sch);
	if (!opt)
		return -EINVAL;
	err = tcf_block_get(&q->block, &q->filter_list, sch, extack);
	if (err)
		return err;
	return ppq_tune(sch, opt, extack);
}

static int ppq_dump(struct Qdisc *sch, struct sk_buff *skb)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	unsigned char *b = skb_tail_pointer(skb);
	struct tc_ppq_qopt opt = { .bands = q->bands, .rate = q->rate };

	if (nla_put(skb, TCA_OPTIONS, sizeof(opt), &opt)) {
		nlmsg_trim(skb, b);
		return -1;
	}
	return skb->len;
}

static int ppq_graft(struct Qdisc *sch, unsigned long arg, struct Qdisc *new,
		     struct Qdisc **old, struct netlink_ext_ack *extack)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	unsigned long band = arg - 1;

	if (band >= (unsigned long)q->bands)
		return -EINVAL;

	if (!new) {
		new = qdisc_create_dflt(sch->dev_queue, &pfifo_qdisc_ops,
					TC_H_MAKE(sch->handle, arg), extack);
		if (!new)
			new = &noop_qdisc;
		else
			qdisc_hash_add(new, true);
	}
	*old = qdisc_replace(sch, new, &q->queues[band]);
	return 0;
}

static struct Qdisc *ppq_leaf(struct Qdisc *sch, unsigned long arg)
{
	struct ppq_sched_data *q = qdisc_priv(sch);

	if (arg - 1 >= (unsigned long)q->bands)
		return NULL;

	return q->queues[arg - 1];
}

static unsigned long ppq_find(struct Qdisc *sch, u32 classid)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	unsigned long band = TC_H_MIN(classid);

	if (band - 1 >= q->bands)
		return 0;
	return band;
}

static unsigned long ppq_bind(struct Qdisc *sch, unsigned long parent,
			      u32 classid)
{
	return ppq_find(sch, classid);
}

static void ppq_unbind(struct Qdisc *sch, unsigned long cl)
{
}

static int ppq_dump_class(struct Qdisc *sch, unsigned long cl,
			  struct sk_buff *skb, struct tcmsg *tcm)
{
	struct ppq_sched_data *q = qdisc_priv(sch);

	if (cl - 1 >= (unsigned long)q->bands)
		return -EINVAL;

	tcm->tcm_handle |= TC_H_MIN(cl);
	tcm->tcm_info = q->queues[cl - 1]->handle;
	return 0;
}

static int ppq_dump_class_stats(struct Qdisc *sch, unsigned long cl,
				struct gnet_dump *d)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	struct Qdisc *cl_q;

	if (cl - 1 >= (unsigned long)q->bands)
		return -EINVAL;
	cl_q = q->queues[cl - 1];

	if (gnet_stats_copy_basic(d, cl_q->cpu_bstats, &cl_q->bstats, true) < 0 ||
	    qdisc_qstats_copy(d, cl_q) < 0)
		return -1;
	return 0;
}

static void ppq_walk(struct Qdisc *sch, struct qdisc_walker *arg)
{
	struct ppq_sched_data *q = qdisc_priv(sch);
	int band;

	if (arg->stop)
		return;
	for (band = 0; band < q->bands; band++) {
		if (arg->count < arg->skip) {
			arg->count++;
			continue;
		}
		if (arg->fn(sch, band + 1, arg) < 0) {
			arg->stop = 1;
			break;
		}
		arg->count++;
	}
}

static struct tcf_block *ppq_tcf_block(struct Qdisc *sch, unsigned long cl,
				       struct netlink_ext_ack *extack)
{
	struct ppq_sched_data *q = qdisc_priv(sch);

	return cl ? NULL : q->block;
}

static const struct Qdisc_class_ops ppq_class_ops = {
	.graft		= ppq_graft,
	.leaf		= ppq_leaf,
	.find		= ppq_find,
	.walk		= ppq_walk,
	.tcf_block	= ppq_tcf_block,
	.bind_tcf	= ppq_bind,
	.unbind_tcf	= ppq_unbind,
	.dump		= ppq_dump_class,
	.dump_stats	= ppq_dump_class_stats,
};

static struct Qdisc_ops ppq_qdisc_ops __read_mostly = {
	.cl_ops		= &ppq_class_ops,
	.id		= "ppq",
	.priv_size	= sizeof(struct ppq_sched_data),
	.enqueue	= ppq_enqueue,
	.dequeue	= ppq_dequeue,
	.peek		= qdisc_peek_dequeued,
	.init		= ppq_init,
	.reset		= ppq_reset,
	.destroy	= ppq_destroy,
	.change		= ppq_tune,
	.dump		= ppq_dump,
	.owner		= THIS_MODULE,
};

/* ======================================================================== */
/* tsd                                                                      */
/* ======================================================================== */

#define TSD_TAG			"sched_tsd"
#define TSD_MAX_TICKS		0x1bf08eb0u	/* < 30 s in 64 ns ticks */
#define TSD_MAX_LATENCY_NS	(30ULL * NSEC_PER_SEC)
#define TSD_TUPLE_BITS		10
#define TSD_TUPLE_MAX		1024
#define TSD_TUPLE_IDLE_NS	(15ULL * NSEC_PER_SEC)
#define TSD_SOCK_CHECK_DELAY	(15 * HZ)

struct tc_tsd_qopt {
	u32 latency;		/* psched ticks (64 ns) */
	u32 release;		/* 1: release all queued packets now */
};

/* flow key: CRC32 over these 40 bytes */
struct tsd_tuple {
	u32 saddr[4];		/* v4: host-order address in [0] */
	u32 daddr[4];
	u16 sport, dport;	/* host order, 0 for ICMP */
	u8 proto;
	u8 pad[3];
};

struct tsd_tuple_entry {
	struct tsd_tuple tuple;
	u64 last_time;		/* ktime of the flow's last packet */
	u64 overlay;		/* had packets pushed by an active step */
	u64 key;
	u64 latency;		/* the flow's own extra latency, ns */
	struct hlist_node node;
};

struct tsd_sched_data {
	struct rb_root t_root;
	struct sk_buff *t_head;
	struct sk_buff *t_tail;
	u64 latency;			/* base latency, ns */
	struct qdisc_watchdog watchdog;
	DECLARE_HASHTABLE(tuples, TSD_TUPLE_BITS);
	u32 tuple_num;
	struct hlist_head delay_works;
	struct delayed_work sock_check;
	struct Qdisc *sch;
};

/* one latency step, undone when it expires */
struct tsd_delay_work {
	struct hlist_node node;
	struct delayed_work work;
	struct Qdisc *sch;
	u64 latency;
};

struct tsd_skb_cb {
	u64 time_to_send;
};

static struct tsd_skb_cb *tsd_skb_cb(struct sk_buff *skb)
{
	qdisc_cb_private_validate(skb, sizeof(struct tsd_skb_cb));
	return (struct tsd_skb_cb *)qdisc_skb_cb(skb)->data;
}

static int get_match_tuple_by_skb(struct sk_buff *skb, struct tsd_tuple *t)
{
	if (skb->protocol == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6h = ipv6_hdr(skb);

		t->proto = ip6h->nexthdr;
		memcpy(t->saddr, &ip6h->saddr, 16);
		memcpy(t->daddr, &ip6h->daddr, 16);
	} else if (skb->protocol == htons(ETH_P_IP)) {
		const struct iphdr *iph = ip_hdr(skb);

		t->proto = iph->protocol;
		t->saddr[0] = ntohl(iph->saddr);
		t->daddr[0] = ntohl(iph->daddr);
	} else {
		return -1;
	}
	if (t->proto != IPPROTO_ICMP && t->proto != IPPROTO_TCP &&
	    t->proto != IPPROTO_UDP)
		return -1;
	if (t->proto != IPPROTO_ICMP) {
		const struct udphdr *uh = udp_hdr(skb);	/* ports only */

		t->sport = ntohs(uh->source);
		t->dport = ntohs(uh->dest);
	}
	return 0;
}

/* CRC32 key of @skb's flow, 0 if none */
static u64 tsd_skb_key(struct sk_buff *skb)
{
	struct tsd_tuple t = {};

	if (get_match_tuple_by_skb(skb, &t))
		return 0;
	return crc32_be(0, (u8 *)&t, sizeof(t));
}

static struct tsd_tuple_entry *tsd_find(struct tsd_sched_data *q, u64 key)
{
	struct tsd_tuple_entry *e;

	hash_for_each_possible(q->tuples, e, node, key)
		if (e->key == key)
			return e;
	return NULL;
}

static void tsd_free_tuples(struct tsd_sched_data *q)
{
	struct tsd_tuple_entry *e;
	struct hlist_node *tmp;
	int bkt;

	hash_for_each_safe(q->tuples, bkt, tmp, e, node) {
		hash_del(&e->node);
		kfree(e);
	}
	q->tuple_num = 0;
}

/* latency for @skb: base + the flow's own, registering new flows */
static u64 get_latency_by_tuple(struct tsd_sched_data *q, struct sk_buff *skb)
{
	struct tsd_tuple_entry *e;
	struct tsd_tuple t = {};
	u64 key;

	if (get_match_tuple_by_skb(skb, &t))
		return 0;
	key = crc32_be(0, (u8 *)&t, sizeof(t));
	if (!key)
		return 0;
	e = tsd_find(q, key);
	if (e) {
		e->last_time = ktime_get();
		return q->latency + e->latency;
	}
	if (q->tuple_num > TSD_TUPLE_MAX) {
		pr_info(TSD_TAG "get_latency_by_tuple: sock num exceed!");
		return 0;
	}
	if (!q->latency)
		return 0;
	e = kzalloc(sizeof(*e), GFP_ATOMIC);
	if (!e) {
		pr_info(TSD_TAG "get_latency_by_tuple: kzalloc failed");
		return 0;
	}
	e->tuple = t;
	e->key = key;
	e->last_time = ktime_get();
	hash_add(q->tuples, &e->node, key);
	q->tuple_num++;
	return q->latency;
}

/* netem-style tfifo: in-order tail list, rbtree for out-of-order inserts */
static void tfifo_enqueue(struct sk_buff *nskb, struct Qdisc *sch)
{
	struct tsd_sched_data *q = qdisc_priv(sch);
	u64 tnext = tsd_skb_cb(nskb)->time_to_send;

	if (!q->t_tail || tnext >= tsd_skb_cb(q->t_tail)->time_to_send) {
		if (q->t_tail)
			q->t_tail->next = nskb;
		else
			q->t_head = nskb;
		q->t_tail = nskb;
	} else {
		struct rb_node **p = &q->t_root.rb_node, *parent = NULL;

		while (*p) {
			struct sk_buff *skb;

			parent = *p;
			skb = rb_to_skb(parent);
			if (tnext >= tsd_skb_cb(skb)->time_to_send)
				p = &parent->rb_right;
			else
				p = &parent->rb_left;
		}
		rb_link_node(&nskb->rbnode, parent, p);
		rb_insert_color(&nskb->rbnode, &q->t_root);
	}
	sch->q.qlen++;
}

static struct sk_buff *tfifo_first(struct tsd_sched_data *q)
{
	struct sk_buff *skb = skb_rb_first(&q->t_root);
	struct sk_buff *head = q->t_head;

	if (!skb)
		return head;
	if (head && tsd_skb_cb(head)->time_to_send <= tsd_skb_cb(skb)->time_to_send)
		return head;
	return skb;
}

static int tsd_enqueue(struct sk_buff *skb, struct Qdisc *sch,
		       struct sk_buff **to_free)
{
	struct tsd_sched_data *q = qdisc_priv(sch);
	u64 now = ktime_get();

	tsd_skb_cb(skb)->time_to_send = now + get_latency_by_tuple(q, skb);
	tfifo_enqueue(skb, sch);
	sch->qstats.backlog += qdisc_pkt_len(skb);
	return NET_XMIT_SUCCESS;
}

static struct sk_buff *tsd_dequeue(struct Qdisc *sch)
{
	struct tsd_sched_data *q = qdisc_priv(sch);
	struct sk_buff *skb, *next;
	u64 now;

	skb = tfifo_first(q);
	if (!skb)
		return NULL;
	now = ktime_get();
	if (now < tsd_skb_cb(skb)->time_to_send) {
		qdisc_watchdog_schedule_range_ns(&q->watchdog,
						 tsd_skb_cb(skb)->time_to_send, 0);
		return NULL;
	}

	if (skb == q->t_head) {
		q->t_head = skb->next;
		if (!q->t_head)
			q->t_tail = NULL;
	} else {
		rb_erase(&skb->rbnode, &q->t_root);
	}
	skb->next = NULL;
	skb->prev = NULL;
	skb->dev = qdisc_dev(sch);

	next = tfifo_first(q);
	if (next && now < tsd_skb_cb(next)->time_to_send) {
		qdisc_watchdog_schedule_range_ns(&q->watchdog,
						 tsd_skb_cb(next)->time_to_send, 0);
		__netif_schedule(qdisc_root(sch));
	}

	qdisc_qstats_backlog_dec(sch, skb);
	qdisc_bstats_update(sch, skb);
	sch->q.qlen--;
	return skb;
}

static void tsd_reset(struct Qdisc *sch)
{
	struct tsd_sched_data *q = qdisc_priv(sch);
	struct rb_node *p = rb_first(&q->t_root);

	while (p) {
		struct sk_buff *skb = rb_to_skb(p);

		p = rb_next(p);
		rb_erase(&skb->rbnode, &q->t_root);
		rtnl_kfree_skbs(skb, skb);
	}
	rtnl_kfree_skbs(q->t_head, q->t_tail);
	q->t_head = NULL;
	q->t_tail = NULL;
	qdisc_watchdog_cancel(&q->watchdog);
}

/* step == 0: release every queued packet now; else push the ones due
 * within @step back by @step and mark their flows */
static void tsd_shift_skb(struct tsd_sched_data *q, struct sk_buff *skb,
			  u64 now, u64 step)
{
	struct tsd_tuple_entry *e;
	u64 *t = &tsd_skb_cb(skb)->time_to_send;
	u64 key;

	if (!step) {
		*t = now;
		return;
	}
	if (*t >= now + step)
		return;
	*t += step;
	key = tsd_skb_key(skb);
	if (key && (e = tsd_find(q, key))) {
		pr_info(TSD_TAG "update_overlay_flag: tuple_key = %llu", key);
		e->overlay = 1;
	}
}

static void tsd_latency_update(struct tsd_sched_data *q, u64 step)
{
	u64 now = ktime_get();
	struct sk_buff *skb;
	struct rb_node *p;

	for (skb = q->t_head; skb; skb = (skb == q->t_tail) ? NULL : skb->next)
		tsd_shift_skb(q, skb, now, step);
	for (p = rb_first(&q->t_root); p; p = rb_next(p))
		tsd_shift_skb(q, rb_to_skb(p), now, step);

	skb = tfifo_first(q);
	if (skb) {
		qdisc_watchdog_cancel(&q->watchdog);
		qdisc_watchdog_schedule_range_ns(&q->watchdog,
						 tsd_skb_cb(skb)->time_to_send, 0);
	}
}

/*
 * sch_tree_lock() for the delayed works. They run without RTNL, which
 * qdisc_root_sleeping_lock() insists on, so RCU keeps the root qdisc alive
 * until the lock is dropped again.
 */
static spinlock_t *tsd_work_lock(struct Qdisc *sch)
{
	spinlock_t *lock;

	rcu_read_lock();
	lock = qdisc_lock(sch->flags & TCQ_F_MQROOT ? sch : qdisc_root_sleeping(sch));
	spin_lock_bh(lock);
	return lock;
}

static void tsd_work_unlock(spinlock_t *lock)
{
	spin_unlock_bh(lock);
	rcu_read_unlock();
}

/* a latency step expired: drop it from the base, keep it on active flows */
static void tsd_delay_work_fun(struct work_struct *work)
{
	struct tsd_delay_work *dw =
		container_of(to_delayed_work(work), struct tsd_delay_work, work);
	struct Qdisc *sch = dw->sch;
	struct tsd_sched_data *q = qdisc_priv(sch);
	struct tsd_tuple_entry *e;
	struct tsd_delay_work *it;
	spinlock_t *lock;
	u64 now;
	int bkt;

	lock = tsd_work_lock(sch);
	q->latency = q->latency >= dw->latency ? q->latency - dw->latency : 0;
	now = ktime_get();
	hash_for_each(q->tuples, bkt, e, node) {
		if (now - e->last_time <= dw->latency || e->overlay) {
			pr_info(TSD_TAG " update latency, item->tuple->key = %llu, latency = %llu",
				e->key, e->latency);
			e->overlay = 0;
			e->latency += dw->latency;
		}
	}
	/* free ourselves unless tsd_destroy has already taken the list */
	hlist_for_each_entry(it, &q->delay_works, node) {
		if (it == dw) {
			hlist_del(&dw->node);
			kfree(dw);
			break;
		}
	}
	tsd_work_unlock(lock);
}

/* forget flows idle for 15 s */
static void tsd_sock_check(struct work_struct *work)
{
	struct tsd_sched_data *q =
		container_of(to_delayed_work(work), struct tsd_sched_data, sock_check);
	struct tsd_tuple_entry *e;
	struct hlist_node *tmp;
	spinlock_t *lock;
	u64 now;
	int bkt;

	if (!q->sch) {
		pr_info(TSD_TAG " tsd_timer_function q is null");
		return;
	}
	lock = tsd_work_lock(q->sch);
	now = ktime_get();
	hash_for_each_safe(q->tuples, bkt, tmp, e, node) {
		if (now - e->last_time <= TSD_TUPLE_IDLE_NS)
			continue;
		q->tuple_num--;
		pr_info(TSD_TAG " tsd_sock_check: tuple_key = %llu, q->latency_tuple_num = %u",
			e->key, q->tuple_num);
		hash_del(&e->node);
		kfree(e);
	}
	tsd_work_unlock(lock);
	queue_delayed_work(system_wq, &q->sock_check, TSD_SOCK_CHECK_DELAY);
}

static int tsd_change(struct Qdisc *sch, struct nlattr *opt,
		      struct netlink_ext_ack *extack)
{
	struct tsd_sched_data *q = qdisc_priv(sch);
	struct tsd_delay_work *dw;
	struct tc_tsd_qopt *qopt;
	u64 step;

	if (!opt || nla_len(opt) < sizeof(*qopt))
		return -EINVAL;
	qopt = nla_data(opt);
	step = (u64)qopt->latency << 6;		/* PSCHED_TICKS2NS */
	if (qopt->latency > TSD_MAX_TICKS) {
		pr_info(TSD_TAG " tsd_change: latency %llu exceeds maximum %llu",
			step, TSD_MAX_LATENCY_NS);
		return -EINVAL;
	}
	q->latency = step;

	sch_tree_lock(sch);
	if (qopt->release == 1) {
		tsd_latency_update(q, 0);
		tsd_free_tuples(q);
	}
	if (step) {
		tsd_latency_update(q, step);
		dw = kzalloc(sizeof(*dw), GFP_ATOMIC);
		if (!dw) {
			pr_info(TSD_TAG " tsd_change: kzalloc tsd_delay_work failed");
			sch_tree_unlock(sch);
			return -EINVAL;
		}
		dw->sch = sch;
		dw->latency = step;
		hlist_add_head(&dw->node, &q->delay_works);
		INIT_DELAYED_WORK(&dw->work, tsd_delay_work_fun);
		queue_delayed_work(system_wq, &dw->work, div_u64(step, NSEC_PER_SEC / HZ));
		queue_delayed_work(system_wq, &q->sock_check, TSD_SOCK_CHECK_DELAY);
	}
	sch_tree_unlock(sch);
	pr_info(TSD_TAG " tsd_change: step_latency = %llu, release_flag = %u \n",
		step, qopt->release);
	return 0;
}

static int tsd_init(struct Qdisc *sch, struct nlattr *opt,
		    struct netlink_ext_ack *extack)
{
	struct tsd_sched_data *q = qdisc_priv(sch);

	pr_info(TSD_TAG " tsd_init: qdisc = %p \n", sch);
	qdisc_watchdog_init(&q->watchdog, sch);
	hash_init(q->tuples);
	INIT_HLIST_HEAD(&q->delay_works);
	INIT_DELAYED_WORK(&q->sock_check, tsd_sock_check);
	q->sch = sch;
	if (!opt)
		return -EINVAL;
	return tsd_change(sch, opt, extack);
}

static void tsd_destroy(struct Qdisc *sch)
{
	struct tsd_sched_data *q = qdisc_priv(sch);
	struct tsd_delay_work *dw;
	struct hlist_node *tmp;
	HLIST_HEAD(works);

	pr_info(TSD_TAG " tsd_destroy: qdisc = %p \n", sch);
	qdisc_watchdog_cancel(&q->watchdog);
	cancel_delayed_work_sync(&q->sock_check);
	tsd_free_tuples(q);

	sch_tree_lock(sch);
	hlist_move_list(&q->delay_works, &works);
	sch_tree_unlock(sch);
	hlist_for_each_entry_safe(dw, tmp, &works, node) {
		pr_info(TSD_TAG "tsd_clear_all_delay_work: %p\n", dw);
		cancel_delayed_work_sync(&dw->work);
		kfree(dw);
	}
	q->sch = NULL;
}

static int tsd_dump(struct Qdisc *sch, struct sk_buff *skb)
{
	struct tsd_sched_data *q = qdisc_priv(sch);
	unsigned char *b = skb_tail_pointer(skb);
	u64 ticks = q->latency >> 6;

	if (nla_put(skb, TCA_OPTIONS, sizeof(ticks), &ticks)) {
		nlmsg_trim(skb, b);
		return -1;
	}
	return skb->len;
}

static_assert(sizeof(struct tsd_sched_data) == 0x20e8);

static struct Qdisc_ops tsd_qdisc_ops __read_mostly = {
	.id		= "tsd",
	.priv_size	= sizeof(struct tsd_sched_data),
	.enqueue	= tsd_enqueue,
	.dequeue	= tsd_dequeue,
	.peek		= qdisc_peek_dequeued,
	.init		= tsd_init,
	.reset		= tsd_reset,
	.destroy	= tsd_destroy,
	.change		= tsd_change,
	.dump		= tsd_dump,
	.owner		= THIS_MODULE,
};

/* ======================================================================== */

static int __init oplus_network_sched_init(void)
{
	int ret;

	pr_info("ppq_module_init");
	ret = register_qdisc(&ppq_qdisc_ops);
	if (ret)
		return ret;
	pr_info(TSD_TAG " tsd_module_init");
	ret = register_qdisc(&tsd_qdisc_ops);
	if (ret)
		unregister_qdisc(&ppq_qdisc_ops);
	return ret;
}

static void __exit oplus_network_sched_exit(void)
{
	pr_info("ppq_module_exit");
	unregister_qdisc(&ppq_qdisc_ops);
	pr_info(TSD_TAG "tsd_module_exit");
	unregister_qdisc(&tsd_qdisc_ops);
}

module_init(oplus_network_sched_init);
module_exit(oplus_network_sched_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("oplus_network_sched");
