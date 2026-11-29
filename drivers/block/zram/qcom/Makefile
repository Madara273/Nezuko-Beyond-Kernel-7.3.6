# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_CANOE_ZRAM) += zram.o
zram-y := zcomp.o zram_drv.o
zram-$(CONFIG_HYBRIDSWAP) += hybridswap/hybridmain.o hybridswap/display.o
zram-$(CONFIG_HYBRIDSWAP_SWAPD) += hybridswap/hybridswapd.o
zram-$(CONFIG_HYBRIDSWAP_CORE) += hybridswap/hybridswap.o
ccflags-y += -I$(src) -I$(src)/hybridswap
ccflags-y += -I$(srctree)/drivers/soc/qcom/qpace
ccflags-y += -I$(srctree)/mm/oplus -I$(srctree)/kernel/sched/oplus
