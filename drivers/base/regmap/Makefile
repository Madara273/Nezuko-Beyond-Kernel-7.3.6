# SPDX-License-Identifier: GPL-2.0
# For include/trace/define_trace.h to include trace.h
CFLAGS_regmap.o := -I$(src)

obj-$(CONFIG_REGMAP) += regmap.o regcache.o
obj-$(CONFIG_REGMAP) += regcache-rbtree.o regcache-flat.o regcache-maple.o
obj-$(CONFIG_DEBUG_FS) += regmap-debugfs.o
obj-$(CONFIG_REGMAP_KUNIT) += regmap-kunit.o
obj-$(CONFIG_REGMAP_AC97) += regmap-ac97.o
obj-$(CONFIG_REGMAP_I2C) += regmap-i2c.o
obj-$(CONFIG_REGMAP_RAM) += regmap-ram.o regmap-raw-ram.o
obj-$(CONFIG_REGMAP_SLIMBUS) += regmap-slimbus.o
obj-$(CONFIG_REGMAP_SPI) += regmap-spi.o
obj-$(CONFIG_REGMAP_SPMI) += regmap-spmi.o
obj-$(CONFIG_REGMAP_IRQ) += regmap-irq.o
obj-$(CONFIG_REGMAP_W1) += regmap-w1.o
obj-$(CONFIG_REGMAP_SOUNDWIRE) += regmap-sdw.o
obj-$(CONFIG_REGMAP_SOUNDWIRE_MBQ) += regmap-sdw-mbq.o
obj-$(CONFIG_REGMAP_SCCB) += regmap-sccb.o
obj-$(CONFIG_REGMAP_I3C) += regmap-i3c.o
obj-$(CONFIG_REGMAP_SPI_AVMM) += regmap-spi-avmm.o
obj-$(CONFIG_REGMAP_MDIO) += regmap-mdio.o
obj-$(CONFIG_REGMAP_FSI) += regmap-fsi.o

# Qualcomm platform modules
obj-$(CONFIG_REGMAP_QTI_DEBUGFS) += qti-regmap-debugfs.o
obj-$(CONFIG_REGMAP_MMIO) += regmap-mmio.o
CFLAGS_qti-regmap-debugfs.o += -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/sound/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include -I$(srctree)/arch/arm64/kvm/hyp/include/module
CFLAGS_regmap-mmio.o += -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/sound/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include -I$(srctree)/arch/arm64/kvm/hyp/include/module
