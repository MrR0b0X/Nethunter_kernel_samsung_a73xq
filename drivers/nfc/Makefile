# SPDX-License-Identifier: GPL-2.0
#
# Makefile for nfc devices
#

obj-$(CONFIG_NFC_FDP)		+= fdp/
obj-$(CONFIG_NFC_PN544)		+= pn544/
obj-$(CONFIG_NFC_MICROREAD)	+= microread/
obj-$(CONFIG_NFC_PN533)		+= pn533/
obj-$(CONFIG_NFC_MEI_PHY)	+= mei_phy.o
obj-$(CONFIG_NFC_SIM)		+= nfcsim.o
obj-$(CONFIG_NFC_PORT100)	+= port100.o
obj-$(CONFIG_NFC_MRVL)		+= nfcmrvl/
obj-$(CONFIG_NFC_TRF7970A)	+= trf7970a.o
obj-$(CONFIG_NFC_ST21NFCA)  	+= st21nfca/
obj-$(CONFIG_NFC_ST_NCI)	+= st-nci/
obj-$(CONFIG_NFC_NXP_NCI)	+= nxp-nci/
obj-$(CONFIG_NFC_S3FWRN5)	+= s3fwrn5/
obj-$(CONFIG_NFC_ST95HF)	+= st95hf/
obj-$(CONFIG_NFC_VIRTUAL_NCI)	+= virtual_ncidev.o



ifeq ($(CONFIG_SAMSUNG_SM7325),y)
ccflags-y += -DCONFIG_SAMSUNG_NFC=1 -DCONFIG_SEC_NFC_LOGGER=1 -DCONFIG_SEC_NFC_WAKELOCK_METHOD=0
ccflags-y += -Wno-missing-prototypes -Wno-unused-function -Wno-unused-variable
obj-y += nfc_logger/nfc_logger.o
ifeq ($(CONFIG_MACH_A73XQ),y)
ccflags-y += -DCONFIG_NFC_PN547=1 -DCONFIG_NFC_FEATURE_SN100U=1
obj-y += pn547.o cold_reset.o
CFLAGS_pn547.o += -Wno-format
CFLAGS_cold_reset.o += -Wno-format
CFLAGS_nfc_logger/nfc_logger.o += -Wno-format
else
ccflags-y += -DCONFIG_SEC_NFC=1 -DCONFIG_SEC_NFC_DUPLICATED_IRQ_WQ_QC=1
obj-y += sec_nfc.o
endif
endif
