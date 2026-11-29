# SPDX-License-Identifier: GPL-2.0
# scripts/dtc makefile

# *** Also keep .gitignore in sync when changing ***
hostprogs-always-$(CONFIG_DTC)		+= dtc fdtoverlay
hostprogs-always-$(CHECK_DTBS)		+= dtc

dtc-objs	:= dtc.o flattree.o fstree.o data.o livetree.o treesource.o \
		   srcpos.o checks.o util.o
dtc-objs	+= dtc-lexer.lex.o dtc-parser.tab.o

# The upstream project builds libfdt as a separate library.  We are choosing to
# instead directly link the libfdt object files into fdtoverlay.
libfdt-objs	:= fdt.o fdt_ro.o fdt_wip.o fdt_sw.o fdt_rw.o fdt_strerror.o fdt_empty_tree.o fdt_addresses.o fdt_overlay.o
libfdt		= $(addprefix libfdt/,$(libfdt-objs))
fdtoverlay-objs	:= $(libfdt) fdtoverlay.o util.o

# Source files need to get at the userspace version of libfdt_env.h to compile
HOST_EXTRACFLAGS += -I $(src)/libfdt
HOST_EXTRACFLAGS += -DNO_YAML

# Generated files need one more search path to include headers in source tree
HOSTCFLAGS_dtc-lexer.lex.o := -I $(src)
HOSTCFLAGS_dtc-parser.tab.o := -I $(src)

# dependencies on generated files need to be listed explicitly
$(obj)/dtc-lexer.lex.o: $(obj)/dtc-parser.tab.h

# Canoe overlay merging uses Qualcomm's host-only libfdt extension.
# LineageOS/android_external_dtc: 94f22464476ee2d973803de77f5405ce44d20a9a
hostprogs-always-$(CONFIG_ARCH_CANOE) += fdtget fdtput fdtoverlaymerge ufdt_apply_overlay
fdtget-objs := $(libfdt) canoe/fdtget.o canoe/util.o
fdtput-objs := $(libfdt) canoe/fdtput.o canoe/util.o
fdtoverlaymerge-objs := $(filter-out libfdt/fdt_overlay.o,$(libfdt)) canoe/fdt_overlay.o canoe/fdtoverlaymerge.o canoe/util.o
HOSTCFLAGS_canoe/fdt_overlay.o += -I$(src)/canoe
HOSTCFLAGS_canoe/fdtoverlaymerge.o += -I$(src)/canoe -I$(src)

ufdt_apply_overlay-objs := $(libfdt) canoe/fdt_check.o libufdt/ufdt_overlay.o libufdt/ufdt_convert.o libufdt/ufdt_node.o libufdt/ufdt_node_pool.o libufdt/ufdt_prop_dict.o libufdt/sysdeps/libufdt_sysdeps_posix.o libufdt/tests/src/ufdt_overlay_test_app.o libufdt/tests/src/util.o
$(foreach obj,$(filter libufdt/%,$(ufdt_apply_overlay-objs)),$(eval HOSTCFLAGS_$(obj) += -I$(src)/libufdt/include -I$(src)/libufdt/sysdeps/include -I$(src)/libufdt/tests/src))

HOSTCFLAGS_canoe/util.o += -I$(src)
# AOSP system/libufdt: 657f54c72d9e045f450c62007a05343a2447356e
