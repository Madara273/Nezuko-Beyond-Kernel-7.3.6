# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_HVC_CONSOLE)	+= hvc_vio.o hvsi_lib.o
obj-$(CONFIG_HVC_OPAL)		+= hvc_opal.o hvsi_lib.o
obj-$(CONFIG_HVC_OLD_HVSI)	+= hvsi.o
obj-$(CONFIG_HVC_RTAS)		+= hvc_rtas.o
obj-$(CONFIG_HVC_DCC)		+= hvc_dcc.o
obj-$(CONFIG_HVC_DRIVER)	+= hvc_console.o
obj-$(CONFIG_HVC_IRQ)		+= hvc_irq.o
obj-$(CONFIG_HVC_XEN)		+= hvc_xen.o
obj-$(CONFIG_HVC_IUCV)		+= hvc_iucv.o
obj-$(CONFIG_HVC_UDBG)		+= hvc_udbg.o
obj-$(CONFIG_HVC_RISCV_SBI)	+= hvc_riscv_sbi.o
obj-$(CONFIG_HVCS)		+= hvcs.o

# Qualcomm platform modules
obj-$(CONFIG_HVC_GUNYAH) += hvc_gunyah.o

CFLAGS_hvc_gunyah.o += -I$(srctree)/drivers/virt/gunyah -I$(srctree)/include/linux -I$(srctree)/drivers/firmware/qcom -I$(srctree)/include/linux/firmware/qcom -I$(srctree)/arch/arm64/gunyah -I$(srctree)/drivers/soc/qcom/hab -I$(srctree)/drivers/soc/qcom -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/sound/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include -I$(srctree)/arch/arm64/kvm/hyp/include/module
