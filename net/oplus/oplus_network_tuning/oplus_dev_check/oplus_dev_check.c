// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/hrtimer.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <net/dst.h>
#include <net/net_namespace.h>
#include "../oplus_kernel_common/oplus_kernel_common.h"
static int support_dual_sta,oplus_dev_hold=1;
static unsigned long wlan1_event;
static DEFINE_SPINLOCK(dev_lock);
static struct net_device *held;
static struct hrtimer timer;
static struct ctl_table_header *header;
static enum hrtimer_restart timer_callback(struct hrtimer *t)
{struct net_device *d;spin_lock(&dev_lock);d=held;held=NULL;spin_unlock(&dev_lock);if(d)dev_put(d);return HRTIMER_NORESTART;}
static int oplus_netdev_event_handle(struct notifier_block *nb,unsigned long e,void *ptr)
{
 struct net_device *d=netdev_notifier_info_to_dev(ptr);unsigned long flags;
 if(!support_dual_sta||strncmp(d->name,"wlan1",5))return NOTIFY_DONE;
 spin_lock_irqsave(&dev_lock,flags);wlan1_event=e;
 if(e==NETDEV_DOWN&&oplus_dev_hold&&!held){dev_hold(d);held=d;hrtimer_start(&timer,ns_to_ktime(NSEC_PER_SEC),HRTIMER_MODE_REL);}
 spin_unlock_irqrestore(&dev_lock,flags);return NOTIFY_DONE;
}
static struct notifier_block notifier={.notifier_call=oplus_netdev_event_handle};
static unsigned int oplus_network_skb_dev_check(void *p,struct sk_buff *skb,const struct nf_hook_state *s)
{
 struct dst_entry *dst;struct net_device *d;unsigned long e;
 if(!support_dual_sta)return NF_ACCEPT;dst=skb_dst(skb);if(!dst||!(d=dst->dev))return NF_DROP;
 e=READ_ONCE(wlan1_event);if((e==2||e==6||e==19)&&(!strncmp(d->name,"blackhole",9)||!strncmp(d->name,"wlan1",5)))return NF_DROP;
 return NF_ACCEPT;
}
static struct nf_hook_ops hooks[]={ {.hook=oplus_network_skb_dev_check,.pf=NFPROTO_IPV4,.hooknum=NF_INET_POST_ROUTING,.priority=-301},{.hook=oplus_network_skb_dev_check,.pf=NFPROTO_IPV6,.hooknum=NF_INET_POST_ROUTING,.priority=-301} };
static int request_set_dev_hold_enable(u32 e,Netlink__Proto__RequestMessage *q,char **o,u32 *n)
{if(q->request_data_case!=47||!q->requestdevholdenable)return 3;support_dual_sta=q->requestdevholdenable->enable;return request_set_empty_rsp_data(q,o,n);}
static struct ctl_table table[]={ {.procname="oplus_dev_hold",.data=&oplus_dev_hold,.maxlen=sizeof(int),.mode=0644,.proc_handler=proc_dointvec} };
int oplus_dev_check_init(void)
{int r;hrtimer_init(&timer,CLOCK_BOOTTIME,HRTIMER_MODE_REL);timer.function=timer_callback;r=nf_register_net_hooks(&init_net,hooks,ARRAY_SIZE(hooks));if(r)return r;r=register_netdevice_notifier(&notifier);if(r)goto nf;r=register_netlink_request(414,request_set_dev_hold_enable,data_free);if(r)goto nb;header=register_net_sysctl(&init_net,"net/oplus_dev",table);if(header)return 0;unregister_netlink_request(414);r=-ENOMEM;nb:unregister_netdevice_notifier(&notifier);nf:nf_unregister_net_hooks(&init_net,hooks,ARRAY_SIZE(hooks));return r;}
void oplus_dev_check_fini(void)
{struct net_device *d;unregister_netlink_request(414);unregister_netdevice_notifier(&notifier);nf_unregister_net_hooks(&init_net,hooks,ARRAY_SIZE(hooks));hrtimer_cancel(&timer);d=held;held=NULL;if(d)dev_put(d);if(header)unregister_net_sysctl_table(header);}
