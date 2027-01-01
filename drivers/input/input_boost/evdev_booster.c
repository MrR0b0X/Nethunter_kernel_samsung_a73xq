// SPDX-License-Identifier: GPL-2.0-only
/* Samsung input booster event mapping, adapted for the Linux input core. */
#include <linux/input/input_booster.h>
#include <linux/slab.h>

struct ib_handle {
	struct input_handle handle;
	unsigned int contacts;
};

static void ib_event(struct input_handle *handle, unsigned int type,
		     unsigned int code, int value)
{
	struct ib_handle *ctx = container_of(handle, struct ib_handle, handle);
	struct input_booster *ib = handle->handler->private;
	enum ib_type profile;

	if (type == EV_ABS && code == ABS_MT_TRACKING_ID) {
		if (value < 0) {
			if (!ctx->contacts)
				return;
			if (--ctx->contacts == 1)
				ib_contact(ib, IB_MULTI_TOUCH, false);
			else if (!ctx->contacts)
				ib_contact(ib, IB_TOUCH, false);
		} else if (++ctx->contacts == 1) {
			ib_contact(ib, IB_TOUCH, true);
		} else if (ctx->contacts == 2) {
			ib_contact(ib, IB_MULTI_TOUCH, true);
		}
		return;
	} else if (type == EV_REL && code == REL_WHEEL && value) {
		profile = IB_WHEEL;
	} else if (type == EV_KEY && value == 1) {
		switch (code) {
		case KEY_BACK:
		case KEY_HOMEPAGE:
			profile = IB_TOUCH_KEY;
			break;
		case KEY_POWER:
		case KEY_VOLUMEUP:
		case KEY_VOLUMEDOWN:
		case KEY_APPSELECT:
			profile = IB_KEY;
			break;
		case BTN_TOOL_PEN:
			profile = IB_HOVER;
			break;
		case BTN_TOUCH:
			if (test_bit(ABS_MT_TRACKING_ID, handle->dev->absbit))
				return;
			profile = test_bit(BTN_TOOL_PEN, handle->dev->keybit) ?
				  IB_PEN : IB_TOUCH;
			break;
		case BTN_LEFT:
		case BTN_RIGHT:
		case BTN_MIDDLE:
			profile = IB_MOUSE;
			break;
		default:
			if (code >= BTN_MISC || !test_bit(KEY_A, handle->dev->keybit))
				return;
			profile = IB_KEYBOARD;
		}
	} else {
		return;
	}

	ib_trigger(ib, profile);
}

static int ib_connect(struct input_handler *handler, struct input_dev *dev,
		      const struct input_device_id *id)
{
	struct ib_handle *ctx;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->handle.dev = dev;
	ctx->handle.name = handler->name;
	ctx->handle.handler = handler;
	ret = input_register_handle(&ctx->handle);
	if (ret)
		goto free;
	ret = input_open_device(&ctx->handle);
	if (!ret)
		return 0;

	input_unregister_handle(&ctx->handle);
free:
	kfree(ctx);
	return ret;
}

static void ib_disconnect(struct input_handle *handle)
{
	struct ib_handle *ctx = container_of(handle, struct ib_handle, handle);
	struct input_booster *ib = handle->handler->private;

	input_close_device(handle);
	input_unregister_handle(handle);
	if (ctx->contacts >= 2)
		ib_contact(ib, IB_MULTI_TOUCH, false);
	if (ctx->contacts)
		ib_contact(ib, IB_TOUCH, false);
	kfree(ctx);
}

static const struct input_device_id ib_ids[] = {
	{ .flags = INPUT_DEVICE_ID_MATCH_EVBIT, .evbit = { BIT_MASK(EV_KEY) } },
	{ .flags = INPUT_DEVICE_ID_MATCH_ABSBIT,
	  .absbit = { [BIT_WORD(ABS_MT_TRACKING_ID)] = BIT_MASK(ABS_MT_TRACKING_ID) } },
	{ }
};

int ib_register_handler(struct input_booster *ib)
{
	ib->handler = (struct input_handler) {
		.event = ib_event,
		.connect = ib_connect,
		.disconnect = ib_disconnect,
		.passive_observer = true,
		.name = "sec_input_booster",
		.id_table = ib_ids,
		.private = ib,
	};
	return input_register_handler(&ib->handler);
}
