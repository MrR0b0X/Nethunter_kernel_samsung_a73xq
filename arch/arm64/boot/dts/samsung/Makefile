# SPDX-License-Identifier: GPL-2.0

SEC_YUPIK_BASE_DTB := vendor/qcom/yupik.dtb
dtb-y += $(SEC_YUPIK_BASE_DTB)

# Keep the Samsung .dts names and validate each overlay against Yupik.
define sec_dtbo_build
$(foreach overlay,$(addprefix $(1)/,$(2)), \
	$(eval $(overlay:.dtbo=-dtbs) := $(SEC_YUPIK_BASE_DTB) $(overlay)) \
	$(eval dtb-y += $(overlay:.dtbo=.dtb)) \
	$(eval samsung-dtbo += $(overlay)))
endef

include $(src)/samsung/a52/a52sxq/Makefile
include $(src)/samsung/m52/m52xq/Makefile
include $(src)/samsung/a73/a73xq/Makefile

$(addprefix $(obj)/,$(samsung-dtbo)): $(obj)/%.dtbo: $(src)/%.dts $(objtree)/scripts/dtc/dtc FORCE
	$(call if_changed_dep,dtc)
