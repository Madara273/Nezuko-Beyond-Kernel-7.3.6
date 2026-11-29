/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef OPLUS_RECOVERED_DPI_APPS_H
#define OPLUS_RECOVERED_DPI_APPS_H
#include <linux/types.h>
#include "dpi_core.h"
#include "../proto-src/netlink_msg.pb-c.h"
int recovered_dpi_set_uids(u32 eventid, Netlink__Proto__RequestMessage *request,
			   char **response, u32 *length);
int recovered_dpi_apps_init(void);
void recovered_dpi_apps_fini(void);
bool recovered_dpi_ip_match(dpi_match_data_t *data);
/* Optional core hook before legacy per-app dispatch, for configured streams. */
bool recovered_dpi_stream_match(struct sk_buff *skb, int dir, dpi_match_data_t *data);
#endif
