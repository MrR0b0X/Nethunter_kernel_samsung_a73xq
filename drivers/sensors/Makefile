# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMSUNG_SM7325) += sec_thermistor/

ifeq ($(CONFIG_SAMSUNG_SM7325),y)
ccflags-y += -I$(src) -DCONFIG_MUIC_NOTIFIER=1 -DCONFIG_PDIC_NOTIFIER=1 -DCONFIG_USB_TYPEC_MANAGER_NOTIFIER=1
ccflags-y += -Wno-missing-prototypes -Wno-unused-function
obj-$(CONFIG_MACH_A73XQ) += sx938x.o
obj-$(CONFIG_MACH_A52SXQ) += sx9360.o
obj-$(CONFIG_MACH_M52XQ) += a96t3x6.o a96t3x6_sub.o
endif
