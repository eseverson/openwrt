// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * RTL838x LED engine outputs as GPIO lines.
 *
 * The LED engine shifts one bit per (port, LED index) out to the board's
 * serial LED chain. Boards hang non-port outputs, such as system LEDs or a
 * fan speed line, on the LED positions of switch ports that have no PHY.
 * This driver drives those positions in software mode.
 *
 * GPIO line N is LED N % 3 of switch port N / 3. Only the ports listed in
 * "realtek,ports" are valid; probe adds them to the LED chain. Requesting a
 * line switches that LED to software control, freeing it hands it back to
 * the hardware. The port LEDs of real switch ports belong to the DSA driver.
 */

#include <linux/bits.h>
#include <linux/gpio/driver.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define RTL838X_LED_P_EN_CTRL		0xa008
#define RTL838X_LED_SW_P_EN_CTRL(led)	(0xa010 + 4 * (led))
#define RTL838X_LED_SW_P_CTRL(port)	(0xa01c + 4 * (port))
#define   RTL838X_LED_SW_MODE(led)	(GENMASK(2, 0) << (3 * (led)))

#define RTL838X_LED_PORTS		28
#define RTL838X_LEDS_PER_PORT		3
#define RTL838X_LED_SW_OFF		0
#define RTL838X_LED_SW_ON		5	/* 1-4 are blink rates */

struct rtl838x_led_gpio {
	struct gpio_chip gc;
	struct regmap *map;
	u32 ports;
};

static void rtl838x_led_gpio_split(unsigned int offset, unsigned int *port,
				   unsigned int *led)
{
	*port = offset / RTL838X_LEDS_PER_PORT;
	*led = offset % RTL838X_LEDS_PER_PORT;
}

static int rtl838x_led_gpio_set(struct gpio_chip *gc, unsigned int offset,
				int value)
{
	struct rtl838x_led_gpio *ctrl = gpiochip_get_data(gc);
	unsigned int port, led;

	rtl838x_led_gpio_split(offset, &port, &led);

	return regmap_update_bits(ctrl->map, RTL838X_LED_SW_P_CTRL(port),
				  RTL838X_LED_SW_MODE(led),
				  (value ? RTL838X_LED_SW_ON : RTL838X_LED_SW_OFF)
				  << (3 * led));
}

static int rtl838x_led_gpio_get(struct gpio_chip *gc, unsigned int offset)
{
	struct rtl838x_led_gpio *ctrl = gpiochip_get_data(gc);
	unsigned int port, led;
	u32 val;
	int ret;

	rtl838x_led_gpio_split(offset, &port, &led);
	ret = regmap_read(ctrl->map, RTL838X_LED_SW_P_CTRL(port), &val);
	if (ret)
		return ret;

	return !!(val & RTL838X_LED_SW_MODE(led));
}

static int rtl838x_led_gpio_get_direction(struct gpio_chip *gc,
					  unsigned int offset)
{
	return GPIO_LINE_DIRECTION_OUT;
}

static int rtl838x_led_gpio_direction_output(struct gpio_chip *gc,
					     unsigned int offset, int value)
{
	return rtl838x_led_gpio_set(gc, offset, value);
}

static int rtl838x_led_gpio_sw_ctrl(struct gpio_chip *gc, unsigned int offset,
				    bool enable)
{
	struct rtl838x_led_gpio *ctrl = gpiochip_get_data(gc);
	unsigned int port, led;

	rtl838x_led_gpio_split(offset, &port, &led);

	return regmap_update_bits(ctrl->map, RTL838X_LED_SW_P_EN_CTRL(led),
				  BIT(port), enable ? BIT(port) : 0);
}

static int rtl838x_led_gpio_request(struct gpio_chip *gc, unsigned int offset)
{
	return rtl838x_led_gpio_sw_ctrl(gc, offset, true);
}

static void rtl838x_led_gpio_free(struct gpio_chip *gc, unsigned int offset)
{
	rtl838x_led_gpio_sw_ctrl(gc, offset, false);
}

static int rtl838x_led_gpio_init_valid_mask(struct gpio_chip *gc,
					    unsigned long *valid_mask,
					    unsigned int ngpios)
{
	struct rtl838x_led_gpio *ctrl = gpiochip_get_data(gc);

	bitmap_zero(valid_mask, ngpios);
	for (unsigned int port = 0; port < RTL838X_LED_PORTS; port++)
		if (ctrl->ports & BIT(port))
			bitmap_set(valid_mask, port * RTL838X_LEDS_PER_PORT,
				   RTL838X_LEDS_PER_PORT);

	return 0;
}

static int rtl838x_led_gpio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rtl838x_led_gpio *ctrl;
	int count, ret;

	ctrl = devm_kzalloc(dev, sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;

	ctrl->map = syscon_node_to_regmap(dev->of_node->parent);
	if (IS_ERR(ctrl->map))
		return dev_err_probe(dev, PTR_ERR(ctrl->map), "no switch regmap\n");

	count = of_property_count_u32_elems(dev->of_node, "realtek,ports");
	if (count <= 0)
		return dev_err_probe(dev, -EINVAL, "no realtek,ports\n");

	for (int i = 0; i < count; i++) {
		u32 port;

		ret = of_property_read_u32_index(dev->of_node, "realtek,ports",
						 i, &port);
		if (ret)
			return ret;
		if (port >= RTL838X_LED_PORTS)
			return dev_err_probe(dev, -EINVAL, "invalid port %u\n", port);
		ctrl->ports |= BIT(port);
	}

	/* put our ports in the LED chain; their LEDs stay as they are */
	ret = regmap_update_bits(ctrl->map, RTL838X_LED_P_EN_CTRL, ctrl->ports,
				 ctrl->ports);
	if (ret)
		return ret;

	ctrl->gc.label = dev_name(dev);
	ctrl->gc.parent = dev;
	ctrl->gc.owner = THIS_MODULE;
	ctrl->gc.base = -1;
	ctrl->gc.ngpio = RTL838X_LED_PORTS * RTL838X_LEDS_PER_PORT;
	ctrl->gc.can_sleep = true;
	ctrl->gc.init_valid_mask = rtl838x_led_gpio_init_valid_mask;
	ctrl->gc.request = rtl838x_led_gpio_request;
	ctrl->gc.free = rtl838x_led_gpio_free;
	ctrl->gc.get_direction = rtl838x_led_gpio_get_direction;
	ctrl->gc.direction_output = rtl838x_led_gpio_direction_output;
	ctrl->gc.get = rtl838x_led_gpio_get;
	ctrl->gc.set = rtl838x_led_gpio_set;

	return devm_gpiochip_add_data(dev, &ctrl->gc, ctrl);
}

static const struct of_device_id rtl838x_led_gpio_of_match[] = {
	{ .compatible = "realtek,rtl8380-led-gpio" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rtl838x_led_gpio_of_match);

static struct platform_driver rtl838x_led_gpio_driver = {
	.probe = rtl838x_led_gpio_probe,
	.driver = {
		.name = "rtl838x-led-gpio",
		.of_match_table = rtl838x_led_gpio_of_match,
	},
};
module_platform_driver(rtl838x_led_gpio_driver);

MODULE_DESCRIPTION("Realtek RTL838x LED engine outputs as GPIO");
MODULE_LICENSE("GPL");
