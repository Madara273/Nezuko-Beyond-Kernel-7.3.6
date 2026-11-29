# SPDX-License-Identifier: GPL-2.0-only

# Qualcomm platform modules
obj-$(CONFIG_QTI_PAGE_COMPRESSION_ENGINE) += qpace_drv.o
qpace_drv-y := qpace.o

CFLAGS_qpace.o += -I$(srctree)/drivers/soc/qcom/qpace -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/sound/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include -I$(srctree)/arch/arm64/kvm/hyp/include/module
