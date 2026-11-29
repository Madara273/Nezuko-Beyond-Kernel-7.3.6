#include "../system_state_monitor/system_state_monitor.h"
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/socket.h>
#include <linux/un.h>
#include <net/inet_sock.h>
#include "../linkpower_netlink/linkpower_netlink.h"

/* Netlink */
extern int netlink_send_to_user(int msg_type, char *data, int data_len);

/* Kprobe */
#define TCP_CONNECT_NAME "tcp_connect"
#define SYSTEM_UID 1000

static u32 s_dsc_block_dns_uid, s_stream_firewall_type;
void sk_pid_hook_dsc_block_dns(int uid, int type)
{
	WRITE_ONCE(s_stream_firewall_type, type);
	smp_store_release(&s_dsc_block_dns_uid, uid);
}
struct dns_connect_data { bool block; u32 uid, pid; };
static int handler_unix_stream_connect_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct dns_connect_data *data = (void *)ri->data;
	struct sockaddr_un *address = (void *)regs->regs[1];
	u32 uid = from_kuid(&init_user_ns, current_uid());
	data->block = false;
	if (regs->regs[2] != sizeof(*address) || !address || address->sun_family != AF_UNIX ||
		!strnstr(address->sun_path, "dnsproxyd", sizeof(address->sun_path)))
		return 0;
	if (smp_load_acquire(&s_dsc_block_dns_uid) == uid && uid &&
		is_allow_firewall(READ_ONCE(s_stream_firewall_type))) {
		data->block = true;
		data->uid = uid;
		data->pid = current->tgid;
	}
	return 0;
}
static int handler_unix_stream_connect_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct dns_connect_data *data = (void *)ri->data;
	if (data->block && !regs_return_value(regs))
		regs_set_return_value(regs, -ENOMEM);
	return 0;
}
static struct kretprobe kpret_unix_stream_connect = {
	.kp.symbol_name = "unix_stream_connect",
	.entry_handler = handler_unix_stream_connect_entry,
	.handler = handler_unix_stream_connect_ret,
	.data_size = sizeof(struct dns_connect_data),
	.maxactive = 64,
};
static int handler_udp_connect(struct kprobe *kp, struct pt_regs *regs)
{
	struct sock *sk = (void *)regs->regs[0];
	if (sk)
		WRITE_ONCE(sk->android_oem_data1, current->tgid);
	return 0;
}
static struct kprobe kp_udp_connect[] = {
	{ .symbol_name = "__ip4_datagram_connect", .pre_handler = handler_udp_connect },
	{ .symbol_name = "__ip6_datagram_connect", .pre_handler = handler_udp_connect },
};
static int handler_tcp_connect(struct kprobe *kp, struct pt_regs *regs);

static struct kprobe kp_tcp_connect = {
	.symbol_name = TCP_CONNECT_NAME,
	.pre_handler = handler_tcp_connect,
};

/* Statistics */
#define SK_PID_ARRAY_LEN 50
struct sk_pid_st
{
	uint16_t sport;
	uint16_t pid;
};
static struct sk_pid_st sk_pid_array[SK_PID_ARRAY_LEN];

/**
 * @brief      The handler of kprobe hook.
 *
 * @param      kp    The kprobe
 * @param      regs  The regs
 *
 * @return     0
 */
static int handler_tcp_connect(struct kprobe *kp, struct pt_regs *regs)
{
	int i = 0;
	bool array_overflow = true;
	int uid = 0, sk_pid = 0;
	int inet_sport = 0;
	struct sock *sk = NULL;
	struct inet_sock *inet = NULL;

	sk = (struct sock *)regs->regs[0];
	if (sk)
		WRITE_ONCE(sk->android_oem_data1, current->tgid);
	uid = current_uid().val;
	if (uid != SYSTEM_UID) {
		return 0;
	}

	sk_pid = current->tgid;
	sk = (struct sock *) regs->regs[0];
	inet = inet_sk(sk);
	inet_sport = ntohs(inet->inet_sport);

	if ((inet_sport == 0) || (sk_pid == 0)) {
		return 0;
	}
	for (i = 0; i < SK_PID_ARRAY_LEN; i++) {
		if ((sk_pid_array[i].sport == 0) && (sk_pid_array[i].pid == 0)) {
			sk_pid_array[i].sport = (uint16_t) inet_sport;
			sk_pid_array[i].pid = (uint16_t) sk_pid;
			array_overflow = false;
			break;
		}
	}
	if (array_overflow) {
		printk("[sk_pid_hook] sk_pid=%d, sport=%d, array overflow!", sk_pid, inet_sport);
	} else {
		printk("[sk_pid_hook] sk_pid=%d, sport=%d", sk_pid, inet_sport);
	}

	return 0;
}

/**
 * @brief      The handler of request sport and pid info from user space.
 *
 * @return     0 if successful, negative otherwise.
 */
static int request_sk_port_and_pid(void)
{
	int ret = 0;
	char msg_buf[sizeof(struct sk_pid_st) * SK_PID_ARRAY_LEN] = { 0 };

	memcpy(msg_buf, sk_pid_array, sizeof(struct sk_pid_st) * SK_PID_ARRAY_LEN);
	memset(sk_pid_array, 0x0, sizeof(struct sk_pid_st) * SK_PID_ARRAY_LEN);

	ret = netlink_send_to_user(NETLINK_RESPONSE_SK_PORT_AND_PID, (char *)msg_buf, sizeof(msg_buf));
	if (ret < 0) {
		printk("[sk_pid_hook] request_sk_port_and_pid failed, netlink_send_to_user ret=%d.\n", ret);
	}

	printk("[sk_pid_hook] request and reset sk port and pid!");
	return ret;
}

/**
 * @brief      The handler of sk pid hook netlink message from user space.
 *
 * @param      skb   The socket buffer
 * @param      info  The information
 *
 * @return     0 if successful, negative otherwise.
 */
int sk_pid_hook_netlink_nlmsg_handle(struct sk_buff *skb, struct genl_info *info)
{
	int ret = 0;

	struct nlmsghdr *nlhdr;
	struct genlmsghdr *genlhdr;
	struct nlattr *nla;

	nlhdr = nlmsg_hdr(skb);
	genlhdr = nlmsg_data(nlhdr);
	nla = genlmsg_data(genlhdr);

	switch (nla->nla_type) {
	case NETLINK_REQUEST_SK_PORT_AND_PID:
		ret = request_sk_port_and_pid();
		break;
	default:
		printk("[sk_pid_hook] sk_pid_hook_netlink_nlmsg_handle failed, unknown nla type=%d.\n", nla->nla_type);
		ret = -EINVAL;
		break;
	}

	return ret;
}

/**
 * @brief      Initialize sk pid hook.
 *
 * @return     0 if successful, negative otherwise.
 */
int sk_pid_hook_init(void)
{
	int ret = 0;

	ret = register_kprobe(&kp_tcp_connect);
	if (ret < 0) {
		printk("[sk_pid_hook] register tcp connect kprobe failed with %d", ret);
		return ret;
	}

	ret = register_kprobe(&kp_udp_connect[0]);
	if (ret)
		goto fail_tcp;
	ret = register_kprobe(&kp_udp_connect[1]);
	if (ret)
		goto fail_udp4;
	ret = register_kretprobe(&kpret_unix_stream_connect);
	if (ret)
		goto fail_udp6;
	memset(sk_pid_array, 0x0, sizeof(struct sk_pid_st) * SK_PID_ARRAY_LEN);
	printk("[sk_pid_hook] module init successfully!");
	return 0;
 fail_udp6:
	unregister_kprobe(&kp_udp_connect[1]);
 fail_udp4:
	unregister_kprobe(&kp_udp_connect[0]);
 fail_tcp:
	unregister_kprobe(&kp_tcp_connect);
	return ret;
}

/**
 * @brief      Uninstall sk pid hook.
 */
void sk_pid_hook_fini(void)
{
	unregister_kretprobe(&kpret_unix_stream_connect);
	unregister_kprobe(&kp_udp_connect[0]);
	unregister_kprobe(&kp_udp_connect[1]);
	unregister_kprobe(&kp_tcp_connect);
}
