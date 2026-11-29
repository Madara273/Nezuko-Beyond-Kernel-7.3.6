// SPDX-License-Identifier: GPL-2.0

#include <linux/build_bug.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter/x_tables.h>
#include <linux/netfilter_ipv4.h>
#include <linux/skbuff.h>
#include <net/net_namespace.h>

#include "../include/dpi_api.h"
#include "dpi_packet_extensions.h"

struct dpi_match_info {
	u64 dpiid;
	u64 level;
};

static_assert(sizeof(struct dpi_match_info) == 16);
/* This OEM packet flag occupies a KABI reservation, not skb->mark. */
static_assert(offsetof(struct sk_buff, __kabi_reserved2) == 200);

static bool dpi_mt(const struct sk_buff *skb, struct xt_action_param *par)
{
	const struct dpi_match_info *info;
	u64 dpiid, mask;
	unsigned int hook, dir;

	if (!par || !par->state)
		return false;
	hook = xt_hooknum(par);
	if (hook >= 5 || !(0x1bU & BIT(hook)))
		return false;
	dir = (0x18U >> hook) & 1;
	dpiid = get_skb_dpi_id((struct sk_buff *)skb, dir, dir ^ 1);
	if (!dpiid)
		return false;
	info = par->matchinfo;
	if (!info)
		return false;

	switch (info->level) {
	case DPI_TYPE_UID:
		mask = DPI_ID_UID_MASK;
		break;
	case DPI_TYPE_APP:
		mask = DPI_ID_APP_MASK;
		break;
	case DPI_TYPE_FUNC:
		mask = DPI_ID_FUNC_MASK;
		break;
	case DPI_TYPE_STREAM:
		mask = DPI_IP_STREAM_MASK;
		break;
	default:
		mask = 0;
		break;
	}
	return !((info->dpiid ^ dpiid) & mask);
}

static struct xt_match dpi_mt_reg __read_mostly = {
	.name = "dpi",
	.family = NFPROTO_UNSPEC,
	.match = dpi_mt,
	.matchsize = sizeof(struct dpi_match_info),
	.me = THIS_MODULE,
};

static unsigned int wifi_accelerate_hook(void *priv, struct sk_buff *skb,
					const struct nf_hook_state *state)
{
	u32 id = (u32)get_skb_dpi_id(skb, 1, 0);
	u32 delta = id - 0x160101U;

	if (!(delta & 0xffffU) && (delta >> 16) < 6)
		skb->__kabi_reserved2 |= 3;
	return NF_ACCEPT;
}

static struct nf_hook_ops wifi_accelerate_netfilter_ops[] = {
	{
		.hook = wifi_accelerate_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_LOCAL_OUT,
		.priority = 1,
	},
	{
		.hook = wifi_accelerate_hook,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_POST_ROUTING,
		.priority = 1,
	},
};

int dpi_packet_extensions_init(void)
{
	int ret;

	ret = xt_register_match(&dpi_mt_reg);
	if (ret)
		return ret;
	ret = nf_register_net_hooks(&init_net, wifi_accelerate_netfilter_ops,
				    ARRAY_SIZE(wifi_accelerate_netfilter_ops));
	if (ret)
		xt_unregister_match(&dpi_mt_reg);
	return ret;
}

void dpi_packet_extensions_fini(void)
{
	nf_unregister_net_hooks(&init_net, wifi_accelerate_netfilter_ops,
				ARRAY_SIZE(wifi_accelerate_netfilter_ops));
	xt_unregister_match(&dpi_mt_reg);
}
