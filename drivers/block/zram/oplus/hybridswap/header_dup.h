// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020-2025 Oplus. All rights reserved.
 */

#ifndef HYBRIDSWAP_HEADER_DUP_H
#define HYBRIDSWAP_HEADER_DUP_H

/*
 * the reason why not use memcg_page_state because memcg use use_hierarchy
 * always true from kernel-5.15
 */
unsigned long memcg_page_state_local(struct mem_cgroup *memcg, int idx);

#endif /* HYBRIDSWAP_HEADER_DUP_H */
