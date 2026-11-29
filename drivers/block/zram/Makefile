# SPDX-License-Identifier: GPL-2.0-only

zram_gki-y	:=	zcomp.o zram_drv.o

zram_gki-$(CONFIG_ZRAM_BACKEND_LZO)		+= backend_lzorle.o backend_lzo.o
zram_gki-$(CONFIG_ZRAM_BACKEND_LZ4)		+= backend_lz4.o
zram_gki-$(CONFIG_ZRAM_BACKEND_LZ4HC)	+= backend_lz4hc.o
zram_gki-$(CONFIG_ZRAM_BACKEND_ZSTD)	+= backend_zstd.o
zram_gki-$(CONFIG_ZRAM_BACKEND_DEFLATE)	+= backend_deflate.o
zram_gki-$(CONFIG_ZRAM_BACKEND_842)		+= backend_842.o
zram_gki-$(CONFIG_ZRAM_ANDROID_IOCTL)	+= zram_ioctl.o

obj-$(CONFIG_ZRAM)	+=	zram_gki.o

obj-y += oplus/

obj-$(CONFIG_CANOE_ZRAM) += qcom/
