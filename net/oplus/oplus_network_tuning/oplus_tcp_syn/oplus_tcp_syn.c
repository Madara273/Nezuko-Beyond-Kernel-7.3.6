// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <net/tcp.h>
#include "../oplus_kernel_common/oplus_kernel_common.h"
static int syn_enable, tcp_syn_enable_test=10;
static u32 foreground[10], counts[8];
static DEFINE_SPINLOCK(syn_lock);
static struct ctl_table table[]={ {.procname="tcp_syn_enable_test",.data=&tcp_syn_enable_test,.maxlen=sizeof(int),.mode=0644,.proc_handler=proc_dointvec} };
static struct ctl_table_header *header;
static bool foreground_sk(struct sock *sk)
{ int i; u32 uid=__kuid_val(READ_ONCE(sk->sk_uid)); for(i=0;i<10;i++) if(READ_ONCE(foreground[i])==uid) return true; return false; }
void tcp_syn_hook(struct sk_buff *skb)
{
 struct sock *sk=skb_to_full_sk(skb); struct tcphdr *th=tcp_hdr(skb);
 static const u32 rto[]={250,250,250,500,1000,1000};
 if(!syn_enable || !sk || sk->sk_state!=TCP_SYN_SENT || !th->syn || th->ack || !foreground_sk(sk)) return;
 inet_csk(sk)->icsk_rto=inet_csk(sk)->icsk_retransmits<6 ? rto[inet_csk(sk)->icsk_retransmits]:1000;
}
void tcp_syn_report(struct sk_buff *skb)
{
 struct sock *sk=skb_to_full_sk(skb); struct tcphdr *th=tcp_hdr(skb); unsigned int n;
 if(!syn_enable || !sk || sk->sk_state!=TCP_SYN_SENT || !th->syn || !th->ack || !foreground_sk(sk)) return;
 n=inet_csk(sk)->icsk_retransmits;
 if(n<8) { spin_lock_bh(&syn_lock); counts[n]++; spin_unlock_bh(&syn_lock); }
}
static int request_set_tcp_syn_enable(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{ if(q->request_data_case!=42 || !q->requesttcpsynenable) return 3; syn_enable=q->requesttcpsynenable->enable; return request_set_empty_rsp_data(q,o,n); }
static int request_set_tcp_syn_fg_uid(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{ size_t k; if(q->request_data_case!=43 || !q->requesttcpsynfguids) return 3; k=q->requesttcpsynfguids->n_uid; if(!k || k>10) return 3; spin_lock_bh(&syn_lock); memset(foreground,0,sizeof(foreground)); memcpy(foreground,q->requesttcpsynfguids->uid,k*sizeof(u32)); spin_unlock_bh(&syn_lock); return request_set_empty_rsp_data(q,o,n); }
static int request_set_tcp_syn_report_stat(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{ u32 c[8]; int ret; Netlink__Proto__ResponseMessage r=NETLINK__PROTO__RESPONSE_MESSAGE__INIT; Netlink__Proto__ResponseTcpSynInfo s=NETLINK__PROTO__RESPONSE_TCP_SYN_INFO__INIT; spin_lock_bh(&syn_lock); memcpy(c,counts,sizeof(c)); memset(counts,0,sizeof(counts)); spin_unlock_bh(&syn_lock); s.n_syncount=8;s.syncount=c;r.response_data_case=16;r.responsetcpsyninfo=&s;ret=tuning_response(q,&r,o,n);return ret; }
int oplus_tuning_tcpsyn_init(void)
{ int r=register_netlink_request(411,request_set_tcp_syn_enable,data_free); if(r)return r; r=register_netlink_request(415,request_set_tcp_syn_fg_uid,data_free);if(r)goto a;r=register_netlink_request(419,request_set_tcp_syn_report_stat,data_free);if(r)goto b;header=register_net_sysctl(&init_net,"net/oplus_bbr",table);if(header)return 0;unregister_netlink_request(419);b:unregister_netlink_request(415);a:unregister_netlink_request(411);return r?r:-ENOMEM; }
void oplus_tuning_tcpsyn_fini(void)
{ unregister_netlink_request(411);unregister_netlink_request(415);unregister_netlink_request(419);if(header)unregister_net_sysctl_table(header); }
