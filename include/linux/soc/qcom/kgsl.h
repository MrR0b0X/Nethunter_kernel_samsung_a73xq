/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SOC_QCOM_KGSL_H
#define _LINUX_SOC_QCOM_KGSL_H

#include <linux/of.h>

#define QCOM_KGSL_GPU_COMPATIBLE	"qcom,adreno-635.0"
#define QCOM_KGSL_GMU_COMPATIBLE	"qcom,adreno-gmu-635.0"

static inline bool qcom_kgsl_enabled_for_board(void)
{
	static const char * const boards[] = {
		"samsung,a52sxq", "samsung,a73xq", "samsung,m52xq", NULL
	};
	struct device_node *gpu __free(device_node) = NULL;
	struct device_node *gmu __free(device_node) = NULL;

	if (!IS_ENABLED(CONFIG_QCOM_KGSL) || !of_machine_compatible_match(boards))
		return false;

	gpu = of_find_compatible_node(NULL, NULL, QCOM_KGSL_GPU_COMPATIBLE);
	if (!of_device_is_available(gpu))
		return false;

	gmu = of_parse_phandle(gpu, "qcom,gmu", 0);
	return of_device_is_available(gmu) &&
	       of_device_is_compatible(gmu, QCOM_KGSL_GMU_COMPATIBLE);
}

static inline bool qcom_kgsl_handles_gpu(const struct device_node *node)
{
	return qcom_kgsl_enabled_for_board() &&
	       of_device_is_compatible(node, QCOM_KGSL_GPU_COMPATIBLE);
}

#endif
