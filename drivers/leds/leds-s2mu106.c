// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S2MU106 camera torch
 *
 * Register definitions and the GPIO enable sequence are based on Samsung's
 * downstream S2MU106 flash LED driver, copyright 2018 Samsung Electronics.
 */

#include <linux/bitfield.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/leds.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regmap.h>

#define S2MU106_CH1_TORCH_CURRENT	0x54
#define S2MU106_TORCH_CURRENT		GENMASK(4, 0)
#define S2MU106_FLED_CTRL0		0x5c
#define S2MU106_FLED_MODE		GENMASK(7, 6)
#define S2MU106_FLED_MODE_SYS		3
#define S2MU106_FLED_PRE_ENABLE		BIT(5)
#define S2MU106_FLED_CTRL1		0x5d
#define S2MU106_CH1_FLASH_ENABLE	GENMASK(5, 3)
#define S2MU106_CH1_TORCH_ENABLE		GENMASK(2, 0)
#define S2MU106_TORCH_ENABLE_GPIO2	2
#define S2MU106_TORCH_STEP_UA		10000
#define S2MU106_TORCH_MAX_UA		320000

struct s2mu106_torch {
	struct regmap *regmap;
	struct gpio_desc *torch_gpio;
	struct led_classdev led;
	struct mutex lock;
};

static int s2mu106_torch_off(struct s2mu106_torch *torch)
{
	int ret, ret_mode;

	gpiod_set_value_cansleep(torch->torch_gpio, 0);
	ret = regmap_clear_bits(torch->regmap, S2MU106_FLED_CTRL1,
				S2MU106_CH1_TORCH_ENABLE | S2MU106_CH1_FLASH_ENABLE);
	ret_mode = regmap_clear_bits(torch->regmap, S2MU106_FLED_CTRL0,
				     S2MU106_FLED_PRE_ENABLE | S2MU106_FLED_MODE);

	return ret ?: ret_mode;
}

static int s2mu106_torch_set(struct led_classdev *led, enum led_brightness brightness)
{
	struct s2mu106_torch *torch = container_of(led, struct s2mu106_torch, led);
	int ret;

	guard(mutex)(&torch->lock);
	if (!brightness)
		return s2mu106_torch_off(torch);

	ret = regmap_update_bits(torch->regmap, S2MU106_CH1_TORCH_CURRENT,
				 S2MU106_TORCH_CURRENT, brightness - 1);
	if (!ret)
		ret = regmap_update_bits(torch->regmap, S2MU106_FLED_CTRL0,
					 S2MU106_FLED_MODE | S2MU106_FLED_PRE_ENABLE,
					 FIELD_PREP(S2MU106_FLED_MODE, S2MU106_FLED_MODE_SYS) |
					 S2MU106_FLED_PRE_ENABLE);
	if (!ret)
		ret = regmap_update_bits(torch->regmap, S2MU106_FLED_CTRL1,
					 S2MU106_CH1_TORCH_ENABLE | S2MU106_CH1_FLASH_ENABLE,
					 S2MU106_TORCH_ENABLE_GPIO2);
	if (ret) {
		s2mu106_torch_off(torch);
		return ret;
	}

	gpiod_set_value_cansleep(torch->torch_gpio, 1);
	return 0;
}

static const struct regmap_config s2mu106_torch_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = S2MU106_FLED_CTRL1,
};

static int s2mu106_torch_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct led_init_data init = {};
	struct s2mu106_torch *torch;
	struct gpio_desc *flash_gpio;
	u32 max_ua;
	int ret;

	struct fwnode_handle *node __free(fwnode_handle) = device_get_named_child_node(dev, "led");
	if (!node)
		return -EINVAL;
	ret = fwnode_property_read_u32(node, "led-max-microamp", &max_ua);
	if (ret || max_ua < S2MU106_TORCH_STEP_UA || max_ua > S2MU106_TORCH_MAX_UA)
		return dev_err_probe(dev, ret ?: -EINVAL, "Invalid torch current limit\n");

	torch = devm_kzalloc(dev, sizeof(*torch), GFP_KERNEL);
	if (!torch)
		return -ENOMEM;
	ret = devm_mutex_init(dev, &torch->lock);
	if (ret)
		return ret;

	/* Keep the flash input inactive while this channel serves the torch. */
	flash_gpio = devm_fwnode_gpiod_get(dev, node, "flash", GPIOD_OUT_LOW, "flash-en");
	if (IS_ERR(flash_gpio))
		return dev_err_probe(dev, PTR_ERR(flash_gpio), "Failed to get flash enable GPIO\n");

	torch->torch_gpio = devm_fwnode_gpiod_get(dev, node, "torch", GPIOD_OUT_LOW, "torch-en");
	if (IS_ERR(torch->torch_gpio))
		return dev_err_probe(dev, PTR_ERR(torch->torch_gpio),
				     "Failed to get torch enable GPIO\n");

	torch->regmap = devm_regmap_init_i2c(client, &s2mu106_torch_regmap);
	if (IS_ERR(torch->regmap))
		return PTR_ERR(torch->regmap);
	ret = s2mu106_torch_off(torch);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to disable the torch\n");

	i2c_set_clientdata(client, torch);
	torch->led.flags = LED_CORE_SUSPENDRESUME;
	torch->led.max_brightness = max_ua / S2MU106_TORCH_STEP_UA;
	torch->led.brightness_set_blocking = s2mu106_torch_set;
	init.fwnode = node;
	init.devicename = "s2mu106";
	init.default_label = "torch";
	return devm_led_classdev_register_ext(dev, &torch->led, &init);
}

static void s2mu106_torch_shutdown(struct i2c_client *client)
{
	struct s2mu106_torch *torch = i2c_get_clientdata(client);

	guard(mutex)(&torch->lock);
	s2mu106_torch_off(torch);
}

static const struct of_device_id s2mu106_torch_of_match[] = {
	{ .compatible = "samsung,s2mu106-fled" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mu106_torch_of_match);

static struct i2c_driver s2mu106_torch_driver = {
	.driver = {
		.name = "s2mu106-torch",
		.of_match_table = s2mu106_torch_of_match,
	},
	.probe = s2mu106_torch_probe,
	.shutdown = s2mu106_torch_shutdown,
};
module_i2c_driver(s2mu106_torch_driver);

MODULE_DESCRIPTION("Samsung S2MU106 camera torch driver");
MODULE_LICENSE("GPL");
