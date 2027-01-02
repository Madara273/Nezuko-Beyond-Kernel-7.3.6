// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/etherdevice.h>
#include <linux/netdevice.h>
#include <linux/inetdevice.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netfilter_netdev.h>
#include <linux/sysctl.h>
#include <net/rtnetlink.h>
#include <net/net_namespace.h>
#include <net/neighbour.h>
#include <net/addrconf.h>
#include <net/ip6_route.h>

static int numvnets = 3;
module_param(numvnets, int, 0444);
MODULE_PARM_DESC(numvnets, "Number of ovnet devices");
static int s_debug, s_enable = 1;
static struct ctl_table_header *sysctl_header;
static const struct net_device_ops ovnet_netdev_ops;
static struct rtnl_link_ops ovnet_link_ops;
struct ovnet_priv {
 u32 lower_index;
 __be32 peer4;
 struct in6_addr peer6;
 struct net_device __rcu *lower;
 struct nf_hook_ops ingress;
};
static struct { int ovnet, lower; } if_map[16];
static DEFINE_SPINLOCK(if_lock);
static void del_if_map_by_ovnet(int index)
{
 unsigned int i;
 spin_lock_bh(&if_lock);
 for (i = 0; i < ARRAY_SIZE(if_map); i++)
  if (if_map[i].ovnet == index)
   memset(&if_map[i], 0, sizeof(if_map[i]));
 spin_unlock_bh(&if_lock);
}
static void update_ovnet_org_if(int lower, int index)
{
 int empty = -1;
 unsigned int i;
 spin_lock_bh(&if_lock);
 for (i = 0; i < ARRAY_SIZE(if_map); i++) {
  if (!if_map[i].ovnet && empty < 0)
   empty = i;
  if (if_map[i].ovnet == index || if_map[i].lower == lower) {
   if_map[i].ovnet = index;
   if_map[i].lower = lower;
   goto out;
  }
 }
 if (empty >= 0) {
  if_map[empty].ovnet = index;
  if_map[empty].lower = lower;
 }
out:
 spin_unlock_bh(&if_lock);
}
static int check_is_local_skb(struct sk_buff *skb, struct net_device *dev)
{
 struct ovnet_priv *p = netdev_priv(dev);
 if (skb->protocol == htons(ETH_P_ARP) || skb->protocol == htons(ETH_P_RARP))
  return 2;
 if (skb->protocol == htons(ETH_P_IP)) {
  const struct iphdr *ip;
  if (!pskb_may_pull(skb, sizeof(*ip)))
   return 1;
  ip = ip_hdr(skb);
  if ((((__force u32)p->peer4 ^ (__force u32)ip->saddr) & 0xffffff) == 0)
   return 1;
  if (!ip->saddr || ip->daddr == htonl(INADDR_BROADCAST))
   return 2;
  return 0;
 }
 if (skb->protocol == htons(ETH_P_IPV6)) {
  const struct ipv6hdr *ip;
  struct inet6_dev *idev;
  struct inet6_ifaddr *ifa;
  bool found = false;
  if (!pskb_may_pull(skb, sizeof(*ip)))
   return 1;
  ip = ipv6_hdr(skb);
  if (ipv6_addr_is_multicast(&ip->daddr))
   return 2;
  idev = in6_dev_get(dev);
  if (idev) {
   read_lock_bh(&idev->lock);
   list_for_each_entry(ifa, &idev->addr_list, if_list)
    if (ipv6_addr_equal(&ifa->addr, &ip->daddr)) {
     found = true;
     break;
    }
   read_unlock_bh(&idev->lock);
   in6_dev_put(idev);
  }
  return found ? 0 : 1;
 }
 return 1;
}
static unsigned int ovnet_dev_ingress_hook(void *priv, struct sk_buff *skb,
                                           const struct nf_hook_state *state)
{
 struct net_device *dev;
 struct sk_buff *copy;
 unsigned int i, result;
 int index = 0, kind;
 if (!READ_ONCE(s_enable) || !skb->skb_iif || !skb->dev)
  return NF_ACCEPT;
 spin_lock_bh(&if_lock);
 for (i = 0; i < ARRAY_SIZE(if_map); i++)
  if (if_map[i].lower == skb->skb_iif) {
   index = if_map[i].ovnet;
   break;
  }
 spin_unlock_bh(&if_lock);
 if (!index)
  return NF_ACCEPT;
 rcu_read_lock();
 dev = dev_get_by_index_rcu(dev_net(skb->dev), index);
 if (!dev) {
  rcu_read_unlock();
  return NF_ACCEPT;
 }
 kind = check_is_local_skb(skb, dev);
 if (kind == 1) {
  rcu_read_unlock();
  return NF_ACCEPT;
 }
 copy = kind == 2 ? skb_copy(skb, GFP_ATOMIC) : skb;
 if (!copy) {
  rcu_read_unlock();
  return NF_ACCEPT;
 }
 copy->dev = dev;
 copy->skb_iif = dev->ifindex;
 dev->stats.rx_packets++;
 dev->stats.rx_bytes += copy->len;
 rcu_read_unlock();
 result = netif_receive_skb_core(copy);
 if (READ_ONCE(s_debug))
  pr_info("OVNET:receive result %u\n", result);
 return kind == 2 ? NF_ACCEPT : NF_STOLEN;
}
static int ovnet_register_dev(struct net_device *dev, int lower_index)
{
 struct ovnet_priv *p = netdev_priv(dev);
 struct net_device *lower;
 int ret;
 if (!lower_index)
  return -1;
 lower = dev_get_by_index(dev_net(dev), lower_index);
 if (!lower)
  return -1;
 if (lower == dev) {
  dev_put(lower);
  return -EINVAL;
 }
 p->ingress.hook = ovnet_dev_ingress_hook;
 p->ingress.dev = lower;
 p->ingress.pf = NFPROTO_NETDEV;
 p->ingress.hooknum = NF_NETDEV_INGRESS;
 p->ingress.priority = 1;
 ret = nf_register_net_hook(&init_net, &p->ingress);
 if (ret) {
  dev_put(lower);
  memset(&p->ingress, 0, sizeof(p->ingress));
  return ret;
 }
 rcu_assign_pointer(p->lower, lower);
 return 0;
}
static void ovnet_unregister_dev(struct net_device *dev)
{
 struct ovnet_priv *p = netdev_priv(dev);
 struct net_device *lower = rtnl_dereference(p->lower);
 if (!lower)
  return;
 nf_unregister_net_hook(&init_net, &p->ingress);
 RCU_INIT_POINTER(p->lower, NULL);
 synchronize_net();
 memset(&p->ingress, 0, sizeof(p->ingress));
 dev_put(lower);
}
static netdev_tx_t ovnet_xmit(struct sk_buff *skb, struct net_device *dev)
{
 struct ovnet_priv *p = netdev_priv(dev);
 struct net_device *lower;
 __be32 destination;
 int ret;
 if (skb->protocol != htons(ETH_P_IP) && skb->protocol != htons(ETH_P_IPV6) &&
     skb->protocol != htons(ETH_P_ARP) && skb->protocol != htons(ETH_P_RARP)) {
  dev_kfree_skb(skb);
  return NETDEV_TX_OK;
 }
 rcu_read_lock();
 lower = rcu_dereference(p->lower);
 if (!lower) {
  dev->stats.tx_dropped++;
  rcu_read_unlock();
  dev_kfree_skb(skb);
  return NETDEV_TX_OK;
 }
 skb->dev = lower;
 if (skb->protocol == htons(ETH_P_IP)) {
  const struct iphdr *ip = ip_hdr(skb);
  bool remote = ip->daddr != htonl(INADDR_BROADCAST) &&
     (((__force u32)ip->daddr ^ (__force u32)p->peer4) & 0xffffff);
  destination = remote ? p->peer4 : ip->daddr;
  if (remote) {
   dev->stats.tx_packets++;
   dev->stats.tx_bytes += skb->len;
  }
  ret = neigh_xmit(NEIGH_ARP_TABLE, lower, &destination, skb);
 } else {
  ret = neigh_xmit(NEIGH_ND_TABLE, lower, &p->peer6, skb);
 }
 rcu_read_unlock();
 if (READ_ONCE(s_debug))
  pr_info("OVNET:transmit result %d\n", ret);
 return NETDEV_TX_OK;
}
static int ovnet_open(struct net_device *dev)
{
 netif_tx_start_all_queues(dev);
 return 0;
}
static int ovnet_close(struct net_device *dev)
{
 netif_tx_stop_all_queues(dev);
 return 0;
}
static int ovnet_init_dev(struct net_device *dev) { return 0; }
static const struct net_device_ops ovnet_netdev_ops = {
 .ndo_init = ovnet_init_dev, .ndo_open = ovnet_open, .ndo_stop = ovnet_close,
 .ndo_start_xmit = ovnet_xmit, .ndo_validate_addr = eth_validate_addr,
};
static void ovnet_setup(struct net_device *dev)
{
 ether_setup(dev);
 dev->netdev_ops = &ovnet_netdev_ops;
 dev->tx_queue_len = 500;
 dev->features |= 0x20000fd500e9ULL;
 dev->hw_features |= dev->features;
 dev->vlan_features |= dev->features;
 dev->hw_enc_features |= 0xfd50069ULL;
 dev->priv_flags |= 0x90;
 dev->priv_flags &= ~0x20820UL;
 eth_hw_addr_random(dev);
 dev->needs_free_netdev = true;
}
enum { OVNET_UNSPEC, OVNET_BIND, OVNET_PEER4, OVNET_PEER6, OVNET_MAX = OVNET_PEER6 };
static const struct nla_policy ovnet_policy[OVNET_MAX + 1] = {
 [OVNET_BIND] = { .type = NLA_U32 },
 [OVNET_PEER4] = { .type = NLA_U32 },
 [OVNET_PEER6] = { .type = NLA_BINARY, .len = sizeof(struct in6_addr) },
};
static int ovnet_changelink(struct net_device *dev, struct nlattr *tb[],
                            struct nlattr *data[], struct netlink_ext_ack *extack)
{
 struct ovnet_priv *p = netdev_priv(dev);
 int ret;
 if (!data)
  return 0;
 if (data[OVNET_BIND]) {
  u32 index = nla_get_u32(data[OVNET_BIND]);
  if (index != p->lower_index) {
   ovnet_unregister_dev(dev);
   p->lower_index = index;
   if (index) {
    ret = ovnet_register_dev(dev, index);
    if (ret)
     return ret;
    update_ovnet_org_if(index, dev->ifindex);
   } else {
    del_if_map_by_ovnet(dev->ifindex);
   }
  }
 }
 if (data[OVNET_PEER4])
  p->peer4 = nla_get_be32(data[OVNET_PEER4]);
 if (data[OVNET_PEER6])
  nla_memcpy(&p->peer6, data[OVNET_PEER6], sizeof(p->peer6));
 return 0;
}
static int ovnet_newlink(struct net_device *dev,
                         struct rtnl_newlink_params *params,
                         struct netlink_ext_ack *extack)
{
 int ret = register_netdevice(dev);
 if (ret)
  return ret;
 return ovnet_changelink(dev, params->tb, params->data, extack);
}
static void ovnet_dellink(struct net_device *dev, struct list_head *head)
{
 del_if_map_by_ovnet(dev->ifindex);
 ovnet_unregister_dev(dev);
 unregister_netdevice_queue(dev, head);
}
static size_t ovnet_get_size(const struct net_device *dev) { return 36; }
static int ovnet_fillinfo(struct sk_buff *skb, const struct net_device *dev)
{
 const struct ovnet_priv *p = netdev_priv(dev);
 if (nla_put_u32(skb, OVNET_BIND, p->lower_index) ||
     nla_put_be32(skb, OVNET_PEER4, p->peer4) ||
     nla_put(skb, OVNET_PEER6, sizeof(p->peer6), &p->peer6))
  return -EMSGSIZE;
 return 0;
}
static struct rtnl_link_ops ovnet_link_ops = {
 .kind = "ovnet", .priv_size = sizeof(struct ovnet_priv), .setup = ovnet_setup,
 .maxtype = OVNET_MAX, .policy = ovnet_policy, .newlink = ovnet_newlink,
 .changelink = ovnet_changelink, .dellink = ovnet_dellink,
 .get_size = ovnet_get_size, .fill_info = ovnet_fillinfo,
};
static int ovnet_netdev_event(struct notifier_block *nb, unsigned long event, void *info)
{
 struct net_device *lower = netdev_notifier_info_to_dev(info), *dev;
 if (event != NETDEV_UNREGISTER)
  return NOTIFY_DONE;
 for_each_netdev(&init_net, dev) {
  struct ovnet_priv *p;
  if (dev->netdev_ops != &ovnet_netdev_ops)
   continue;
  p = netdev_priv(dev);
  if (rtnl_dereference(p->lower) == lower) {
   ovnet_unregister_dev(dev);
   p->lower_index = 0;
   del_if_map_by_ovnet(dev->ifindex);
  }
 }
 return NOTIFY_DONE;
}
static struct notifier_block ovnet_netdev_notifier = { .notifier_call = ovnet_netdev_event };
static struct ctl_table ovnet_sysctl[] = {
 { .procname = "debug", .data = &s_debug, .maxlen = sizeof(int), .mode = 0644,
   .proc_handler = proc_dointvec },
 { .procname = "enable", .data = &s_enable, .maxlen = sizeof(int), .mode = 0644,
   .proc_handler = proc_dointvec },
};
static int __init ovnet_dev_init(void)
{
 struct net_device *dev;
 int ret, i;
 ret = rtnl_link_register(&ovnet_link_ops);
 if (ret)
  return ret;
 ret = register_netdevice_notifier(&ovnet_netdev_notifier);
 if (ret)
  goto link;
 rtnl_lock();
 for (i = 0; i < numvnets; i++) {
  dev = alloc_netdev(sizeof(struct ovnet_priv), "ovnet%d", NET_NAME_UNKNOWN, ovnet_setup);
  if (!dev) { ret = -ENOMEM; goto devices; }
  dev->rtnl_link_ops = &ovnet_link_ops;
  ret = register_netdevice(dev);
  if (ret) { free_netdev(dev); goto devices; }
 }
 rtnl_unlock();
 sysctl_header = register_net_sysctl(&init_net, "net/ovnet_dev", ovnet_sysctl);
 if (!sysctl_header) { ret = -ENOMEM; goto notifier; }
 return 0;
devices:
 rtnl_unlock();
notifier:
 unregister_netdevice_notifier(&ovnet_netdev_notifier);
link:
 rtnl_link_unregister(&ovnet_link_ops);
 return ret;
}
static void __exit ovnet_dev_fini(void)
{
 unregister_netdevice_notifier(&ovnet_netdev_notifier);
 rtnl_link_unregister(&ovnet_link_ops);
 if (sysctl_header)
  unregister_net_sysctl_table(sysctl_header);
}
module_init(ovnet_dev_init);
module_exit(ovnet_dev_fini);
MODULE_ALIAS_RTNL_LINK("ovnet");
MODULE_DESCRIPTION("OPLUS virtual network support");
MODULE_LICENSE("GPL");
