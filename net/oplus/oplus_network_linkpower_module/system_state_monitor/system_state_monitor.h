/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef OPLUS_SYSTEM_STATE_MONITOR_H
#define OPLUS_SYSTEM_STATE_MONITOR_H
#include <linux/types.h>
/* Keep the OEM enum tag: it is part of the exported CFI signatures. */
enum firewall_type {
 FIREWALL_NONE = 0,
 FIREWALL_NIGHTTIME = 1,
 FIREWALL_DUAL_CHANNEL = 2,
 FIREWALL_MEDIA_STREAM = 3,
 FIREWALL_AUDIO_STREAM = 4,
 FIREWALL_NET_DOZE = 5,
};
bool is_allow_firewall(enum firewall_type type);
int enable_firewall(enum firewall_type type);
#endif
