#ifndef OPLUS_KERNEL_COMMON_H
#define OPLUS_KERNEL_COMMON_H
#include <linux/slab.h>
#include <linux/sysctl.h>
#include "../../oplus_network_data_module/include/netlink_api.h"
int tuning_response(Netlink__Proto__RequestMessage *, Netlink__Proto__ResponseMessage *, char **, u32 *);
int request_set_empty_rsp_data(Netlink__Proto__RequestMessage *, char **, u32 *);
void data_free(void *);
void tcp_syn_hook(struct sk_buff *);
void tcp_syn_report(struct sk_buff *);
void tcp_congest_control_post_routing_hook(struct sk_buff *);
#endif
