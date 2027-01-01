// SPDX-License-Identifier: GPL-2.0-only
/* Samsung SM7325 input booster profiles. */
#include <linux/input/input_booster.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

void ib_trigger(struct input_booster *ib, enum ib_type type)
{
	struct ib_profile *p = &ib->profiles[type];
	unsigned long flags;

	spin_lock_irqsave(&ib->lock, flags);
	p->head_end = jiffies + msecs_to_jiffies(p->head_ms);
	p->tail_end = p->head_end + msecs_to_jiffies(p->tail_ms);
	p->active = true;
	mod_delayed_work(system_highpri_wq, &ib->work, 0);
	spin_unlock_irqrestore(&ib->lock, flags);
}

/* Overlapping requests share the highest active floor on each resource. */
static void ib_update(struct work_struct *work)
{
	struct input_booster *ib = container_of(to_delayed_work(work),
						struct input_booster, work);
	unsigned long flags, now, delay = MAX_JIFFY_OFFSET;
	u32 cpu = 0, ddr = 0;
	int i;

	spin_lock_irqsave(&ib->lock, flags);
	now = jiffies;
	for (i = 0; i < IB_COUNT; i++) {
		struct ib_profile *p = &ib->profiles[i];
		unsigned long end;
		int phase;

		if (!p->active)
			continue;
		if (time_after_eq(now, p->tail_end)) {
			p->active = false;
			continue;
		}
		phase = time_after_eq(now, p->head_end);
		end = phase ? p->tail_end : p->head_end;
		delay = min(delay, end - now);
		cpu = max(cpu, p->cpu[phase]);
		ddr = max(ddr, p->ddr[phase]);
	}
	if (delay != MAX_JIFFY_OFFSET)
		mod_delayed_work(system_highpri_wq, &ib->work, delay);
	spin_unlock_irqrestore(&ib->lock, flags);

	ib_set_qos(ib, cpu, ddr);
}

static int ib_parse_profile(struct input_booster *ib, struct device_node *node)
{
	struct device_node *resources __free(device_node) = NULL;
	struct ib_profile *p;
	u32 type;

	if (of_property_read_u32(node, "input_booster,type", &type) ||
	    type >= IB_COUNT)
		return -EINVAL;
	p = &ib->profiles[type];
	if (of_property_read_u32(node, "input_booster,head_time", &p->head_ms) ||
	    of_property_read_u32(node, "input_booster,tail_time", &p->tail_ms))
		return -EINVAL;

	resources = of_get_child_by_name(node, "inputbooster,resource");
	if (!resources)
		return -EINVAL;

	for_each_child_of_node_scoped(resources, child) {
		const char *label;
		u32 *values;

		if (of_property_read_string(child, "resource,label", &label))
			return -EINVAL;
		if (!strcmp(label, "CPU"))
			values = p->cpu;
		else if (!strcmp(label, "DDR"))
			values = p->ddr;
		else
			continue;

		if (of_property_read_u32_array(child, "resource,value", values, 2))
			return -EINVAL;
	}
	return 0;
}

static int ib_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct input_booster *ib;
	int ret;

	ib = devm_kzalloc(dev, sizeof(*ib), GFP_KERNEL);
	if (!ib)
		return -ENOMEM;
	spin_lock_init(&ib->lock);
	INIT_DELAYED_WORK(&ib->work, ib_update);

	for_each_available_child_of_node_scoped(dev->of_node, node) {
		ret = ib_parse_profile(ib, node);
		if (ret)
			return dev_err_probe(dev, ret, "invalid profile %pOF\n", node);
	}

	ret = ib_init_qos(dev, ib);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, ib);
	return ib_register_handler(ib);
}

static void ib_remove(struct platform_device *pdev)
{
	struct input_booster *ib = platform_get_drvdata(pdev);

	input_unregister_handler(&ib->handler);
	cancel_delayed_work_sync(&ib->work);
	ib_set_qos(ib, 0, 0);
}

static const struct of_device_id ib_match[] = {
	{ .compatible = "input_booster" },
	{ }
};
MODULE_DEVICE_TABLE(of, ib_match);

static struct platform_driver ib_driver = {
	.probe = ib_probe,
	.remove = ib_remove,
	.driver = {
		.name = "sec_input_booster",
		.of_match_table = ib_match,
	},
};
module_platform_driver(ib_driver);
MODULE_LICENSE("GPL");
