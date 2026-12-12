# SPDX-License-Identifier: GPL-2.0
ccflags-y += -I$(src)			# needed for trace events

obj-$(CONFIG_ASHMEM)		+= ashmem.o
ashmem-objs += ashmem.o ashmem_exports.o

obj-$(CONFIG_SAMSUNG_SM7325) += ioncompat/

obj-$(CONFIG_SAMSUNG_SM7325) += samsung_freecess.o
samsung_freecess-y := freecess_core.o freecess_pkg.o freecess_hooks.o freecess_refreeze.o
CFLAGS_freecess_hooks.o += -I$(srctree)/drivers/android
