// SPDX-License-Identifier: GPL-2.0+
/*
 * Goodix GT827 touchscreen driver (mainline port)
 *
 * Piranha Business II Tab / Softwinners "crane" — Allwinner A10
 *
 * Actual controller: Goodix GT827 (confirmed on 2026-08-20; not GT811).
 * Mainline'daki goodix.c GT9xx ailesini destekler; GT827 FARKLI bir protokol
 * uses a different protocol (2-byte register address, 114-byte config blob,
 * different data layout), so it requires a separate driver.
 *
 * Protocol reference: allwinner-zh/linux-3.4-sunxi drivers/input/touchscreen/gt82x.c
 * Config blob: extracted from the working device module
 *              /system/vendor/modules/gt811_ts-827-fz.ko (see gt827_cfg.h).
 *
 * Modernization: earlysuspend -> dev_pm_ops, removed init-input.h,
 * platform data -> Device Tree, single-touch -> MT-B (slot) protocol.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#include "gt827_cfg.h"

static char *config_firmware = "auto";
module_param(config_firmware, charp, 0644);
MODULE_PARM_DESC(config_firmware, "GT827 config blob in /lib/firmware");

#define GT827_MAX_CONTACTS	5

/* Usable raw vertical calibration range for the Piranha panel. */
#define GT827_RAW_Y_MIN		80
#define GT827_RAW_Y_MAX		600

/* register adresleri (big-endian, 2 byte) */
#define GT827_REG_DATA		0x0f40	/* vendor GT82x: touch data register */
#define GT827_REG_VERSION	0x0f7d	/* chip ID/version (gt82x.c: read_chip_value={0x0f,0x7d}) */
#define GT827_REG_END		0x8000	/* vendor i2c_end_cmd */

/* packet layout: 2 status bytes + 5*contact bytes + 1 checksum */
#define GT827_HEAD_LEN		4	/* adres echo(2) + finger(1) + key(1) */
#define GT827_CONTACT_SIZE	5	/* x_h x_l y_h y_l w */

/* finger byte bitleri */
#define GT827_STAT_READY	0x80
#define GT827_STAT_MASK		0xc0

/* Known GT827-family chip IDs (gt82x.c chip_id_value[]). */
static const u8 gt827_chip_ids[] = { 0x13, 0x27, 0x28 };



struct gt827_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct gpio_desc *gpiod_rst;
	struct regulator *vcc;
	u16 abs_x_max;
	u16 abs_y_max;
	u8 chip_id;
	u8 cfg[GT827_CFG_LEN];
};

/*
 * The controller uses a 2-byte big-endian register address.
 * Read: write [addr_h addr_l], then read the data in one i2c_transfer.
 */
static int gt827_read_reg(struct gt827_ts *ts, u16 reg, u8 *buf, int len)
{
	u8 addr[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[2] = {
		{ .addr = ts->client->addr, .flags = 0,
		  .len = sizeof(addr), .buf = addr },
		{ .addr = ts->client->addr, .flags = I2C_M_RD,
		  .len = len, .buf = buf },
	};
	int ret;

	ret = i2c_transfer(ts->client->adapter, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	return 0;
}

/* Write: the first 2 bytes of the blob are the register address (0x0F80). */
static int gt827_write_raw(struct gt827_ts *ts, const u8 *data, int len)
{
	struct i2c_msg msg = {
		.addr = ts->client->addr, .flags = 0,
		.len = len, .buf = (u8 *)data,
	};
	int ret;

	ret = i2c_transfer(ts->client->adapter, &msg, 1);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;
	return 0;
}

/*
 * Okuma sonu komutu. gt82x.c i2c_end_cmd(): sadece 2 bayt
 * (register address 0x8000) with no data byte.
 */
static int gt827_end_cmd(struct gt827_ts *ts)
{
	u8 cmd[2] = { GT827_REG_END >> 8, GT827_REG_END & 0xff };

	return gt827_write_raw(ts, cmd, sizeof(cmd));
}

static void gt827_reset(struct gt827_ts *ts)
{
	if (!ts->gpiod_rst)
		return;

	/* Same as the vendor driver: LOW -> delay -> HIGH (wakeup/reset). */
	gpiod_set_value_cansleep(ts->gpiod_rst, 0);
	msleep(20);
	gpiod_set_value_cansleep(ts->gpiod_rst, 1);
	msleep(100);
}

static int gt827_check_chip(struct gt827_ts *ts)
{
	u8 id;
	int ret, i;

	/*
	 * gt82x.c: read_chip_value[3] = {0x0f,0x7d,0} -> i2c_read_bytes(...,3)
	 * This is 2 address bytes plus 1 data byte; the ID is read_chip_value[2].
	 */
	ret = gt827_read_reg(ts, GT827_REG_VERSION, &id, 1);
	if (ret) {
		dev_err(&ts->client->dev, "failed to read chip ID: %d\n", ret);
		return ret;
	}
	gt827_end_cmd(ts);

	dev_info(&ts->client->dev, "GT827 chip id: 0x%02x\n", id);
	ts->chip_id = id;

	for (i = 0; i < ARRAY_SIZE(gt827_chip_ids); i++)
		if (id == gt827_chip_ids[i])
			return 0;

	/*
	 * Warn about unknown IDs but continue: other revisions may use the same
	 * protocol, and the Android driver confirms this panel's compatibility.
	 */
	dev_warn(&ts->client->dev,
			 "unknown chip ID 0x%02x, continuing anyway\n", id);
	return 0;
}

static int gt827_load_cfg(struct gt827_ts *ts, const char *name)
{
	const struct firmware *fw;
	int ret;

	memcpy(ts->cfg, gt827_cfg_800x480, GT827_CFG_LEN);
	ret = request_firmware(&fw, name, &ts->client->dev);
	if (!ret) {
		if (fw->size != GT827_CFG_LEN) {
			dev_err(&ts->client->dev,
				"config %s: wrong size %zu (expected %d)\n",
				name, fw->size, GT827_CFG_LEN);
			release_firmware(fw);
			return -EINVAL;
		}
		memcpy(ts->cfg, fw->data, GT827_CFG_LEN);
		release_firmware(fw);
		dev_info(&ts->client->dev, "using config %s\n", name);
	} else {
		dev_warn(&ts->client->dev,
			 "config %s unavailable (%d), using built-in A\n",
			 name, ret);
	}
	return 0;
}

static int gt827_send_cfg(struct gt827_ts *ts)
{
	int ret, i, mismatch = 0;
	u8 readback[GT827_CFG_LEN];

	ret = gt827_write_raw(ts, ts->cfg, GT827_CFG_LEN);
	if (ret) {
	dev_err(&ts->client->dev, "failed to write config: %d\n", ret);
		return ret;
	}

	/* gt82x.c goodix_init_panel() order: end_cmd, 10ms, 100ms. */
	gt827_end_cmd(ts);
	msleep(10);
	msleep(100);

	/* Vendor driver reads the config back; verify the controller accepted it. */
	ret = gt827_read_reg(ts, GT827_CFG_REG_H << 8 | GT827_CFG_REG_L,
			     readback, GT827_CFG_LEN - 2);
	if (!ret) {
		for (i = 0; i < GT827_CFG_LEN - 2; i++)
			if (readback[i] != ts->cfg[i + 2]) {
				mismatch++;
				if (mismatch == 1)
					dev_info(&ts->client->dev,
						 "config mismatch at %d: wrote %02x read %02x\n",
						 i + 2, ts->cfg[i + 2], readback[i]);
			}
		gt827_end_cmd(ts);
		if (mismatch)
			dev_info(&ts->client->dev,
				 "config readback mismatches: %d\n", mismatch);
	}
	return 0;
}

static void gt827_report(struct gt827_ts *ts, const u8 *coor, u8 finger)
{
	int i, pos = 0;

	for (i = 0; i < GT827_MAX_CONTACTS; i++) {
		bool down = finger & BIT(i);
		int x, y, w;

		input_mt_slot(ts->input, i);

		if (!down) {
			input_mt_report_slot_inactive(ts->input);
			continue;
		}

		x = (coor[pos] << 8) | coor[pos + 1];
		y = (coor[pos + 2] << 8) | coor[pos + 3];
		w = coor[pos + 4];
		pos += GT827_CONTACT_SIZE;

		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		/*
		 * The panel has crossed axes. Its raw vertical coordinate is roughly
		 * 80..600 due to panel calibration; map it to the full screen range.
		 */
		input_report_abs(ts->input, ABS_MT_POSITION_X,
				 clamp_t(int, y, 0, ts->abs_x_max));
		input_report_abs(ts->input, ABS_MT_POSITION_Y,
				 clamp_t(int,
					 (x - GT827_RAW_Y_MIN) * ts->abs_y_max /
					 (GT827_RAW_Y_MAX - GT827_RAW_Y_MIN),
					 0, ts->abs_y_max));
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, w);
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static irqreturn_t gt827_irq(int irq, void *dev_id)
{
	struct gt827_ts *ts = dev_id;
	u8 buf[GT827_HEAD_LEN + GT827_CONTACT_SIZE * GT827_MAX_CONTACTS + 1];
	u8 finger, touch_num, checksum = 0;
	const u8 *coor;
	int i, ret;

	/* The Android vendor driver reads a complete 30-byte frame per IRQ. */
	ret = gt827_read_reg(ts, GT827_REG_DATA, buf, sizeof(buf));
	if (ret)
		goto out;

	finger = buf[0];
	dev_info_ratelimited(&ts->client->dev, "touch packet 0f40: %*ph\n",
		GT827_HEAD_LEN + GT827_CONTACT_SIZE * GT827_MAX_CONTACTS + 1,
		buf);
	if ((finger & GT827_STAT_MASK) != GT827_STAT_READY) {
		/* Data is not ready — exit quietly. */
		dev_info_ratelimited(&ts->client->dev,
				    "touch data not ready: 0x%02x\n", finger);
		goto out;
	}

	/* Vendor gt82x.c: key low nibble 0x0f requests a config reload. */
	if ((buf[1] & 0x0f) == 0x0f) {
		dev_info_ratelimited(&ts->client->dev,
				    "controller requested config reload\n");
		gt827_send_cfg(ts);
		goto out;
	}

	touch_num = hweight8(finger & GENMASK(GT827_MAX_CONTACTS - 1, 0));
	dev_info_ratelimited(&ts->client->dev,
			    "touch status=%02x key=%02x contacts=%u checksum=%02x expected=%02x\n",
			    finger, buf[1], touch_num,
			    buf[2 + GT827_CONTACT_SIZE * touch_num],
			    ({ u8 sum = 0; int j; for (j = 0; j < GT827_CONTACT_SIZE * touch_num; j++) sum += buf[2 + j]; sum; }));

	if (touch_num > GT827_MAX_CONTACTS)
		goto out;

	coor = &buf[2];

	if (touch_num) {
		for (i = 0; i < GT827_CONTACT_SIZE * touch_num; i++)
			checksum += coor[i];

		if (checksum != coor[GT827_CONTACT_SIZE * touch_num]) {
			dev_dbg(&ts->client->dev, "checksum error\n");
			goto out;
		}
	}

	gt827_report(ts, coor, finger);

out:
	gt827_end_cmd(ts);
	return IRQ_HANDLED;
}

static int gt827_input_init(struct gt827_ts *ts)
{
	struct input_dev *input;
	int ret;

	input = devm_input_allocate_device(&ts->client->dev);
	if (!input)
		return -ENOMEM;

	ts->input = input;
	input->name = "Goodix GT827 Touchscreen";
	input->phys = "input/ts";
	input->id.bustype = BUS_I2C;
	input->id.vendor  = 0x0416;	/* Goodix */
	input->id.product = 0x0827;
	input->id.version = 0x0100;

	input_set_abs_params(input, ABS_MT_POSITION_X, 0, ts->abs_x_max, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, ts->abs_y_max, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	/* Do not apply the legacy Android swap/invert Device Tree flags. */

	ret = input_mt_init_slots(input, GT827_MAX_CONTACTS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	return input_register_device(input);
}

static int gt827_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gt827_ts *ts;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENXIO;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	i2c_set_clientdata(client, ts);
	/* Defaults come from the blob and may be overridden by Device Tree. */
	ts->abs_x_max = 800;
	ts->abs_y_max = 480;
	device_property_read_u32(dev, "touchscreen-size-x", (u32 *)&ts->abs_x_max);
	device_property_read_u32(dev, "touchscreen-size-y", (u32 *)&ts->abs_y_max);

	ts->vcc = devm_regulator_get_optional(dev, "vcc");
	if (IS_ERR(ts->vcc)) {
		if (PTR_ERR(ts->vcc) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(ts->vcc),
					     "failed to get vcc\n");
		ts->vcc = NULL;
	}
	if (ts->vcc) {
		ret = regulator_enable(ts->vcc);
		if (ret)
			return dev_err_probe(dev, ret, "failed to enable vcc\n");
	}

	ts->gpiod_rst = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->gpiod_rst))
		return dev_err_probe(dev, PTR_ERR(ts->gpiod_rst),
				     "failed to get reset GPIO\n");

	gt827_reset(ts);

	ret = gt827_check_chip(ts);
	if (ret)
		return dev_err_probe(dev, ret, "GT827 not found\n");

	if (!strcmp(config_firmware, "auto")) {
		u8 variant;
		char name[32];

		ret = gt827_read_reg(ts, 0x0ff5, &variant, 1);
		gt827_end_cmd(ts);
		if (ret) {
			dev_warn(dev, "failed to read panel variant, using A\n");
			ret = gt827_load_cfg(ts, "gt827-cfg-A.bin");
		} else {
			variant &= 0x03;
			/* Android vendor mapping: 0=B, 1=C, 2=A. */
			if (variant == 0)
				strscpy(name, "gt827-cfg-B.bin", sizeof(name));
			else if (variant == 1)
				strscpy(name, "gt827-cfg-C.bin", sizeof(name));
			else
				strscpy(name, "gt827-cfg-A.bin", sizeof(name));
			dev_info(dev, "panel register 0x0ff5=0x%02x, selected %s\n",
				 variant, name);
			ret = gt827_load_cfg(ts, name);
		}
	} else {
		ret = gt827_load_cfg(ts, config_firmware);
	}
	if (ret)
		return ret;

	ret = gt827_send_cfg(ts);
	if (ret)
		return ret;

	ret = gt827_input_init(ts);
	if (ret)
		return dev_err_probe(dev, ret, "input registration failed\n");

	ret = devm_request_threaded_irq(dev, client->irq, NULL, gt827_irq,
					IRQF_ONESHOT, client->name, ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ %d\n", client->irq);

	dev_info(dev, "GT827 ready: %ux%u, IRQ %d\n",
		 ts->abs_x_max, ts->abs_y_max, client->irq);
	return 0;
}

static void gt827_remove(struct i2c_client *client)
{
	struct gt827_ts *ts = i2c_get_clientdata(client);

	if (ts->vcc)
		regulator_disable(ts->vcc);
}

static int gt827_suspend(struct device *dev)
{
	struct gt827_ts *ts = i2c_get_clientdata(to_i2c_client(dev));

	disable_irq(ts->client->irq);
	return 0;
}

static int gt827_resume(struct device *dev)
{
	struct gt827_ts *ts = i2c_get_clientdata(to_i2c_client(dev));

	gt827_reset(ts);
	gt827_send_cfg(ts);
	enable_irq(ts->client->irq);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(gt827_pm_ops, gt827_suspend, gt827_resume);

static const struct i2c_device_id gt827_id[] = {
	{ "gt827", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gt827_id);

static const struct of_device_id gt827_of_match[] = {
	{ .compatible = "goodix,gt827" },
	{ }
};
MODULE_DEVICE_TABLE(of, gt827_of_match);

static struct i2c_driver gt827_driver = {
	.probe    = gt827_probe,
	.remove   = gt827_remove,
	.id_table = gt827_id,
	.driver = {
		.name = "gt827",
		.of_match_table = gt827_of_match,
		.pm = pm_sleep_ptr(&gt827_pm_ops),
	},
};
module_i2c_driver(gt827_driver);

MODULE_DESCRIPTION("Goodix GT827 touchscreen driver");
MODULE_LICENSE("GPL");
