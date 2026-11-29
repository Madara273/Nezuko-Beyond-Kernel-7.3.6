/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINKPOWER_SK_LOOKUP_H
#define _LINKPOWER_SK_LOOKUP_H
#include <net/inet_hashtables.h>
#include <net/inet6_hashtables.h>
#include "sk_pid_hook.h"
struct sock *my_lookup_sk(sk_info_struct *info);
#endif
