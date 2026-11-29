# SPDX-License-Identifier: GPL-2.0
# Any varying coverage in these files is non-deterministic
# and is generally not a function of system call inputs.
KCOV_INSTRUMENT := n

ifeq ($(CONFIG_KCSAN),y)
KBUILD_CFLAGS += -g -fno-omit-frame-pointer
endif

obj-y += update.o sync.o
obj-$(CONFIG_TREE_SRCU) += srcutree.o
obj-$(CONFIG_TINY_SRCU) += srcutiny.o
obj-$(CONFIG_RCU_SCALE_TEST) += rcuscale.o
obj-$(CONFIG_RCU_REF_SCALE_TEST) += refscale.o
obj-$(CONFIG_TREE_RCU) += tree.o
obj-$(CONFIG_TINY_RCU) += tiny.o
obj-$(CONFIG_RCU_NEED_SEGCBLIST) += rcu_segcblist.o

# Qualcomm platform modules
obj-$(CONFIG_RCU_TORTURE_TEST) += rcutorture.o

CFLAGS_rcutorture.o += -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/sound/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include -I$(srctree)/arch/arm64/kvm/hyp/include/module
