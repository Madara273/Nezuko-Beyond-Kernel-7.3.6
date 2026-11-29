# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_ADI_I3C_MASTER)		+= adi-i3c-master.o
obj-$(CONFIG_CDNS_I3C_MASTER)		+= i3c-master-cdns.o
obj-$(CONFIG_DW_I3C_MASTER)		+= dw-i3c-master.o
obj-$(CONFIG_AST2600_I3C_MASTER)	+= ast2600-i3c-master.o
obj-$(CONFIG_SVC_I3C_MASTER)		+= svc-i3c-master.o
obj-$(CONFIG_MIPI_I3C_HCI)		+= mipi-i3c-hci/
obj-$(CONFIG_RENESAS_I3C)		+= renesas-i3c.o
obj-$(CONFIG_AMD_AXI_I3C_MASTER)	+= amd-i3c-master.o

# Qualcomm platform modules
obj-$(CONFIG_I3C_MASTER_MSM_GENI) += i3c-master-msm-geni.o

CFLAGS_i3c-master-msm-geni.o += -I$(srctree)/drivers/i3c/master -I$(srctree)/drivers/dma/qcom -I$(srctree)/kernel/trace -I$(srctree)/drivers/soc/qcom -I$(srctree)/drivers/dma-buf/heaps -I$(srctree)/drivers/soc/qcom/mem_buf -I$(srctree)/include/linux -I$(srctree)/drivers/firmware/qcom -I$(srctree)/include/linux/firmware/qcom -I$(srctree)/drivers/virt/gunyah -I$(srctree)/arch/arm64/gunyah -I$(srctree)/drivers/soc/qcom/hab -I$(srctree)/include/linux/gunyah -I$(srctree)/drivers/pinctrl/qcom -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/sound/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include

