// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2008-2022 Oplus Mobile Comm Corp., Ltd. */
#include <linux/module.h>
#include <linux/ip.h>
#include <linux/inet.h>
#include <linux/ipv6.h>
#include <linux/icmp.h>
#include <linux/hashtable.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <net/genetlink.h>
#include <net/tcp.h>
#include <net/udp.h>
#include <net/route.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>

extern u64 get_skb_dpi_id(struct sk_buff *skb, int dir, int in_dev);
#define RECORDS 32
#define FILTERS 4
struct sample { u8 closed; __be16 protocol; __be32 src, dst; __be16 sport, dport; u32 seq; unsigned long stamp; };
struct ping_sample { u8 closed; u16 id, seq; unsigned long stamp; };
struct up_info {
 u32 link, uid, dpi, stamp, retrans, packets, udp_packets, udp_bytes, tcp_bytes;
 s32 score[3]; u32 score_index, rtt_sum, rtt_num, seq;
 s32 score_count; u32 nodata; struct sample sample;
 char ifname[16];
 u32 syn_retrans, syn_normal, data_retrans, data_normal, ping_index;
 struct ping_sample ping[32]; u32 ping_rtt, ping_num, dup_ack;
};
struct down_info {
 u32 link, uid, dpi, stamp, retrans, packets, udp_packets, udp_bytes, tcp_bytes;
 s32 score[3]; u32 score_index, rtt, rtt_num, seq; s32 score_count; u32 nodata;
 char ifname[16]; u32 tcp_retrans, retrans_bytes, tcp_normal, normal_bytes;
 u32 ooo, data_retrans, data_normal, lrcv_time, normal_delay, bad_delay, very_bad_delay, udp_large;
};
/* All fields are native-endian u32, as in the factory generic-netlink ABI. */
struct score_report {
 u32 link; s32 up_score, down_score;
 u32 up_rtt, up_packets, up_retrans, up_loss, down_rtt, down_packets, down_retrans, down_loss;
 u32 down_rate, up_udp_packets, down_udp_packets, up_tcp_bytes, up_udp_bytes;
 u32 down_tcp_bytes, down_udp_bytes, uid, down_tcp_retrans, down_retrans_bytes;
 u32 down_tcp_normal, down_normal_bytes, up_syn_retrans, up_syn_normal;
 u32 up_data_retrans, up_data_normal, down_ooo, down_data_retrans, down_data_normal;
 u32 down_lrcv_time, down_normal_delay, down_bad_delay, down_very_bad_delay;
 u32 down_udp_large, ping_rtt, dup_ack, dpi;
};
static_assert(sizeof(struct up_info) == 0x2a0);
static_assert(sizeof(struct down_info) == 0x88);
static_assert(sizeof(struct score_report) == 0x98);
static_assert(offsetof(struct up_info, sample) == 0x48);
static_assert(offsetof(struct up_info, syn_retrans) == 0x78);
static_assert(offsetof(struct up_info, ping) == 0x90);
static_assert(offsetof(struct up_info, dup_ack) == 0x298);
static_assert(offsetof(struct down_info, tcp_retrans) == 0x58);
static_assert(offsetof(struct score_report, uid) == 0x48);
static_assert(offsetof(struct score_report, dpi) == 0x94);
static struct up_info uplink_score_info[RECORDS];
static struct down_info downlink_score_info[RECORDS];
static u32 foreground_uid[FILTERS], foreground_dpi[FILTERS], active_link[FILTERS];
static DEFINE_SPINLOCK(score_lock);
static int oplus_score_enable_flag = 1, oplus_score_debug;
static u32 oplus_score_user_pid, test_link_index;
static u32 para_rtt = 8, para_rate = 8, para_loss = 16;
static u32 score_params[6] = { 0, 10, 100, 20, 60, 5 };
static struct timer_list report_timer;
static struct ctl_table_header *score_sysctl;
struct ack_entry { u32 port, ack; s64 stamp; struct hlist_node node; };
static DEFINE_HASHTABLE(s_ack_table, 5);
static struct genl_family score_family;

static void send_report(const struct score_report *report)
{
 struct sk_buff *skb; void *hdr;
 if (!oplus_score_user_pid) return;
 skb = genlmsg_new(nla_total_size(sizeof(*report)), GFP_ATOMIC);
 if (!skb) return;
 hdr = genlmsg_put(skb, oplus_score_user_pid, 0, &score_family, 0, 1);
 if (!hdr || nla_put(skb, 8, sizeof(*report), report)) { kfree_skb(skb); return; }
 genlmsg_end(skb, hdr);
 genlmsg_unicast(&init_net, skb, oplus_score_user_pid);
}
static void create_info(u32 uid, u32 dpi, u32 link)
{
 int i, j;
 if (!uid && !dpi) return;
 for (i = 0; i < RECORDS; i++)
  if (uplink_score_info[i].link == link &&
      ((uid && uplink_score_info[i].uid == uid && !dpi) ||
       (dpi && uplink_score_info[i].dpi == dpi && !uid))) return;
 for (i = 0; i < RECORDS; i++) {
  struct up_info *u = &uplink_score_info[i]; struct down_info *d = &downlink_score_info[i];
  if (u->uid || u->dpi) continue;
  memset(u, 0, sizeof(*u)); memset(d, 0, sizeof(*d));
  u->link = d->link = link; u->uid = d->uid = uid; u->dpi = d->dpi = dpi;
  u->sample.closed = 1;
  for (j = 0; j < 32; j++) u->ping[j].closed = 1;
  break;
 }
}
static void add_link(u32 link)
{
 struct net_device *dev; int i, j;
 if (!link) return;
 dev = dev_get_by_index(&init_net, link); if (!dev) return;
 spin_lock_bh(&score_lock);
 for (i = 0; i < FILTERS; i++) if (active_link[i] == link) goto out;
 for (i = 0; i < FILTERS; i++) if (!active_link[i]) {
  active_link[i] = link;
  for (j = 0; j < FILTERS; j++) { create_info(foreground_uid[j], 0, link); create_info(0, foreground_dpi[j], link); }
  break;
 }
out: spin_unlock_bh(&score_lock); dev_put(dev);
}
static void remove_filter(u32 value, bool dpi, bool link)
{
 int i;
 for (i = 0; i < RECORDS; i++) {
  struct up_info *u = &uplink_score_info[i];
  if ((link ? u->link : dpi ? u->dpi : u->uid) == value) {
   memset(u, 0, sizeof(*u)); memset(&downlink_score_info[i], 0, sizeof(downlink_score_info[i]));
  }
 }
 for (i = 0; i < FILTERS; i++) {
  u32 *p = link ? active_link : dpi ? foreground_dpi : foreground_uid;
  if (p[i] == value) p[i] = 0;
 }
}
static u32 ping_uid(u16 id)
{
 int i, j;
 for (i = 0; i < RECORDS; i++) for (j = 0; j < 32; j++)
  if (uplink_score_info[i].ping[j].id == id) return uplink_score_info[i].uid;
 return 0;
}
static bool foreground(u32 uid)
{
 int i; if (!uid) return false;
 for (i = 0; i < FILTERS; i++) if (foreground_uid[i] == uid) return true;
 return false;
}
static void ack_stat(struct up_info *u, struct sk_buff *skb, struct tcphdr *th)
{
 struct ack_entry *a; u32 key = ntohs(th->source) + (skb->protocol == htons(ETH_P_IPV6) ? 100000 : 0);
 s64 now = ktime_get_ns();
 hash_for_each_possible(s_ack_table, a, node, key) {
  if (a->port != key) continue;
  if (a->ack == ntohl(th->ack_seq)) { if (now - a->stamp > 1000999999) u->dup_ack = 1; }
  else { a->ack = ntohl(th->ack_seq); a->stamp = now; }
  return;
 }
 a = kmalloc(sizeof(*a), GFP_ATOMIC); if (!a) return;
 a->port = key; a->ack = ntohl(th->ack_seq); a->stamp = now;
 hash_add(s_ack_table, &a->node, key);
}
static bool gateway_packet(struct sk_buff *skb)
{
 struct flowi4 flow = {}; struct rtable *rt; __be32 gateway = 0;
 if (strcmp(skb->dev->name, "wlan0") || !(skb->dev->flags & IFF_UP)) return false;
 flow.flowi4_oif = skb->dev->ifindex; flow.daddr = in_aton("8.8.8.8");
 rt = ip_route_output_flow(dev_net(skb->dev), &flow, NULL);
 if (IS_ERR(rt)) return false;
 if (rt->rt_gw_family == AF_INET) gateway = rt->rt_gw4;
 ip_rt_put(rt);
 return gateway && ip_hdr(skb)->daddr == gateway;
}
static void packet_stat(struct sk_buff *skb, struct sock *sk, u32 uid, u8 proto, bool up)
{
 u32 dpi = get_skb_dpi_id(skb, up, !up), seq, rtt, delay;
 int i; struct tcphdr *th = tcp_hdr(skb); struct tcp_sock *tp = sk && proto == IPPROTO_TCP ? tcp_sk(sk) : NULL;
 bool v4 = skb->protocol == htons(ETH_P_IP);
 spin_lock_bh(&score_lock);
 for (i = 0; i < RECORDS; i++) {
  struct up_info *u = &uplink_score_info[i]; struct down_info *d = &downlink_score_info[i];
  bool by_dpi = dpi && u->dpi == dpi;
  if (u->link != skb->dev->ifindex || !((u->uid == uid && !u->dpi) || by_dpi)) continue;
  if (by_dpi) d->uid = uid;
  if (proto == IPPROTO_UDP) {
   if (up) { u->udp_packets++; u->udp_bytes += skb->len; }
   else { d->udp_packets++; d->udp_bytes += skb->len; if (skb->len > 512) d->udp_large++; }
  } else if (tp) {
   seq = ntohl(th->seq);
   if (up) {
    if (inet_csk(sk)->icsk_retransmits >= 3 && tp->high_seq && before(seq, tp->high_seq)) u->retrans++; else u->packets++;
    u->tcp_bytes += skb->len;
    if (sk->sk_state == TCP_SYN_SENT) { if (before(seq, tp->snd_nxt)) u->syn_retrans++; else u->syn_normal++; }
    else if (v4 && ntohs(ip_hdr(skb)->tot_len) > (ip_hdr(skb)->ihl + th->doff) * 4) {
     if (before(seq, tp->snd_nxt)) u->data_retrans++; else u->data_normal++;
    }
    ack_stat(u, skb, th); u->seq = seq;
    rtt = tp->rack.rtt_us / 1000;
    if (rtt > 10 && rtt < 600000) { u->rtt_sum += rtt; u->rtt_num++; }
    else if (tp->rack.rtt_us < 1000 && tp->srtt_us / 8000 > 10) { u->rtt_sum += tp->srtt_us / 8000; u->rtt_num++; }
    if (!u->sample.closed && v4 && u->sample.protocol == skb->protocol &&
        u->sample.src == ip_hdr(skb)->saddr && u->sample.dst == ip_hdr(skb)->daddr &&
        u->sample.sport == th->source && u->sample.dport == th->dest && (th->fin || th->rst))
     u->sample.closed = 1;
    else if (u->sample.closed && v4 && ntohs(ip_hdr(skb)->tot_len) > (ip_hdr(skb)->ihl + th->doff) * 4) {
     u->sample = (struct sample){ .protocol = skb->protocol, .src = ip_hdr(skb)->saddr, .dst = ip_hdr(skb)->daddr,
       .sport = th->source, .dport = th->dest, .seq = seq, .stamp = jiffies };
    }
   } else {
    if (!u->sample.closed && v4 && u->sample.src == ip_hdr(skb)->daddr && u->sample.dst == ip_hdr(skb)->saddr &&
        u->sample.sport == th->dest && u->sample.dport == th->source &&
        (th->fin || th->rst || (th->ack && after(ntohl(th->ack_seq), u->sample.seq)))) u->sample.closed = 1;
    delay = jiffies_to_msecs((u32)jiffies - inet_csk(sk)->icsk_ack.lrcvtime);
    if (sk->sk_state != TCP_SYN_SENT && before(seq, tp->rcv_nxt) && tp->out_of_order_queue.rb_node && tp->srtt_us && delay > tp->srtt_us / 16000) d->retrans++; else d->packets++;
    d->tcp_bytes += skb->len;
    if (before(seq, tp->rcv_nxt)) { d->tcp_retrans++; d->retrans_bytes += skb->len; }
    else { d->tcp_normal++; d->normal_bytes += skb->len; }
    if (after(seq, tp->rcv_nxt) && tp->out_of_order_queue.rb_node) d->ooo++;
    if (sk->sk_state != TCP_SYN_SENT && v4 && ntohs(ip_hdr(skb)->tot_len) > (ip_hdr(skb)->ihl + th->doff) * 4) {
     if (before(seq, tp->rcv_nxt)) d->data_retrans++; else if (!(tp->rcv_nxt <= seq && tp->out_of_order_queue.rb_node)) d->data_normal++;
    }
    if (delay < 200) d->normal_delay++; else if (delay < 1000) d->bad_delay++; else d->very_bad_delay++;
    if (delay < 5000) d->lrcv_time += delay;
    d->seq = seq; rtt = tp->rcv_rtt_est.rtt_us / 8000;
    if (rtt > 0) { d->rtt = (d->rtt * d->rtt_num + rtt) / (d->rtt_num + 1); d->rtt_num++; d->stamp = jiffies; }
   }
  } else if (proto == IPPROTO_ICMP && v4) {
   struct icmphdr *ic = icmp_hdr(skb); int j;
   if (up && ic->type == ICMP_ECHO && gateway_packet(skb)) {
    struct ping_sample *p = &u->ping[u->ping_index];
    *p = (struct ping_sample){ .id = ntohs(ic->un.echo.id), .seq = ntohs(ic->un.echo.sequence), .stamp = jiffies };
    u->ping_index = (u->ping_index + 1) & 31;
   } else if (!up && ic->type == ICMP_ECHOREPLY) for (j = 0; j < 32; j++) {
    struct ping_sample *p = &u->ping[j];
    if (!p->closed && p->id == ntohs(ic->un.echo.id) && p->seq == ntohs(ic->un.echo.sequence)) {
     rtt = jiffies_to_msecs(jiffies - p->stamp); p->closed = 1;
     u->ping_rtt = (u->ping_rtt * u->ping_num + rtt) / (u->ping_num + 1); u->ping_num++;
    }
   }
  }
 }
 spin_unlock_bh(&score_lock);
}
static unsigned int score_hook(void *priv, struct sk_buff *skb, const struct nf_hook_state *state)
{
 struct sock *sk; u32 uid = 0; u8 proto; int offset; bool up = state->hook == NF_INET_POST_ROUTING;
 if (!oplus_score_enable_flag || !skb->dev) return NF_ACCEPT;
 if (skb->protocol == htons(ETH_P_IP)) {
  if (!pskb_may_pull(skb, skb_network_offset(skb) + sizeof(struct iphdr))) return NF_ACCEPT;
  proto = ip_hdr(skb)->protocol; offset = skb_network_offset(skb) + ip_hdr(skb)->ihl * 4;
  if (ip_is_fragment(ip_hdr(skb))) return NF_ACCEPT;
 } else if (skb->protocol == htons(ETH_P_IPV6)) {
  if (!pskb_may_pull(skb, skb_network_offset(skb) + sizeof(struct ipv6hdr))) return NF_ACCEPT;
  proto = ipv6_hdr(skb)->nexthdr; offset = skb_network_offset(skb) + sizeof(struct ipv6hdr);
 } else return NF_ACCEPT;
 if (proto != IPPROTO_TCP && proto != IPPROTO_UDP && proto != IPPROTO_ICMP) return NF_ACCEPT;
 if (proto == IPPROTO_ICMP && (skb->protocol != htons(ETH_P_IP) || ip_hdr(skb)->saddr == ip_hdr(skb)->daddr)) return NF_ACCEPT;
 if (!pskb_may_pull(skb, offset + (proto == IPPROTO_TCP ? sizeof(struct tcphdr) : sizeof(struct udphdr)))) return NF_ACCEPT;
 skb_set_transport_header(skb, offset); sk = skb_to_full_sk(skb);
 if (!sk && proto == IPPROTO_UDP) {
  struct udphdr *uh = udp_hdr(skb); int dif = skb_dst(skb) && skb_dst(skb)->dev ? skb_dst(skb)->dev->ifindex : skb->skb_iif;
  if (skb->protocol == htons(ETH_P_IP))
   sk = __udp4_lib_lookup(dev_net(skb->dev), ip_hdr(skb)->saddr, uh->source,
                         ip_hdr(skb)->daddr, uh->dest, dif, 0, &udp_table, skb);
  else
   sk = __udp6_lib_lookup(dev_net(skb->dev), &ipv6_hdr(skb)->saddr, uh->source,
                         &ipv6_hdr(skb)->daddr, uh->dest, dif, 0, &udp_table, skb);
 }
 if (proto == IPPROTO_ICMP && !up && icmp_hdr(skb)->type == ICMP_ECHOREPLY) {
  spin_lock_bh(&score_lock); uid = ping_uid(ntohs(icmp_hdr(skb)->un.echo.id)); spin_unlock_bh(&score_lock);
 } else if (sk && sk_fullsock(sk) && sk->sk_socket) uid = __kuid_val(sk->sk_uid);
 if (!foreground(uid)) return NF_ACCEPT;
 packet_stat(skb, sk, uid, proto, up); return NF_ACCEPT;
}
static struct nf_hook_ops hooks[] = {
 { .hook = score_hook, .pf = NFPROTO_IPV4, .hooknum = NF_INET_POST_ROUTING, .priority = NF_IP_PRI_FILTER + 1 },
 { .hook = score_hook, .pf = NFPROTO_IPV4, .hooknum = NF_INET_LOCAL_IN, .priority = NF_IP_PRI_FILTER + 1 },
 { .hook = score_hook, .pf = NFPROTO_IPV6, .hooknum = NF_INET_POST_ROUTING, .priority = NF_IP6_PRI_FILTER + 1 },
 { .hook = score_hook, .pf = NFPROTO_IPV6, .hooknum = NF_INET_LOCAL_IN, .priority = NF_IP6_PRI_FILTER + 1 },
};
static void calc_report(struct timer_list *timer)
{
 int i, j, bucket; struct ack_entry *a; struct hlist_node *tmp; s64 now = ktime_get_ns();
 spin_lock_bh(&score_lock);
 for (i = 0; i < RECORDS; i++) {
  struct up_info *u = &uplink_score_info[i]; struct down_info *d = &downlink_score_info[i];
  struct score_report r = {}; u32 count;
  if ((!u->uid && !u->dpi) || !u->link || (!d->uid && !d->dpi) || !d->link) continue;
  if (!u->sample.closed) {
   u32 elapsed = jiffies_to_msecs(jiffies - u->sample.stamp);
   if (elapsed >= 1000) { u->rtt_sum += elapsed; u->rtt_num++; }
   if (elapsed >= 10000) u->sample.closed = 1;
  }
  for (j = 0; j < 32; j++) if (!u->ping[j].closed) {
   u32 elapsed = jiffies_to_msecs(jiffies - u->ping[j].stamp);
   if (elapsed > 1000) { u->ping_rtt = (u->ping_rtt * u->ping_num + elapsed) / (u->ping_num + 1); u->ping_num++; }
   if (elapsed > 10000) u->ping[j].closed = 1;
  }
  r.link = d->link; r.up_rtt = u->rtt_num ? u->rtt_sum / u->rtt_num : 0;
  r.up_packets = u->packets; r.up_retrans = u->retrans; count = u->packets + u->retrans; r.up_loss = count ? u->retrans * 100 / count : 0;
  r.down_rtt = d->rtt; r.down_packets = d->packets; r.down_retrans = d->retrans;
  count = d->packets + d->retrans; r.down_loss = count ? d->retrans * 100 / count : 0;
  r.down_rate = d->udp_bytes + d->tcp_bytes;
  r.up_udp_packets = u->udp_packets; r.down_udp_packets = d->udp_packets;
  r.up_tcp_bytes = u->tcp_bytes; r.up_udp_bytes = u->udp_bytes; r.down_tcp_bytes = d->tcp_bytes; r.down_udp_bytes = d->udp_bytes;
  r.uid = u->uid == d->uid ? d->uid : 0;
  r.down_tcp_retrans = d->tcp_retrans; r.down_retrans_bytes = d->retrans_bytes;
  r.down_tcp_normal = d->tcp_normal; r.down_normal_bytes = d->normal_bytes;
  r.up_syn_retrans = u->syn_retrans; r.up_syn_normal = u->syn_normal;
  r.up_data_retrans = u->data_retrans; r.up_data_normal = u->data_normal;
  r.down_ooo = d->ooo; r.down_data_retrans = d->data_retrans; r.down_data_normal = d->data_normal;
  r.down_lrcv_time = d->lrcv_time; r.down_normal_delay = d->normal_delay;
  r.down_bad_delay = d->bad_delay; r.down_very_bad_delay = d->very_bad_delay;
  r.down_udp_large = d->udp_large; r.ping_rtt = u->ping_rtt; r.dup_ack = u->dup_ack;
  if (u->dpi && u->dpi == d->dpi) { r.dpi = d->dpi; r.uid = d->uid; d->uid = 0; }
  u->retrans = u->packets = u->udp_packets = u->udp_bytes = u->tcp_bytes = 0;
  u->syn_retrans = u->syn_normal = u->data_retrans = u->data_normal = 0;
  u->rtt_sum = u->rtt_num = u->ping_rtt = u->ping_num = u->dup_ack = 0;
  d->retrans = d->packets = d->udp_packets = d->udp_bytes = d->tcp_bytes = 0;
  d->tcp_retrans = d->retrans_bytes = d->tcp_normal = d->normal_bytes = 0;
  d->ooo = d->data_retrans = d->data_normal = d->lrcv_time = d->normal_delay = d->bad_delay = d->very_bad_delay = d->udp_large = 0;
  d->rtt_num = 1;
  if (r.uid) send_report(&r);
 }
 hash_for_each_safe(s_ack_table, bucket, tmp, a, node) if (now - a->stamp > 10000000000LL) { hash_del(&a->node); kfree(a); }
 spin_unlock_bh(&score_lock);
 mod_timer(&report_timer, jiffies + HZ);
}
static int score_receive(struct sk_buff *skb, struct genl_info *info)
{
 struct nlattr *nla; u32 *data; int len, i, j; u32 num;
 if (nlmsg_len(nlmsg_hdr(skb)) < GENL_HDRLEN + NLA_HDRLEN) return -EINVAL;
 nla = genlmsg_data(nlmsg_data(nlmsg_hdr(skb)));
 len = nla_len(nla); if (nla->nla_len < NLA_HDRLEN || nla->nla_len > nlmsg_len(nlmsg_hdr(skb)) - GENL_HDRLEN) return -EINVAL;
 data = nla_data(nla); oplus_score_user_pid = NETLINK_CB(skb).portid;
 if (nla_type(nla) == 4) { if (len < 4) return -EINVAL; add_link(data[0]); return 0; }
 spin_lock_bh(&score_lock);
 switch (nla_type(nla)) {
 case 1: if (len < 4) goto invalid; oplus_score_enable_flag = data[0]; break;
 case 3: {
  struct score_report r = {}; if (len < 4) goto invalid;
  r.link = data[0]; r.up_score = r.down_score = -1;
  for (i = 0; i < RECORDS; i++) if (uplink_score_info[i].link == r.link) { int k, uc = 0, dc = 0; u32 us = 0, ds = 0;
   for (k = 0; k < 3; k++) { if (uplink_score_info[i].score[k] > 0) { us += uplink_score_info[i].score[k]; uc++; }
    if (downlink_score_info[i].score[k] > 0) { ds += downlink_score_info[i].score[k]; dc++; } }
   r.up_score = uc ? us / uc : -1; r.down_score = dc ? ds / dc : -1; break; }
  if (i < RECORDS) send_report(&r); break;
 }
 case 5: if (len < 4) goto invalid; remove_filter(data[0], false, true); break;
 case 6: memset(uplink_score_info, 0, sizeof(uplink_score_info)); memset(downlink_score_info, 0, sizeof(downlink_score_info)); break;
 case 7: if (len < sizeof(score_params)) goto invalid; memcpy(score_params, data, sizeof(score_params)); oplus_score_debug = score_params[0]; break;
 case 9: case 10:
  if (len < 4 || data[0] < 1 || data[0] > FILTERS || len < (data[0] + 1) * sizeof(u32)) goto invalid;
  num = data[0];
  for (i = 0; i < num; i++) {
   if (nla_type(nla) == 10) { remove_filter(data[i + 1], false, false); continue; }
   for (j = 0; j < FILTERS; j++) if (!foreground_uid[j]) { foreground_uid[j] = data[i + 1]; break; }
   for (j = 0; j < FILTERS; j++) if (active_link[j]) create_info(data[i + 1], 0, active_link[j]);
  }
  break;
 case 11: case 12:
  if (len < 8) goto invalid;
  if (nla_type(nla) == 12) { remove_filter(data[1], true, false); break; }
  for (j = 0; j < FILTERS; j++) if (!foreground_dpi[j]) { foreground_dpi[j] = data[1]; break; }
  for (j = 0; j < FILTERS; j++) if (active_link[j]) create_info(0, data[1], active_link[j]);
  break;
 default: goto invalid;
 }
 spin_unlock_bh(&score_lock); return 0;
invalid: spin_unlock_bh(&score_lock); return -EINVAL;
}
static const struct genl_ops score_ops[] = { { .cmd = 1, .doit = score_receive } };
static struct genl_family score_family = { .name = "net_score", .version = 1, .maxattr = 12,
 .module = THIS_MODULE, .ops = score_ops, .n_ops = ARRAY_SIZE(score_ops) };
static int proc_set_test_link_index(const struct ctl_table *ctl, int write, void __user *buffer, size_t *lenp, loff_t *ppos)
{
 u32 old = test_link_index; int ret = proc_dointvec(ctl, write, buffer, lenp, ppos);
 if (!ret && write) { if (test_link_index) add_link(test_link_index); else { spin_lock_bh(&score_lock); remove_filter(old, false, true); spin_unlock_bh(&score_lock); } }
 return ret;
}
static struct ctl_table score_table[] = {
 { .procname = "oplus_score_debug", .data = &oplus_score_debug, .maxlen = sizeof(int), .mode = 0644, .proc_handler = proc_dointvec },
 { .procname = "oplus_para_rtt", .data = &para_rtt, .maxlen = sizeof(int), .mode = 0644, .proc_handler = proc_dointvec },
 { .procname = "oplus_score_para_rate", .data = &para_rate, .maxlen = sizeof(int), .mode = 0644, .proc_handler = proc_dointvec },
 { .procname = "oplus_score_para_loss", .data = &para_loss, .maxlen = sizeof(int), .mode = 0644, .proc_handler = proc_dointvec },
 { .procname = "test_link_index", .data = &test_link_index, .maxlen = sizeof(int), .mode = 0644, .proc_handler = proc_set_test_link_index },
};
static int __init score_init(void)
{
 int ret = genl_register_family(&score_family); if (ret) return ret;
 ret = nf_register_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
 if (ret) { genl_unregister_family(&score_family); return ret; }
 score_sysctl = register_net_sysctl(&init_net, "net/oplus_score", score_table);
 timer_setup(&report_timer, calc_report, 0); mod_timer(&report_timer, jiffies + HZ); return 0;
}
static void __exit score_exit(void)
{
 struct ack_entry *a; struct hlist_node *tmp; int bucket;
 nf_unregister_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks)); timer_shutdown_sync(&report_timer);
 genl_unregister_family(&score_family); if (score_sysctl) unregister_net_sysctl_table(score_sysctl);
 hash_for_each_safe(s_ack_table, bucket, tmp, a, node) { hash_del(&a->node); kfree(a); }
}
module_init(score_init); module_exit(score_exit);
MODULE_LICENSE("GPL v2"); MODULE_DESCRIPTION("Oplus UID/DPI network score monitor");
