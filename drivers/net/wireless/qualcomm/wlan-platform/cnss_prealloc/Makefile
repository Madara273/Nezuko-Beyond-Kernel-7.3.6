# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -Wmissing-prototypes

ccflags-y += -I$(WLAN_PLATFORM_ROOT)/inc
ccflags-y += -I$(WLAN_PLATFORM_ROOT)/cnss_utils

ifeq ($(CONFIG_CNSS_PREALLOC_DEBUG_LEAK),y)
ccflags-y += -DCONFIG_CNSS_PREALLOC_DEBUG_LEAK
endif

obj-$(CONFIG_WCNSS_MEM_PRE_ALLOC) += cnss_prealloc.o
