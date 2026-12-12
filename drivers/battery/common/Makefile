obj-$(CONFIG_DIRECT_CHARGING)		+= sec-direct-charger.o
sec-direct-charger-$(CONFIG_DIRECT_CHARGING)	+= sb_pass_through.o sec_direct_charger.o

ccflags-y := -Wformat

obj-$(CONFIG_SEC_PD)				+= sec_pd.o
obj-$(CONFIG_BATTERY_SAMSUNG)		+= sb_wireless.o

obj-$(CONFIG_BATTERY_SAMSUNG)	+= sec-battery.o
sec-battery-$(CONFIG_ENG_BATTERY_CONCEPT) += sb_checklist_app.o
sec-battery-$(CONFIG_BATTERY_SAMSUNG)		+= sec_charging_modprobe.o sec_battery.o sec_battery_vote.o sec_battery_thermal.o sec_battery_sysfs.o sec_battery_dt.o sec_battery_ttf.o sec_adc.o sec_cisd.o sb_full_soc.o
sec-battery-$(CONFIG_STEP_CHARGING)		+= sec_step_charging.o
sec-battery-$(CONFIG_WIRELESS_AUTH)		+= sec_battery_misc.o
sec-battery-$(CONFIG_WIRELESS_CHARGING)	+= sec_battery_wc.o
sec-battery-$(CONFIG_WIRELESS_TX_MODE)	+= sb_tx.o
sec-battery-$(CONFIG_BATTERY_LOGGING)	+= battery_logger.o sb_batt_dump.o

obj-$(CONFIG_UPDATE_BATTERY_DATA)	+= sec_battery_data.o

ifeq ($(CONFIG_SEC_KUNIT), y)
ifeq ($(CONFIG_BATTERY_SAMSUNG), m)
obj-m				+= kunit_test/sec_battery_test.o
GCOV_PROFILE_sec_battery.o := y
obj-m				+= kunit_test/sec_battery_thermal_test.o
GCOV_PROFILE_sec_battery_thermal.o := y
obj-m				+= kunit_test/sec_battery_vote_test.o
GCOV_PROFILE_sec_battery_vote.o := y
obj-m				+= kunit_test/sec_adc_test.o
GCOV_PROFILE_sec_adc.o := y
obj-m				+= kunit_test/sec_battery_sysfs_test.o
GCOV_PROFILE_sec_battery_sysfs.o := y
obj-m				+= kunit_test/sec_battery_ttf_test.o
GCOV_PROFILE_sec_battery_ttf.o := y
obj-m				+= kunit_test/sec_battery_dt_test.o
GCOV_PROFILE_sec_battery_dt.o := y
obj-m				+= kunit_test/sec_cisd_test.o
GCOV_PROFILE_sec_cisd.o := y
ifneq ($(CONFIG_WIRELESS_CHARGING), n)
obj-m				+= kunit_test/sec_battery_wc_test.o
GCOV_PROFILE_sec_battery_wc.o := y
endif
ifneq ($(CONFIG_STEP_CHARGING), n)
obj-m				+= kunit_test/sec_step_charging_test.o
GCOV_PROFILE_sec_step_charging.o := y
endif
ifneq ($(CONFIG_WIRELESS_AUTH), n)
obj-m				+= kunit_test/sec_battery_misc_test.o
GCOV_PROFILE_sec_battery_misc.o := y
endif
endif
obj-$(CONFIG_SEC_PD)		+= kunit_test/sec_pd_test.o
GCOV_PROFILE_sec_pd.o := y
ifeq ($(CONFIG_UML), y)
sec-battery-$(CONFIG_BATTERY_SAMSUNG)	+= kunit_test/uml_dummy.o
sec-battery-$(CONFIG_BATTERY_SAMSUNG)	+= kunit_test/sec_battery_thermal_test.o
endif
endif
ccflags-y := -Wformat

ifeq ($(CONFIG_SAMSUNG_SM5714),y)
ccflags-y += -DCONFIG_LEDS_SM5714=1 -DCONFIG_REGULATOR_S2MPB03=1 -DCONFIG_BATTERY_SAMSUNG=1 -DCONFIG_SB_CORE=1 -DCONFIG_SEC_PD=1 -DCONFIG_MFD_SM5714=1 -DCONFIG_CHARGER_SM5714=1 -DCONFIG_FUELGAUGE_SM5714=1 -DCONFIG_MUIC_SM5714=1 -DCONFIG_MUIC_NOTIFIER=1 -DCONFIG_VBUS_NOTIFIER=1 -DCONFIG_PDIC_NOTIFIER=1 -DCONFIG_MUIC_SUPPORT_PDIC=1 -DCONFIG_PDIC_SM5714=1 -DCONFIG_USB_TYPEC_MANAGER_NOTIFIER=1 -DCONFIG_IF_CB_MANAGER=1 -DCONFIG_USB_NOTIFY_LAYER=1 -DCONFIG_USB_NOTIFIER=1 -DCONFIG_DIRECT_CHARGING=1 -DCONFIG_CHARGER_PCA9468=1 -DCONFIG_BATTERY_GKI=1 -DCONFIG_SB_PQUEUE=1 -DCONFIG_SB_NOTIFY=1 -DCONFIG_SB_SYSFS=1 -DCONFIG_SB_VOTE=1 -DCONFIG_STEP_CHARGING=1 -DCONFIG_AFC_CHARGER=1 -DCONFIG_AFC_CHARGER_MODE=1 -DCONFIG_MUIC_HV=1 -DCONFIG_MUIC_BCD_RESCAN=1 -DCONFIG_HICCUP_CHARGER=1 -DCONFIG_SM5714_WATER_DETECTION_ENABLE=1 -DCONFIG_SM5714_SUPPORT_SBU=1 -DCONFIG_SM5714_FACTORY_MODE=1 -DCONFIG_DISABLE_LOCKSCREEN_USB_RESTRICTION=1 -DCONFIG_DRV_SAMSUNG=1 -DCONFIG_ANDROID_SWITCH=1 -DCONFIG_SWITCH=1 -DCONFIG_SEND_PDMSG_IN_PPS_REQUEST_WORK=1 -DCONFIG_USB_HW_PARAM=1 -DCONFIG_PDIC_USE_MODULE_PARAM=1 -DCONFIG_USB_HOST_NOTIFY=1 -DCONFIG_USB_NOTIFY_PROC_LOG=1 -DCONFIG_USB_EXTERNAL_NOTIFY=1 -DCONFIG_SUPPORT_USB_TYPEC_OPS=1 -DCONFIG_USB_AUDIO_ENHANCED_DETECT_TIME=1 -I$(srctree)/include -I$(srctree)/include -I$(srctree)/drivers/battery/common -I$(srctree)/drivers/battery/charger/sm5714_charger -I$(srctree)/drivers/battery/fuelgauge/sm5714_fuelgauge -I$(srctree)/include -Wformat -I$(srctree)/drivers/usb/notify -I$(srctree)/include -I$(srctree)/drivers/battery/charger/pca9468_charger
endif
obj-$(CONFIG_SAMSUNG_SM5714) += sec_pd.o
obj-$(CONFIG_SAMSUNG_SM5714) += sec-battery.o
sec-battery-y := sec_charging_modprobe.o sec_battery.o sec_battery_vote.o sec_battery_thermal.o sec_battery_sysfs.o sec_battery_dt.o sec_battery_ttf.o sec_adc.o sec_cisd.o sb_full_soc.o sec_step_charging.o sb_oneui_attrs.o
obj-$(CONFIG_SAMSUNG_SM5714) += sec-direct-charger.o
sec-direct-charger-y := sb_pass_through.o sec_direct_charger.o
