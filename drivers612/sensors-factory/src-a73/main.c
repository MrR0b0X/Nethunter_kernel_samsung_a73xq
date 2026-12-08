// SPDX-License-Identifier: GPL-2.0
/*
 * a73xq 6.12: Samsung's adsp_factory (netlink protocol 23 for factory_ssc / the sensor HAL,
 * /sys/class/sensors) as ONE module for Galaxy A73 5G (ICM4X6XX accel/gyro, AK09918 mag,
 * STK3A9X light/prox).
 */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/printk.h>

#define A52_OBJS(X) X(sensors_core) X(adsp_factory) X(ssc_core) \
	X(icm4x6xx_accel) X(icm4x6xx_gyro) X(ak09918_mag) \
	X(stk3a9x_prox) X(stk3a9x_light)
#define DECL(n) int a52_init_##n(void);
A52_OBJS(DECL)

static int __init a73_adsp_factory_init(void)
{
	int ret;

	ret = a52_init_sensors_core();
	if (ret) {
		pr_err("adsp_factory: sensors_core init %d\n", ret);
		return ret;
	}
	ret = a52_init_adsp_factory();
	if (ret) {
		pr_err("adsp_factory: netlink init %d, sensor files not registered\n", ret);
		return 0;
	}
#define CALL(n) do { int r = a52_init_##n(); if (r) pr_err("adsp_factory: " #n " init %d\n", r); } while (0);
	CALL(ssc_core) CALL(icm4x6xx_accel) CALL(icm4x6xx_gyro) CALL(ak09918_mag) CALL(stk3a9x_prox) CALL(stk3a9x_light)
	pr_info("adsp_factory: a73xq 6.12 port loaded (netlink 23, class sensors, icm4x6xx/ak09918/stk3a9x)\n");
	return 0;
}
module_init(a73_adsp_factory_init);
MODULE_DESCRIPTION("Samsung adsp_factory for a73xq on 6.12");
MODULE_LICENSE("GPL");
