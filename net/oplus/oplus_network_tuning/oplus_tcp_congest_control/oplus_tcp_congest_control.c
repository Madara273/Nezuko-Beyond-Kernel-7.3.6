// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/hashtable.h>
#include <net/tcp.h>
#include "../oplus_kernel_common/oplus_kernel_common.h"
#include "oplus_bbr.h"
struct tcp_congestion_ops *oplus_get_bbr_cong_ops(void);
struct tcp_congestion_ops *oplus_get_cubic_cong_ops(void);
int oplus_cubic_register(void); void oplus_cubic_unregister(void);
extern u64 get_skb_dpi_id(struct sk_buff *,int,int);
static int bbr_enable,cubic_enable,all_app;
static DEFINE_SPINLOCK(lock);
struct policy { struct list_head list; u32 uid, nstream; u64 streams[3]; u32 p2p; Netlink__Proto__ResponseTcpBbrItem stat; };
static LIST_HEAD(bbr_uids);static LIST_HEAD(cubic_uids);
static struct ctl_table_header *header;
#define CTL(n,v) {.procname=n,.data=&v,.maxlen=sizeof(int),.mode=0644,.proc_handler=proc_dointvec}
static struct ctl_table table[]={CTL("s_bbr_enable_all_app",all_app),CTL("s_tcp_congest_bbr_enable",bbr_enable),CTL("s_tcp_congest_cubic_enable",cubic_enable)};
static void clear_list(struct list_head *h) { struct policy *p,*n; list_for_each_entry_safe(p,n,h,list) { list_del(&p->list);kfree(p); } }
int is_p2p_uid(u32 uid)
{struct policy *p;int ret=0;spin_lock_bh(&lock);list_for_each_entry(p,&bbr_uids,list)if(p->uid==uid&&p->p2p==1){ret=1;break;}spin_unlock_bh(&lock);return ret;}
void try_set_oplus_congest(struct sock *sk,int mode)
{
 struct inet_connection_sock *icsk=inet_csk(sk);struct tcp_congestion_ops *ops=mode==1?oplus_get_bbr_cong_ops():oplus_get_cubic_cong_ops();
 if(icsk->icsk_ca_ops==ops || !try_module_get(ops->owner)) return;
 if(icsk->icsk_ca_ops){if(icsk->icsk_ca_ops->release)icsk->icsk_ca_ops->release(sk);module_put(icsk->icsk_ca_ops->owner);}
 icsk->icsk_ca_ops=ops;memset(icsk->icsk_ca_priv,0,sizeof(icsk->icsk_ca_priv));
 if(sk->sk_state!=TCP_CLOSE && sk->sk_state!=TCP_LISTEN){tcp_sk(sk)->prior_ssthresh=0;if(ops->init)ops->init(sk);icsk->icsk_ca_setsockopt=1;}
}
void tcp_congest_control_post_routing_hook(struct sk_buff *skb)
{
 struct sock *sk=skb_to_full_sk(skb);struct policy *p;u32 uid;int mode=0;u64 dpi=0;
 if(!sk || (sk->sk_state!=TCP_SYN_SENT&&sk->sk_state!=TCP_ESTABLISHED))return;
 uid=__kuid_val(READ_ONCE(sk->sk_uid));if(!uid)return;
 if(cubic_enable)dpi=get_skb_dpi_id(skb,1,0);
 spin_lock_bh(&lock);
 if(bbr_enable){if(all_app)mode=1;list_for_each_entry(p,&bbr_uids,list)if(p->uid==uid){mode=1;break;}}
 if(!mode&&cubic_enable)list_for_each_entry(p,&cubic_uids,list){int i;if(p->uid!=uid)continue;if(!p->nstream)mode=2;for(i=0;i<p->nstream;i++)if((u32)dpi==p->streams[i])mode=2;if(mode)break;}
 spin_unlock_bh(&lock);if(mode)try_set_oplus_congest(sk,mode);
 if(sk->sk_state==TCP_ESTABLISHED && tcp_sk(sk)->segs_out && tcp_sk(sk)->segs_out%2000==0 && skb->dev){
 struct tcp_sock *tp=tcp_sk(sk);bool wifi=!strncmp(skb->dev->name,"wlan",4);u64 rate=0;u32 loss=(u32)(tp->lost*1000000)/tp->segs_out;
 if(!wifi&&strncmp(skb->dev->name,"ccmni",5)&&strncmp(skb->dev->name,"rmnet",5))return;
 if(tp->rate_delivered&&tp->rate_interval_us)rate=div_u64((u64)tp->rate_delivered*tp->mss_cache*1000000,tp->rate_interval_us)/1000;
 spin_lock_bh(&lock);list_for_each_entry(p,&bbr_uids,list)if(p->uid==uid){Netlink__Proto__ResponseTcpBbrItem *s=&p->stat;u32 count=wifi?s->wificount:s->datacount;u32 b=inet_csk(sk)->icsk_ca_ops==oplus_get_bbr_cong_ops();if(wifi){s->wificount=count+1;s->wifiusebbr=b;s->wifisrtt=(s->wifisrtt*count+tp->srtt_us/8000)/(count+1);s->wifilostrate=(s->wifilostrate*count+loss)/(count+1);s->wifirate=div_u64(s->wifirate*count+rate,count+1);}else{s->datacount=count+1;s->datausebbr=b;s->datasrtt=(s->datasrtt*count+tp->srtt_us/8000)/(count+1);s->datalostrate=(s->datalostrate*count+loss)/(count+1);s->datarate=div_u64(s->datarate*count+rate,count+1);}break;}spin_unlock_bh(&lock);
 }
}
static int request_set_tcp_bbr_enable(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{if(q->request_data_case!=44||!q->requesttcpbbrcontrolenable)return 3;bbr_enable=q->requesttcpbbrcontrolenable->enable;return request_set_empty_rsp_data(q,o,n);}
static int request_set_tcp_cubic_enable(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{if(q->request_data_case!=45||!q->requesttcpcubiccontrolenable)return 3;cubic_enable=q->requesttcpcubiccontrolenable->enable;return request_set_empty_rsp_data(q,o,n);}
static int request_set_tcp_bbr_uid(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{
 Netlink__Proto__RequestTcpBbrControlUidList *u;u32 *uids;size_t count,i;struct policy *p,*next;LIST_HEAD(new);
 if(q->request_data_case!=46||!q->requesttcpbbrcontroluidlist)return 3;u=q->requesttcpbbrcontroluidlist;count=u->is_p2p==1?u->n_p2p_uid:u->n_internet_uid;uids=u->is_p2p==1?u->p2p_uid:u->internet_uid;
 for(i=0;i<count;i++){p=kzalloc(sizeof(*p),GFP_ATOMIC);if(!p){clear_list(&new);return 4;}p->uid=uids[i];p->p2p=u->is_p2p;netlink__proto__response_tcp_bbr_item__init((ProtobufCMessage *)&p->stat);p->stat.uid=p->uid;list_add(&p->list,&new);}
 spin_lock_bh(&lock);list_for_each_entry_safe(p,next,&bbr_uids,list)if(p->p2p==u->is_p2p){list_del(&p->list);kfree(p);}list_splice_tail(&new,&bbr_uids);spin_unlock_bh(&lock);return request_set_empty_rsp_data(q,o,n);
}
static int request_set_uid_and_stream(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{
 Netlink__Proto__RequestTcpCubicUidAndStreamList *u;struct policy *p;size_t i,j,k=0,total=0;LIST_HEAD(new);
 if(q->request_data_case!=48||!q->requesttcpcubicuidandstreamlist)return 3;u=q->requesttcpcubicuidandstreamlist;if(u->n_uid!=u->n_streamcount)return 2;for(i=0;i<u->n_streamcount;i++)total+=u->streamcount[i];if(total!=u->n_streamid)return 2;
 for(i=0;i<u->n_uid;i++){p=kzalloc(sizeof(*p),GFP_ATOMIC);if(!p){clear_list(&new);return 4;}p->uid=u->uid[i];p->nstream=min(u->streamcount[i],3U);for(j=0;j<p->nstream;j++)p->streams[j]=u->streamid[k++];list_add(&p->list,&new);}
 spin_lock_bh(&lock);clear_list(&cubic_uids);list_splice_tail(&new,&cubic_uids);spin_unlock_bh(&lock);return request_set_empty_rsp_data(q,o,n);
}
static int request_get_tcp_congest_bbr_report_info(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{
 Netlink__Proto__ResponseMessage r=NETLINK__PROTO__RESPONSE_MESSAGE__INIT;Netlink__Proto__ResponseTcpBbrData d=NETLINK__PROTO__RESPONSE_TCP_BBR_DATA__INIT;Netlink__Proto__ResponseTcpBbrItem **ptrs,*items;struct policy *p;size_t count=0,i=0;int ret;
 spin_lock_bh(&lock);list_for_each_entry(p,&bbr_uids,list)if(p->stat.wificount||p->stat.datacount)count++;items=kcalloc(count,sizeof(*items),GFP_ATOMIC);ptrs=kcalloc(count,sizeof(*ptrs),GFP_ATOMIC);if(count&&(!items||!ptrs)){spin_unlock_bh(&lock);kfree(items);kfree(ptrs);return 4;}list_for_each_entry(p,&bbr_uids,list){if(!p->stat.wificount&&!p->stat.datacount)continue;items[i]=p->stat;ptrs[i]=&items[i];i++;netlink__proto__response_tcp_bbr_item__init((ProtobufCMessage *)&p->stat);p->stat.uid=p->uid;}spin_unlock_bh(&lock);d.n_responsetcpbbritem=count;d.responsetcpbbritem=ptrs;r.response_data_case=15;r.responsetcpbbrdata=&d;ret=tuning_response(q,&r,o,n);kfree(items);kfree(ptrs);return ret;
}
static const struct {u32 id;event_recv_requset cb;} requests[]={ {412,request_set_tcp_bbr_enable},{413,request_set_tcp_cubic_enable},{416,request_set_tcp_bbr_uid},{417,request_set_tcp_bbr_uid},{418,request_set_uid_and_stream},{420,request_get_tcp_congest_bbr_report_info} };
int oplus_tcp_congest_control_init(void)
{int i,r=oplus_bbr_register();if(r)return r;r=oplus_cubic_register();if(r)goto bbr;for(i=0;i<ARRAY_SIZE(requests);i++){r=register_netlink_request(requests[i].id,requests[i].cb,data_free);if(r)goto fail;}header=register_net_sysctl(&init_net,"net/oplus_bbr",table);if(header)return 0;r=-ENOMEM;fail:while(i--)unregister_netlink_request(requests[i].id);oplus_cubic_unregister();bbr:oplus_bbr_unregister();return r;}
void oplus_tcp_congest_control_fini(void)
{int i;for(i=0;i<ARRAY_SIZE(requests);i++)unregister_netlink_request(requests[i].id);if(header)unregister_net_sysctl_table(header);spin_lock_bh(&lock);clear_list(&bbr_uids);clear_list(&cubic_uids);spin_unlock_bh(&lock);oplus_cubic_unregister();oplus_bbr_unregister();}
