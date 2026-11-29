# SPDX-License-Identifier: GPL-2.0
#
# Makefile for ALSA
#

snd-usb-audio-y := 	card.o \
			clock.o \
			endpoint.o \
			fcp.o \
			format.o \
			helper.o \
			implicit.o \
			mixer.o \
			mixer_quirks.o \
			mixer_scarlett.o \
			mixer_scarlett2.o \
			mixer_us16x08.o \
			mixer_s1810c.o \
			pcm.o \
			power.o \
			proc.o \
			quirks.o \
			stream.o \
			validate.o

snd-usb-audio-$(CONFIG_SND_USB_AUDIO_MIDI_V2) += midi2.o
snd-usb-audio-$(CONFIG_SND_USB_AUDIO_USE_MEDIA_CONTROLLER) += media.o

snd-usbmidi-lib-y := midi.o

# Toplevel Module Dependency
obj-$(CONFIG_SND_USB_AUDIO) += snd-usb-audio.o snd-usbmidi-lib.o

obj-$(CONFIG_SND_USB_UA101) += snd-usbmidi-lib.o
obj-$(CONFIG_SND_USB_USX2Y) += snd-usbmidi-lib.o
obj-$(CONFIG_SND_USB_US122L) += snd-usbmidi-lib.o

obj-$(CONFIG_SND) += misc/ usx2y/ caiaq/ 6fire/ hiface/ bcd2000/ qcom/
obj-$(CONFIG_SND_USB_LINE6)	+= line6/

# Qualcomm platform modules
obj-$(CONFIG_SND_USB_AUDIO_QMI) += snd-usb-audio-qmi.o
snd-usb-audio-qmi-y := usb_audio_qmi_svc.o usb_audio_qmi_v01.o

CFLAGS_usb_audio_qmi_svc.o += -I$(srctree)/sound/usb -I$(srctree)/kernel/trace -I$(srctree)/drivers/soc/qcom -I$(srctree)/drivers/dma-buf/heaps -I$(srctree)/drivers/soc/qcom/mem_buf -I$(srctree)/include/linux -I$(srctree)/drivers/firmware/qcom -I$(srctree)/include/linux/firmware/qcom -I$(srctree)/drivers/virt/gunyah -I$(srctree)/arch/arm64/gunyah -I$(srctree)/drivers/soc/qcom/hab -I$(srctree)/include/linux/gunyah -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include -I$(srctree)/arch/arm64/kvm/hyp/include/module
CFLAGS_usb_audio_qmi_v01.o += -I$(srctree)/sound/usb -I$(srctree)/kernel/trace -I$(srctree)/drivers/soc/qcom -I$(srctree)/drivers/dma-buf/heaps -I$(srctree)/drivers/soc/qcom/mem_buf -I$(srctree)/include/linux -I$(srctree)/drivers/firmware/qcom -I$(srctree)/include/linux/firmware/qcom -I$(srctree)/drivers/virt/gunyah -I$(srctree)/arch/arm64/gunyah -I$(srctree)/drivers/soc/qcom/hab -I$(srctree)/include/linux/gunyah -I$(srctree)/. -I$(srctree)/drivers/devfreq -I$(srctree)/drivers/pinctrl -I$(srctree)/drivers/ufs/core -I$(srctree)/drivers/ufs/host -I$(srctree)/drivers/usb/dwc3 -I$(srctree)/drivers/usb/gadget -I$(srctree)/drivers/usb/gadget/function -I$(srctree)/drivers/usb/host -I$(srctree)/drivers/dma -I$(srctree)/drivers/extcon -I$(srctree)/drivers/pci -I$(srctree)/drivers/pci/controller/dwc -I$(srctree)/drivers/thermal -I$(srctree)/drivers/ufs -I$(srctree)/drivers/usb -I$(srctree)/block -I$(srctree)/drivers/md -I$(srctree)/arch/arm64/kvm/hyp/include -I$(srctree)/arch/arm64/kvm/hyp/include/module

