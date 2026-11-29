// SPDX-License-Identifier: GPL-2.0

#include <linux/module.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/tcp.h>
#include "oplus_kernel_common/oplus_kernel_common.h"
#include "oplus_tcp_syn/oplus_tcp_syn.h"
#include "oplus_tcp_congest_control/oplus_tcp_congest_control.h"
#include "oplus_dev_check/oplus_dev_check.h"
void data_free(void *p) { kfree(p); }
int tuning_response(Netlink__Proto__RequestMessage *q, Netlink__Proto__ResponseMessage *r, char **out, u32 *len)
{
 Netlink__Proto__MessageHeader h = NETLINK__PROTO__MESSAGE_HEADER__INIT;
 size_t n;
 if (!q || !q->header || !out || !len) return 3;
 h.requestid=q->header->requestid; h.eventid=q->header->eventid; h.retcode=0; r->header=&h;
 n=netlink__proto__response_message__get_packed_size(r);
 *out=kmalloc(n,GFP_ATOMIC); if (!*out) return 4;
 *len=netlink__proto__response_message__pack(r,(u8 *)*out); return 0;
}
int request_set_empty_rsp_data(Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{ Netlink__Proto__ResponseMessage r=NETLINK__PROTO__RESPONSE_MESSAGE__INIT; return tuning_response(q,&r,o,n); }
extern void oplus_cubic_packet(struct sk_buff *,bool);
static unsigned int tuning_hook(void *priv,struct sk_buff *skb,const struct nf_hook_state *s)
{
 u8 proto;
 if (skb->protocol==htons(ETH_P_IP)) proto=ip_hdr(skb)->protocol;
 else if (skb->protocol==htons(ETH_P_IPV6)) proto=ipv6_hdr(skb)->nexthdr;
 else return NF_ACCEPT;
 if (proto!=IPPROTO_TCP || !pskb_may_pull(skb,skb_transport_offset(skb)+sizeof(struct tcphdr))) return NF_ACCEPT;
 oplus_cubic_packet(skb,s->hook!=NF_INET_POST_ROUTING);
 if(s->hook==NF_INET_POST_ROUTING) { tcp_syn_hook(skb); tcp_congest_control_post_routing_hook(skb); }
 else tcp_syn_report(skb);
 return NF_ACCEPT;
}
static struct nf_hook_ops hooks[]={
 {.hook=tuning_hook,.pf=NFPROTO_IPV4,.hooknum=NF_INET_POST_ROUTING,.priority=1},
 {.hook=tuning_hook,.pf=NFPROTO_IPV6,.hooknum=NF_INET_POST_ROUTING,.priority=1},
 {.hook=tuning_hook,.pf=NFPROTO_IPV4,.hooknum=NF_INET_LOCAL_IN,.priority=1},
 {.hook=tuning_hook,.pf=NFPROTO_IPV6,.hooknum=NF_INET_LOCAL_IN,.priority=1},
};
static int __init tuning_init(void)
{
 int r=oplus_tuning_tcpsyn_init(); if(r) return r;
 r=oplus_tcp_congest_control_init(); if(r) goto syn;
 r=oplus_dev_check_init(); if(r) goto cc;
 r=nf_register_net_hooks(&init_net,hooks,ARRAY_SIZE(hooks)); if(!r) return 0;
 oplus_dev_check_fini();
cc: oplus_tcp_congest_control_fini();
syn: oplus_tuning_tcpsyn_fini(); return r;
}
static void __exit tuning_exit(void)
{ nf_unregister_net_hooks(&init_net,hooks,ARRAY_SIZE(hooks)); oplus_dev_check_fini(); oplus_tcp_congest_control_fini(); oplus_tuning_tcpsyn_fini(); }
module_init(tuning_init); module_exit(tuning_exit);
MODULE_LICENSE("GPL v2"); MODULE_DESCRIPTION("Oplus network tuning");
