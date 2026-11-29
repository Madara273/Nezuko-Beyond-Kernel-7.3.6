# SPDX-License-Identifier: GPL-2.0

obj-$(CONFIG_LEDS_GROUP_MULTICOLOR)	+= leds-group-multicolor.o
obj-$(CONFIG_LEDS_KTD202X)		+= leds-ktd202x.o
obj-$(CONFIG_LEDS_LP5812)		+= leds-lp5812.o
obj-$(CONFIG_LEDS_LP5860_CORE)		+= leds-lp5860-core.o
obj-$(CONFIG_LEDS_LP5860_SPI)		+= leds-lp5860-spi.o
obj-$(CONFIG_LEDS_NCP5623)		+= leds-ncp5623.o
obj-$(CONFIG_LEDS_PWM_MULTICOLOR)	+= leds-pwm-multicolor.o
obj-$(CONFIG_LEDS_S2M_RGB)		+= leds-s2m-rgb.o
obj-$(CONFIG_LEDS_MT6370_RGB)		+= leds-mt6370-rgb.o

# Qualcomm platform modules
obj-$(CONFIG_LEDS_QCOM_LPG) += leds-qcom-lpg.o

CFLAGS_leds-qcom-lpg.o += -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/sound/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include
