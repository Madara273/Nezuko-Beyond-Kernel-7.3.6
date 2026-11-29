// SPDX-License-Identifier: GPL-2.0
/*
 * "rsmcgenl" generic-netlink front end of the X801 driver.
 *
 * Userspace sends command 1 with the ML message type in genlmsghdr.reserved:
 *   0 REG            sender port becomes the "phy" daemon (receives uplink)
 *   1 REQ            struct rsmc_msg follows the genl header; types 1/2 are
 *                    queued for the SPI thread, everything else for the
 *                    downlink thread (-> rsmc_device_msg_proc)
 *   2 HEARTBEAT      daemon keepalive; 1250 jiffies without one powers off
 *   3 USER           sender becomes the "user" port, gets the power status
 *   4 USER_POWER_OFF sender becomes the "user" port, chip is powered off
 * Uplink messages go back as attribute 0 of command 1 to the phy port.
 *
 * Three 100-slot rings carry messages between contexts: up (kernel ->
 * phy), dn_inter (-> downlink thread) and dn_spi (-> SPI thread).
 */
#include <linux/kthread.h>
#include <linux/semaphore.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <uapi/linux/sched/types.h>
#include <net/genetlink.h>
#include "rsmc_x801.h"

#define RING_SIZE		100
#define HB_PERIOD		250	/* jiffies */
#define HB_TX_MIN_GAP		500	/* only ping the chip if idle this long */
#define HB_LOST			1250

enum { ML_MSG_REG, ML_MSG_REQ, ML_MSG_HEARTBEAT, ML_MSG_USER, ML_MSG_USER_POWER_OFF };

struct rsmc_ring {
	spinlock_t lock;
	u32 wr, rd;
	void *slot[RING_SIZE];
};

static struct {
	u32 phy_pid;
	struct task_struct *up_thread;
	struct task_struct *dn_thread;
	int inited;
	struct semaphore up_sem;
	struct semaphore dn_sem;
	rsmc_msg_fn device_fn;
	struct timer_list hb_timer;
	bool hb_running;
	unsigned long native_hb;
	unsigned long soc_rx;
	unsigned long soc_tx;
	struct rsmc_ring dn_inter;
	struct rsmc_ring dn_spi;
	struct rsmc_ring up;
} g_nl_ctx = {
	.dn_inter.lock = __SPIN_LOCK_UNLOCKED(g_nl_ctx.dn_inter.lock),
	.dn_spi.lock = __SPIN_LOCK_UNLOCKED(g_nl_ctx.dn_spi.lock),
	.up.lock = __SPIN_LOCK_UNLOCKED(g_nl_ctx.up.lock),
};

static DEFINE_MUTEX(g_send_mtx);
static DEFINE_MUTEX(g_recv_mtx);
static DEFINE_SPINLOCK(g_user_pid_lock);
static u32 g_user_pid;

/* power-status report to the user port: type carries the status */
static struct rsmc_msg ldo_msg = { .type = 2, .len = sizeof(struct rsmc_msg) };

static int rsmc_netlink_recv(struct sk_buff *skb, struct genl_info *info);

static const struct genl_ops rsmc_genl_ops[] = {
	{ .cmd = 1, .doit = rsmc_netlink_recv },
};

static struct genl_family rsmc_genl_family = {
	.name = "rsmcgenl",
	.version = 1,
	.maxattr = 4,
	.ops = rsmc_genl_ops,
	.n_ops = ARRAY_SIZE(rsmc_genl_ops),
	.resv_start_op = 2,
	.module = THIS_MODULE,
};

static void ring_clear_locked(struct rsmc_ring *r)
{
	int i;

	for (i = 0; i < RING_SIZE; i++) {
		kvfree(r->slot[i]);
		r->slot[i] = NULL;
	}
	r->wr = r->rd = 0;
}

static void ring_clear(struct rsmc_ring *r)
{
	spin_lock_bh(&r->lock);
	ring_clear_locked(r);
	spin_unlock_bh(&r->lock);
}

/*
 * Copy @msg into @r. A full ring drops the new message (up ring) or flushes
 * everything queued (downlink rings, @flush_on_full). Returns true if queued.
 */
static bool ring_put(struct rsmc_ring *r, const struct rsmc_msg *msg, bool flush_on_full)
{
	/* consumers read RSMC_MSG_MAX + an antenna word past the header */
	void *copy = kvzalloc(max_t(size_t, msg->len, 0x200), GFP_ATOMIC);

	if (!copy) {
		rsmc_info("kvmalloc failed");
		return false;
	}
	memcpy(copy, msg, msg->len);

	spin_lock_bh(&r->lock);
	if ((r->rd - r->wr + RING_SIZE) % RING_SIZE == 1) {
		if (flush_on_full)
			ring_clear_locked(r);
		spin_unlock_bh(&r->lock);
		rsmc_info("msg overlap");
		kvfree(copy);
		return false;
	}
	r->slot[r->wr] = copy;
	r->wr = (r->wr + 1) % RING_SIZE;
	spin_unlock_bh(&r->lock);
	return true;
}

static void *ring_get(struct rsmc_ring *r)
{
	struct rsmc_msg *msg = NULL;

	spin_lock_bh(&r->lock);
	if (r->wr != r->rd) {
		msg = r->slot[r->rd];
		r->slot[r->rd] = NULL;
		r->rd = (r->rd + 1) % RING_SIZE;
		if (!msg)
			rsmc_info("list is null");
	}
	spin_unlock_bh(&r->lock);
	if (msg)
		rsmc_info("msg id=%d", msg->type);
	return msg;
}

static bool ring_msg_ok(const struct rsmc_msg *msg)
{
	if (!msg)
		return false;
	rsmc_info("enter, type:%d,module:%d,len:%d", msg->type, msg->module, msg->len);
	if (g_nl_ctx.inited != 1) {
		rsmc_info("module not inited");
		return false;
	}
	return true;
}

/* kernel -> phy daemon; installed as the device layer's send function */
static void rsmc_nl_up_msg_notify(void *data)
{
	struct rsmc_msg *msg = data;

	if (!ring_msg_ok(msg))
		return;
	if (ring_put(&g_nl_ctx.up, msg, false))
		up(&g_nl_ctx.up_sem);
}

static void rsmc_nl_dn_msg_notify_spi(const void *msg)
{
	if (!ring_msg_ok(msg))
		return;
	if (ring_put(&g_nl_ctx.dn_spi, msg, true))
		up_spi_sema();
}

static void rsmc_nl_dn_msg_notify_inter(const void *msg)
{
	if (!ring_msg_ok(msg))
		return;
	if (ring_put(&g_nl_ctx.dn_inter, msg, true))
		up(&g_nl_ctx.dn_sem);
}

/* same queue, used from timer callbacks */
void rsmc_nl_dn_msg_notify_inter_nonblock(const void *msg)
{
	rsmc_nl_dn_msg_notify_inter(msg);
}

void rsmc_clear_dn_inter_msg_list(void)
{
	ring_clear(&g_nl_ctx.dn_inter);
}

void rsmc_clear_dn_spi_msg_list(void)
{
	ring_clear(&g_nl_ctx.dn_spi);
}

void *rsmc_nl_dn_get_spi_msg(void)
{
	return ring_get(&g_nl_ctx.dn_spi);
}

static int rsmc_genl_send(const struct rsmc_msg *msg, u32 pid)
{
	struct sk_buff *skb;
	void *hdr;
	int ret;

	if (!pid) {
		rsmc_info("err pid = %d", pid);
		return -1;
	}
	skb = genlmsg_new(nla_total_size(msg->len), GFP_ATOMIC);
	if (!skb) {
		rsmc_info("alloc skb fail");
		return -1;
	}
	hdr = genlmsg_put(skb, 0, 0, &rsmc_genl_family, 0, 1);
	if (!hdr || nla_put(skb, 0, msg->len, msg)) {
		nlmsg_free(skb);
		return -1;
	}
	genlmsg_end(skb, hdr);
	ret = netlink_unicast(init_net.genl_sock, skb, pid, MSG_DONTWAIT);
	ret = min(ret, 0);
	rsmc_info("send msg to phy,ret:%d", ret);
	return ret;
}

static int rsmc_nl_up_notify_event_x801(const struct rsmc_msg *msg)
{
	int ret;

	mutex_lock(&g_send_mtx);
	ret = rsmc_genl_send(msg, g_nl_ctx.phy_pid);
	mutex_unlock(&g_send_mtx);
	return ret;
}

static int rsmc_user_notify(const struct rsmc_msg *msg)
{
	u32 pid;
	int ret;

	rsmc_info("rsmc_user_notify");
	mutex_lock(&g_send_mtx);
	spin_lock(&g_user_pid_lock);
	pid = g_user_pid;
	spin_unlock(&g_user_pid_lock);
	ret = rsmc_genl_send(msg, pid);
	mutex_unlock(&g_send_mtx);
	return ret;
}

void rsmc_process_cmd_x801(struct rsmc_msg *msg)
{
	if (!msg)
		return;
	rsmc_info("enter, type:%d,module:%d", msg->type, msg->module);
	if (msg->module) {
		rsmc_info("module not kernel %d", msg->module);
		return;
	}
	if ((msg->type - RSMC_MSG_HB_LOST < 5 || msg->type < 3) && g_nl_ctx.device_fn)
		g_nl_ctx.device_fn(msg);
	rsmc_info("exit");
}

static void rsmc_nl_dn_msg_dipatch(const struct rsmc_msg *msg)
{
	if (msg->type == RSMC_MSG_DATA || msg->type == RSMC_MSG_ANT_DATA)
		rsmc_nl_dn_msg_notify_spi(msg);
	else
		rsmc_nl_dn_msg_notify_inter(msg);
}

static void rsmc_heartbeat_process(void)
{
	rsmc_info("heartbeat");
	g_nl_ctx.native_hb = jiffies;
}

static int rsmc_netlink_recv(struct sk_buff *skb, struct genl_info *info)
{
	const struct nlmsghdr *nlh = info->nlhdr;
	const struct genlmsghdr *ghdr;
	const struct rsmc_msg *msg;

	if (g_nl_ctx.inited != 1) {
		rsmc_info("module not inited");
		return -EINVAL;
	}

	mutex_lock(&g_recv_mtx);
	if (skb->len < NLMSG_HDRLEN) {
		rsmc_info("skb len error");
		goto out;
	}
	if (!nlh) {
		rsmc_info("nlh = NULL");
		goto out;
	}
	if (nlh->nlmsg_len < NLMSG_HDRLEN || nlh->nlmsg_len > skb->len) {
		rsmc_info("nlmsg len error");
		goto out;
	}
	ghdr = nlmsg_data(nlh);

	switch (ghdr->reserved) {
	case ML_MSG_REG:
		pr_info("INFO(%s:%d) rsmc proc ML_MSG_REG\n", kbasename(__FILE__), __LINE__);
		g_nl_ctx.phy_pid = nlh->nlmsg_pid;
		pr_info("INFO(%s:%d) phy pid is %d\n", kbasename(__FILE__), __LINE__, g_nl_ctx.phy_pid);
		break;
	case ML_MSG_REQ:
		pr_info("INFO(%s:%d) rsmc proc NL_MSG_REQ\n", kbasename(__FILE__), __LINE__);
		msg = genlmsg_data(ghdr);

		if (nlh->nlmsg_len < GENL_HDRLEN + NLMSG_HDRLEN + sizeof(*msg) ||
		    msg->len < sizeof(*msg) ||
		    msg->len > nlh->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN) {
			rsmc_info("nl msg null");
			break;
		}
		rsmc_nl_dn_msg_dipatch(msg);
		break;
	case ML_MSG_HEARTBEAT:
		pr_info("INFO(%s:%d) rsmc proc NL_MSG_HEARTBEAT\n", kbasename(__FILE__), __LINE__);
		rsmc_heartbeat_process();
		break;
	case ML_MSG_USER:
		pr_info("INFO(%s:%d) rsmc proc NL_MSG_USER\n", kbasename(__FILE__), __LINE__);
		spin_lock(&g_user_pid_lock);
		g_user_pid = nlh->nlmsg_pid;
		spin_unlock(&g_user_pid_lock);
		ldo_msg.type = rsmc_check_power_status_x801();
		rsmc_user_notify(&ldo_msg);
		break;
	case ML_MSG_USER_POWER_OFF:
		pr_info("INFO(%s:%d) rsmc proc NL_MSG_USER_POWER_OFF\n", kbasename(__FILE__), __LINE__);
		spin_lock(&g_user_pid_lock);
		g_user_pid = nlh->nlmsg_pid;
		spin_unlock(&g_user_pid_lock);
		rsmc_user_power_off_x801();
		break;
	}
out:
	mutex_unlock(&g_recv_mtx);
	return 0;
}

static void send_up_soc_err(void)
{
	struct {
		struct rsmc_msg hdr;
		char data[RSMC_DATA_MAX];
	} m = { .hdr = { RSMC_MSG_SOC_ERR, RSMC_MSG_MAX, 1 } };

	rsmc_info("data len: %zu,data: %s", strnlen(m.data, RSMC_DATA_MAX), m.data);
	send_msg_to_ctrl_x801(&m);
}

/* "$HRT,<msecs>*<xor>\r\n", NMEA-style checksum over the text between $ and * */
static void send_heartbeat_to_chip(void)
{
	struct {
		struct rsmc_msg hdr;
		char data[RSMC_DATA_MAX];
	} m = { .hdr = { RSMC_MSG_DATA, RSMC_MSG_MAX, 0 } };
	char body[100];
	u8 cs = 0;
	int n, i;

	rsmc_info("enter");
	n = scnprintf(body, sizeof(body), "HRT,%u", jiffies_to_msecs(jiffies));
	for (i = 0; i < n; i++)
		cs ^= body[i];
	if (snprintf(m.data, sizeof(m.data), "$%s*%.2x\r\n", body, cs) < 1) {
		rsmc_info("sprintf fail");
		return;
	}
	rsmc_nl_dn_msg_notify_spi(&m);
}

static void rsmc_heartbeat_callback(struct timer_list *t)
{
	struct { struct rsmc_msg hdr; u8 pad[16]; } m = {};

	if (!g_nl_ctx.hb_running)
		return;

	if (time_after(jiffies, g_nl_ctx.native_hb + HB_LOST)) {




		m.hdr = (struct rsmc_msg){ RSMC_MSG_HB_LOST, sizeof(m), 0 };
		rsmc_info("native heartbeat lost disable device");
		rsmc_clear_dn_inter_msg_list();
		rsmc_clear_dn_spi_msg_list();
	} else if (time_after(jiffies, g_nl_ctx.soc_rx + HB_LOST)) {
		rsmc_info("x801 heartbeat lost report soc err");
		send_up_soc_err();
		return;
	} else {
		m.hdr = (struct rsmc_msg){ RSMC_MSG_HB, sizeof(m.hdr), 0 };
	}
	rsmc_nl_dn_msg_notify_inter_nonblock(&m);
}

void rsmc_start_heartbeat_x801(void)
{
	if (g_nl_ctx.hb_running)
		timer_delete_sync(&g_nl_ctx.hb_timer);
	else
		rsmc_heartbeat_process();
	g_nl_ctx.hb_running = true;
	g_nl_ctx.hb_timer.expires = jiffies + HB_PERIOD;
	add_timer(&g_nl_ctx.hb_timer);
	rsmc_info("");

	if (time_after(jiffies, g_nl_ctx.soc_tx + HB_TX_MIN_GAP))
		send_heartbeat_to_chip();
}

void rsmc_stop_heartbeat_x801(void)
{
	if (g_nl_ctx.hb_running) {
		timer_delete_sync(&g_nl_ctx.hb_timer);
		g_nl_ctx.hb_running = false;
	}
	rsmc_info("");
}

void rsmc_update_soc_rx_jiffies(void)
{
	rsmc_info("");
	g_nl_ctx.soc_rx = jiffies;
}

void rsmc_update_soc_tx_jiffies(void)
{
	rsmc_info("");
	g_nl_ctx.soc_tx = jiffies;
}

static int rsmc_msg_thread(struct semaphore *sem, struct rsmc_ring *r,
			   void (*handle)(struct rsmc_msg *))
{
	struct rsmc_msg *msg;

	rsmc_info("enter");
	while (!kthread_should_stop()) {
		if (down_interruptible(sem) || kthread_should_stop())
			continue;
		if (!g_nl_ctx.phy_pid)
			continue;
		while ((msg = ring_get(r))) {
			handle(msg);
			kvfree(msg);
		}
	}
	rsmc_info("exit");
	return 0;
}

static void rsmc_up_handle(struct rsmc_msg *msg)
{
	rsmc_nl_up_notify_event_x801(msg);
}

static int rsmc_up_msg_thread(void *data)
{
	return rsmc_msg_thread(&g_nl_ctx.up_sem, &g_nl_ctx.up, rsmc_up_handle);
}

static int rsmc_dn_msg_thread(void *data)
{
	return rsmc_msg_thread(&g_nl_ctx.dn_sem, &g_nl_ctx.dn_inter, rsmc_process_cmd_x801);
}

static struct task_struct *rsmc_run_fifo(int (*fn)(void *), const char *name)
{
	struct sched_param sp = { .sched_priority = 99 };
	struct task_struct *t = kthread_run(fn, NULL, "%s", name);

	if (IS_ERR(t)) {
		rsmc_info("failed to create thread");
		return NULL;
	}
	sched_setscheduler(t, SCHED_FIFO, &sp);
	return t;
}

static void rsmc_netlink_exit(void)
{
	genl_unregister_family(&rsmc_genl_family);
	pr_info("INFO(%s:%d) unregister genl family\n", kbasename(__FILE__), __LINE__);
	/* the threads sleep in down_interruptible(); wake them so they see the stop */
	if (g_nl_ctx.up_thread) {
		up(&g_nl_ctx.up_sem);
		kthread_stop(g_nl_ctx.up_thread);
		g_nl_ctx.up_thread = NULL;
	}
	if (g_nl_ctx.dn_thread) {
		up(&g_nl_ctx.dn_sem);
		kthread_stop(g_nl_ctx.dn_thread);
		g_nl_ctx.dn_thread = NULL;
	}
}

static int rsmc_netlink_init(void)
{
	if (genl_register_family(&rsmc_genl_family)) {
		rsmc_info("generic register error");
		return -EINVAL;
	}
	sema_init(&g_nl_ctx.up_sem, 0);
	sema_init(&g_nl_ctx.dn_sem, 0);
	g_nl_ctx.up_thread = rsmc_run_fifo(rsmc_up_msg_thread, "rsmc_nl_up_thread");
	if (g_nl_ctx.up_thread)
		g_nl_ctx.dn_thread = rsmc_run_fifo(rsmc_dn_msg_thread, "rsmc_nl_dn_thread");
	if (!g_nl_ctx.dn_thread) {
		rsmc_netlink_exit();
		return -EINVAL;
	}
	g_nl_ctx.inited = 1;
	return 0;
}

static int rsmc_main_thread_x801(void *data)
{
	rsmc_info("enter");
	if (rsmc_netlink_init())
		goto fail;
	g_nl_ctx.device_fn = rsmc_device_reg_x801(rsmc_nl_up_msg_notify);
	if (!g_nl_ctx.device_fn) {
		pr_info("INFO(%s:%d) %s: fn null:%d\n", kbasename(__FILE__), __LINE__,
			"regist_model_x801", 0);
		goto fail;
	}
	ring_clear(&g_nl_ctx.up);
	rsmc_clear_dn_inter_msg_list();
	rsmc_clear_dn_spi_msg_list();
	g_nl_ctx.hb_running = false;
	rsmc_info("netlink_handle module inited");
	return 0;
fail:
	rsmc_info("init netlink_handle module failed");
	g_nl_ctx.inited = 0;
	return -EINVAL;
}

int rsmc_init_x801(void)
{
	struct task_struct *t;

	timer_setup(&g_nl_ctx.hb_timer, rsmc_heartbeat_callback, 0);
	t = kthread_run(rsmc_main_thread_x801, NULL, "rsmc_main_thread_x801");
	if (IS_ERR(t)) {
		rsmc_info("failed to create thread");
		return -EINVAL;
	}
	return 0;
}

void rsmc_exit_x801(void)
{
	rsmc_device_unreg_x801();
	g_nl_ctx.inited = 0;
	rsmc_stop_heartbeat_x801();
	rsmc_netlink_exit();
	ring_clear(&g_nl_ctx.up);
	rsmc_clear_dn_inter_msg_list();
	rsmc_clear_dn_spi_msg_list();
}
