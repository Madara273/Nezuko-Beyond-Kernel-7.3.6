/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Internal interface between the parts of oplus_network_dns_optimizer:
 * race (oplus_dns_race.c), reserve (oplus_dns_reserve.c), rtx
 * (oplus_dns_rtx.c) and fast retransmit (oplus_dns_fast_retransmit.c).
 */
#ifndef _OPLUS_DNS_OPTIMIZER_H
#define _OPLUS_DNS_OPTIMIZER_H

#include <linux/types.h>

/* skb->mark bit set on packets this module re-sends itself */
#define DNS_OPT_RESENT_MARK	0x2000000

#define DNS_DOMAIN_LEN		256

int oplus_dns_race_init(void);
void oplus_dns_race_exit(void);
int oplus_dns_reserve_init(void);
void oplus_dns_reserve_exit(void);
int oplus_dns_rtx_init(void);
void oplus_dns_rtx_exit(void);
int oplus_dns_fast_retransmit_init(void);
void oplus_dns_fast_retransmit_exit(void);

/*
 * Ask the race path whether a query for @domain (uid @uid) is still worth
 * retransmitting: 0 when a raced answer has already been delivered.
 */
int request_dns_race(const char *domain, size_t len, u32 uid);

/* Answer a repeated query for @domain from the reserve cache; 0 on a hit. */
int request_dns_reserve(const char *domain, size_t len, u32 uid, u16 type);

#endif /* _OPLUS_DNS_OPTIMIZER_H */
