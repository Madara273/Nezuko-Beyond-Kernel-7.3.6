// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <net/tcp.h>
#include "sk_lookup.h"
struct sock *my_lookup_sk(sk_info_struct *info)
{
	struct sock *sk;
	if (!info)
		return NULL;
	if (info->is_ipv6)
		sk = __inet6_lookup_established(&init_net, &tcp_hashinfo,
			(const struct in6_addr *)info->v6_daddr32, info->dport,
			(const struct in6_addr *)info->v6_saddr32, ntohs(info->sport), 0, 0);
	else
		sk = __inet_lookup_established(&init_net, &tcp_hashinfo,
			info->v6_daddr32[0], info->dport, info->v6_saddr32[0], ntohs(info->sport), 0, 0);
	if (sk && (!sk_fullsock(sk) || !sk->sk_socket)) {
		sock_gen_put(sk);
		sk = NULL;
	}
	return sk;
}
EXPORT_SYMBOL(my_lookup_sk);
