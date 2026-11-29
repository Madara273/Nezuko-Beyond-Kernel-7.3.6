# SPDX-License-Identifier: GPL-2.0

obj-$(CONFIG_LEDS_MT6360)	+= leds-mt6360.o
obj-$(CONFIG_LEDS_MT6370_FLASH)	+= leds-mt6370-flash.o
obj-$(CONFIG_LEDS_AAT1290)	+= leds-aat1290.o
obj-$(CONFIG_LEDS_AS3645A)	+= leds-as3645a.o
obj-$(CONFIG_LEDS_KTD2692)	+= leds-ktd2692.o
obj-$(CONFIG_LEDS_LM3601X)	+= leds-lm3601x.o
obj-$(CONFIG_LEDS_MAX77693)	+= leds-max77693.o
obj-$(CONFIG_LEDS_RT4505)	+= leds-rt4505.o
obj-$(CONFIG_LEDS_RT8515)	+= leds-rt8515.o
obj-$(CONFIG_LEDS_S2M_FLASH)	+= leds-s2m-flash.o
obj-$(CONFIG_LEDS_SGM3140)	+= leds-sgm3140.o
obj-$(CONFIG_LEDS_SY7802)	+= leds-sy7802.o
obj-$(CONFIG_LEDS_TPS6131X)	+= leds-tps6131x.o

# Qualcomm platform modules
obj-$(CONFIG_LEDS_QCOM_FLASH) += leds-qcom-flash.o

CFLAGS_leds-qcom-flash.o += -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/sound/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include

