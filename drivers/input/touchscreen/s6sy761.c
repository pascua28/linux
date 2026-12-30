// SPDX-License-Identifier: GPL-2.0
// Samsung S6SY761 Touchscreen device driver
//
// Copyright (c) 2017 Samsung Electronics Co., Ltd.
// Copyright (c) 2017 Andi Shyti <andi@etezian.org>

#include <linux/firmware.h>
#include <linux/property.h>
#include <linux/unaligned.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/timekeeping.h>

/* commands */
#define S6SY761_SENSE_ON		0x10
#define S6SY761_SENSE_OFF		0x11
#define S6SY761_TOUCH_FUNCTION		0x30 /* R/W for get/set */
#define S6SY761_FIRMWARE_INTEGRITY	0x21
#define S6SY761_PANEL_INFO		0x23
#define S6SY761_DEVICE_ID		0x52
#define S6SY761_BOOT_STATUS		0x55
#define S6SY761_READ_ONE_EVENT		0x60
#define S6SY761_READ_ALL_EVENT		0x61
#define S6SY761_CLEAR_EVENT_STACK	0x62
#define S6SY761_APPLICATION_MODE	0xe4
#define S6SY761_SW_RESET		0x12
#define S6SY761_ENTER_FW_MODE		0x57
#define S6SY761_READ_IMG_VERSION	0xa5
#define S6SY761_READ_TS_STATUS		0xaf
#define S6SY761_FLASH_READ_ADDR		0xd0
#define S6SY761_FLASH_READ_SIZE		0xd1
#define S6SY761_FLASH_READ_DATA		0xd2
#define S6SY761_FLASH_ERASE		0xd8
#define S6SY761_FLASH_WRITE		0xd9
#define S6SY761_FLASH_PADDING		0xda

#define S6SY761_FW_HEADER_SIGN		0x53494654 /* 'TFIS' */
#define S6SY761_FW_CHUNK_SIGN		0x53434654 /* 'TFCS' */
#define S6SY761_FW_PAGE_SIZE		512
#define S6SY761_FW_VERIFY_CHUNK		1024
#define S6SY761_FW_WRITE_CHUNK		256
#define S6SY761_TS_MODE_FLASH		4

#define S6SY761_FW_RETRY_DEADLINE_MS	8000

static int s6sy761_lcd_id = -EINVAL;
static int s6sy761_parse_lcd_id(char *val)
{
	int ret = kstrtouint(val, 0, &s6sy761_lcd_id);

	if (ret) {
		s6sy761_lcd_id = -EINVAL;
		pr_warn("s6sy761: ignoring invalid lcd_id '%s'\n", val);
	}
	return ret;
}
early_param("lcd_id", s6sy761_parse_lcd_id);

/* events */
#define S6SY761_EVENT_INFO		0x02
#define S6SY761_EVENT_VENDOR_INFO	0x07

/* info */
#define S6SY761_INFO_BOOT_COMPLETE	0x00

/* firmware status */
#define S6SY761_FW_OK			0x80

/*
 * the functionalities are put as a reference
 * as in the device I am using none of them
 * works therefore not used in this driver yet.
 */
/* touchscreen functionalities */
#define S6SY761_MASK_TOUCH		BIT(0)
#define S6SY761_MASK_HOVER		BIT(1)
#define S6SY761_MASK_COVER		BIT(2)
#define S6SY761_MASK_GLOVE		BIT(3)
#define S6SY761_MASK_STYLUS		BIT(4)
#define S6SY761_MASK_PALM		BIT(5)
#define S6SY761_MASK_WET		BIT(6)
#define S6SY761_MASK_PROXIMITY		BIT(7)

/* boot status (BS) */
#define S6SY761_BS_BOOT_LOADER		0x10
#define S6SY761_BS_APPLICATION		0x20

/* event id */
#define S6SY761_EVENT_ID_COORDINATE	0x00
#define S6SY761_EVENT_ID_STATUS		0x01

/* event register masks */
#define S6SY761_MASK_TOUCH_STATE	0xc0 /* byte 0 */
#define S6SY761_MASK_TID		0x3c
#define S6SY761_MASK_EID		0x03
#define S6SY761_MASK_X			0xf0 /* byte 3 */
#define S6SY761_MASK_Y			0x0f
#define S6SY761_MASK_Z			0x3f /* byte 6 */
#define S6SY761_MASK_LEFT_EVENTS	0x1f /* byte 7, bits 0-4 (Samsung sec_ts) */
#define S6SY761_MASK_TOUCH_TYPE		0xc0 /* MSB in byte 6, LSB in byte 7 */

/* event touch state values */
#define S6SY761_TS_NONE			0x00
#define S6SY761_TS_PRESS		0x01
#define S6SY761_TS_MOVE			0x02
#define S6SY761_TS_RELEASE		0x03

#define S6SY761_TOUCHTYPE_NORMAL	0
#define S6SY761_TOUCHTYPE_PALM		5

/* application modes */
#define S6SY761_APP_NORMAL		0x0
#define S6SY761_APP_LOW_POWER		0x1
#define S6SY761_APP_TEST		0x2
#define S6SY761_APP_FLASH		0x3
#define S6SY761_APP_SLEEP		0x4

#define S6SY761_EVENT_SIZE		16 /* Samsung sec_ts stride */
#define S6SY761_EVENT_COUNT		32
#define S6SY761_DEVID_SIZE		3
#define S6SY761_PANEL_ID_SIZE		11
#define S6SY761_TS_STATUS_SIZE		5
#define S6SY761_MAX_FINGERS		10

#define S6SY761_DEV_NAME	"s6sy761"

enum s6sy761_regulators {
	S6SY761_REGULATOR_VDD,
	S6SY761_REGULATOR_AVDD,
};

struct s6sy761_data {
	struct i2c_client *client;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	struct mutex lock;
	struct regulator_bulk_data regulators[2];
	struct regulator *vdd;
	struct input_dev *input;
	struct touchscreen_properties prop;
	bool irq_requested;
	bool powered;
	u32 sense_gen;

	u8 data[S6SY761_EVENT_SIZE * S6SY761_EVENT_COUNT];

	u16 devid;
	u8 tx_channel;
	const char *fw_name;
	u8 boot_ver[3];
};

static int s6sy761_write_once(struct s6sy761_data *sdata,
			      const u8 *buf, int len)
{
	int ret;

	mutex_lock(&sdata->lock);
	if (!sdata->powered) {
		mutex_unlock(&sdata->lock);
		return -EIO;
	}
	ret = i2c_master_send(sdata->client, buf, len);
	mutex_unlock(&sdata->lock);
	return ret == len ? 0 : (ret < 0 ? ret : -EIO);
}

/* Bulk I2C helpers for the fw path */
static int s6sy761_write_burst(struct s6sy761_data *sdata,
			       const u8 *buf, int len)
{
	int ret = -EIO, i;

	for (i = 0; i < 3; i++) {
		ret = s6sy761_write_once(sdata, buf, len);
		if (!ret || i == 2)
			return ret;
		usleep_range(1000, 1000);
	}
	return ret;
}

static int s6sy761_read_reg(struct s6sy761_data *sdata, u8 reg,
			    u8 *buf, int len)
{
	struct i2c_msg msgs[2] = {
		{ .addr = sdata->client->addr, .flags = 0,
		  .len = 1, .buf = &reg },
		{ .addr = sdata->client->addr, .flags = I2C_M_RD,
		  .len = len, .buf = buf },
	};
	int ret = -EIO, i;

	mutex_lock(&sdata->lock);
	for (i = 0; i < 3; i++) {
		if (!sdata->powered) {
			mutex_unlock(&sdata->lock);
			return -EIO;
		}
		ret = i2c_transfer(sdata->client->adapter, msgs, 2);
		if (ret == 2) {
			mutex_unlock(&sdata->lock);
			return 0;
		}
		if (i < 2) {
			mutex_unlock(&sdata->lock);
			usleep_range(1000, 1000);
			mutex_lock(&sdata->lock);
		}
	}
	mutex_unlock(&sdata->lock);
	return ret < 0 ? ret : -EIO;
}

/*
 * We can't simply use i2c_smbus_read_i2c_block_data because we
 * need to read more than 255 bytes
 */
static int s6sy761_read_events(struct s6sy761_data *sdata, u16 n_events)
{
	u8 cmd = S6SY761_READ_ALL_EVENT;
	struct i2c_msg msgs[2] = {
		{
			.addr	= sdata->client->addr,
			.len	= 1,
			.buf	= &cmd,
		},
		{
			.addr	= sdata->client->addr,
			.flags	= I2C_M_RD,
			.len	= (n_events * S6SY761_EVENT_SIZE),
			.buf	= sdata->data + S6SY761_EVENT_SIZE,
		},
	};
	int ret = -EIO, i;

	mutex_lock(&sdata->lock);
	for (i = 0; i < 3; i++) {
		if (!sdata->powered) {
			mutex_unlock(&sdata->lock);
			return -EIO;
		}
		ret = i2c_transfer(sdata->client->adapter, msgs, ARRAY_SIZE(msgs));
		if (ret == ARRAY_SIZE(msgs)) {
			mutex_unlock(&sdata->lock);
			return 0;
		}
		if (i < 2) {
			mutex_unlock(&sdata->lock);
			usleep_range(1000, 1000);
			mutex_lock(&sdata->lock);
		}
	}
	mutex_unlock(&sdata->lock);
	return ret < 0 ? ret : -EIO;
}

static void s6sy761_report_coordinates(struct s6sy761_data *sdata,
				       u8 *event, u8 tid)
{
	u8 major = event[4];
	u8 minor = event[5];
	u8 z = event[6] & S6SY761_MASK_Z;
	u16 x = (event[1] << 4) | ((event[3] & S6SY761_MASK_X) >> 4);
	u16 y = (event[2] << 4) | (event[3] & S6SY761_MASK_Y);

	input_mt_slot(sdata->input, tid);

	input_mt_report_slot_state(sdata->input, MT_TOOL_FINGER, true);
	input_report_abs(sdata->input, ABS_MT_POSITION_X, x);
	input_report_abs(sdata->input, ABS_MT_POSITION_Y, y);
	input_report_abs(sdata->input, ABS_MT_TOUCH_MAJOR, major);
	input_report_abs(sdata->input, ABS_MT_TOUCH_MINOR, minor);
	input_report_abs(sdata->input, ABS_MT_PRESSURE, z);

	input_sync(sdata->input);
}

static void s6sy761_report_release(struct s6sy761_data *sdata,
				   u8 *event, u8 tid)
{
	input_mt_slot(sdata->input, tid);
	input_mt_report_slot_state(sdata->input, MT_TOOL_FINGER, false);

	input_sync(sdata->input);
}

static void s6sy761_handle_coordinates(struct s6sy761_data *sdata, u8 *event)
{
	u8 tid;
	u8 touch_state;
	u8 touch_type;

	if (unlikely(!(event[0] & S6SY761_MASK_TID)))
		return;

	tid = ((event[0] & S6SY761_MASK_TID) >> 2) - 1;
	if (tid >= S6SY761_MAX_FINGERS)
		return;
	touch_state = (event[0] & S6SY761_MASK_TOUCH_STATE) >> 6;
	touch_type = (((event[6] & S6SY761_MASK_TOUCH_TYPE) >> 6) << 2) |
		     ((event[7] & S6SY761_MASK_TOUCH_TYPE) >> 6);

	switch (touch_state) {

	case S6SY761_TS_NONE:
		break;
	case S6SY761_TS_RELEASE:
		s6sy761_report_release(sdata, event, tid);
		break;
	case S6SY761_TS_PRESS:
	case S6SY761_TS_MOVE:
		if (touch_type == S6SY761_TOUCHTYPE_PALM)
			s6sy761_report_release(sdata, event, tid);
		else
			s6sy761_report_coordinates(sdata, event, tid);
		break;
	}
}

static void s6sy761_handle_events(struct s6sy761_data *sdata, u8 n_events)
{
	int i;

	for (i = 0; i < n_events; i++) {
		u8 *event = &sdata->data[i * S6SY761_EVENT_SIZE];
		u8 event_id = event[0] & S6SY761_MASK_EID;

		/* Skip empty padding event.
		 */
		if (!event[0])
			continue;

		switch (event_id) {

		case S6SY761_EVENT_ID_COORDINATE:
			s6sy761_handle_coordinates(sdata, event);
			break;

		case S6SY761_EVENT_ID_STATUS:
			break;

		default:
			break;
		}
	}
}

static void s6sy761_release_all(struct s6sy761_data *sdata)
{
	int tid;

	for (tid = 0; tid < sdata->tx_channel; tid++) {
		input_mt_slot(sdata->input, tid);
		input_mt_report_slot_state(sdata->input, MT_TOOL_FINGER, false);
		input_sync(sdata->input);
	}
}

static void s6sy761_clear_and_release(struct s6sy761_data *sdata)
{
	int ret;

	u8 cmd = S6SY761_CLEAR_EVENT_STACK;

	ret = s6sy761_write_burst(sdata, &cmd, sizeof(cmd));
	if (ret)
		dev_err(&sdata->client->dev, "failed to clear event stack\n");

	s6sy761_release_all(sdata);
}

static irqreturn_t s6sy761_irq_handler(int irq, void *dev)
{
	struct s6sy761_data *sdata = dev;
	int ret;
	u8 n_events;

	if (sdata->irq_gpio &&
	    gpiod_get_value_cansleep(sdata->irq_gpio) == 1)
		return IRQ_HANDLED;

	ret = s6sy761_read_reg(sdata, S6SY761_READ_ONE_EVENT,
			       sdata->data, S6SY761_EVENT_SIZE);
	if (ret < 0) {
		dev_err(&sdata->client->dev, "failed to read events\n");
		return IRQ_HANDLED;
	}

	if (!sdata->data[0])
		return IRQ_HANDLED;

	if ((sdata->data[0] & S6SY761_MASK_EID) == 0x03) {
		dev_err(&sdata->client->dev, "invalid event, clearing stack\n");
		s6sy761_clear_and_release(sdata);
		return IRQ_HANDLED;
	}

	n_events = sdata->data[7] & S6SY761_MASK_LEFT_EVENTS;
	if (unlikely(n_events > S6SY761_EVENT_COUNT - 2)) {
		dev_err(&sdata->client->dev, "event buffer overflow\n");
		s6sy761_clear_and_release(sdata);
		return IRQ_HANDLED;
	}

	if (n_events) {
		ret = s6sy761_read_events(sdata, n_events);
		if (ret < 0) {
			dev_err(&sdata->client->dev, "failed to read events\n");
			return IRQ_HANDLED;
		}
	}

	s6sy761_handle_events(sdata, n_events +  1);

	return IRQ_HANDLED;
}

static int s6sy761_input_open(struct input_dev *dev)
{
	struct s6sy761_data *sdata = input_get_drvdata(dev);

	u8 cmd = S6SY761_SENSE_ON;
	int ret;

	ret = s6sy761_write_burst(sdata, &cmd, sizeof(cmd));
	if (!ret)
		sdata->sense_gen++;
	return ret;
}

static void s6sy761_input_close(struct input_dev *dev)
{
	struct s6sy761_data *sdata = input_get_drvdata(dev);
	int ret;

	u8 cmd = S6SY761_SENSE_OFF;

	ret = s6sy761_write_burst(sdata, &cmd, sizeof(cmd));
	if (ret)
		dev_err(&sdata->client->dev, "failed to turn off sensing\n");
	else
		sdata->sense_gen++;
}

static ssize_t s6sy761_sysfs_devid(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	return sprintf(buf, "%#x\n", sdata->devid);
}

static DEVICE_ATTR(devid, 0444, s6sy761_sysfs_devid, NULL);

static struct attribute *s6sy761_sysfs_attrs[] = {
	&dev_attr_devid.attr,
	NULL
};
ATTRIBUTE_GROUPS(s6sy761_sysfs);

static void s6sy761_ktime_msleep(unsigned int ms)
{
	u64 deadline, now, remain_us;

	deadline = ktime_get_mono_fast_ns() + (u64)ms * NSEC_PER_MSEC;
	now = ktime_get_mono_fast_ns();
	while ((s64)(deadline - now) > 0) {
		remain_us = DIV_ROUND_UP(deadline - now, NSEC_PER_USEC);
		usleep_range(min_t(u64, remain_us, 10000),
			     min_t(u64, remain_us, 10000));
		now = ktime_get_mono_fast_ns();
	}
}

static int s6sy761_wait_boot_ready(struct s6sy761_data *sdata)
{
	u8 buffer[S6SY761_EVENT_SIZE] = { 0 };
	u8 event;
	int retry;
	int errors = 0;
	int ret;

	/* Samsung sec_ts_wait_for_ready: poll, hard-fail on timeout. */
	for (retry = 0; retry <= 100; retry++) {
		if (sdata->irq_gpio &&
		    gpiod_get_value_cansleep(sdata->irq_gpio) == 1) {
			s6sy761_ktime_msleep(20);
			continue;
		}
		ret = s6sy761_read_reg(sdata, S6SY761_READ_ONE_EVENT,
				       buffer, S6SY761_EVENT_SIZE);
		if (ret < 0) {
			if (++errors >= 3)
				return ret;
			s6sy761_ktime_msleep(20);
			continue;
		}
		errors = 0;
		event = (buffer[0] >> 2) & 0xf;
		if ((event == S6SY761_EVENT_INFO ||
		     event == S6SY761_EVENT_VENDOR_INFO) &&
		    buffer[1] == S6SY761_INFO_BOOT_COMPLETE)
			return 0;
		s6sy761_ktime_msleep(20);
	}

	return -ETIMEDOUT;
}

static int s6sy761_power_on_raw(struct s6sy761_data *sdata)
{
	u64 deadline, now, remain_us;
	int ret;

	regulator_force_disable(sdata->regulators[S6SY761_REGULATOR_AVDD].consumer);
	s6sy761_ktime_msleep(4);
	if (sdata->vdd)
		regulator_force_disable(sdata->vdd);
	s6sy761_ktime_msleep(10);

	/* dvdd first, when DT provides it. */
	if (sdata->vdd) {
		ret = regulator_enable(sdata->vdd);
		if (ret)
			return ret;
		s6sy761_ktime_msleep(1);
	}

	ret = regulator_bulk_enable(1,
				    &sdata->regulators[S6SY761_REGULATOR_AVDD]);
	if (ret) {
		if (sdata->vdd)
			regulator_disable(sdata->vdd);
		return ret;
	}

	sdata->powered = true;

	/* Stock powers the IC through a reset pulse on the shared
	 * touch-reset net.
	 */
	if (sdata->reset_gpio) {
		gpiod_set_value_cansleep(sdata->reset_gpio, 0);
		s6sy761_ktime_msleep(10);
		gpiod_set_value_cansleep(sdata->reset_gpio, 1);
	}

	deadline = ktime_get_mono_fast_ns() + 140ULL * NSEC_PER_MSEC;
	now = ktime_get_mono_fast_ns();
	while ((s64)(deadline - now) > 0) {
		remain_us = DIV_ROUND_UP(deadline - now, NSEC_PER_USEC);
		usleep_range(min_t(u64, remain_us, 10000),
			     min_t(u64, remain_us, 10000));
		now = ktime_get_mono_fast_ns();
	}

	return 0;
}

static int s6sy761_power_on(struct s6sy761_data *sdata)
{
	int ret;

	ret = s6sy761_power_on_raw(sdata);
	if (ret)
		return ret;

	ret = s6sy761_wait_boot_ready(sdata);
	if (ret)
		return ret;

	u8 boot;

	ret = s6sy761_read_reg(sdata, S6SY761_BOOT_STATUS, &boot, 1);
	if (ret < 0)
		return ret;

	/* for some reasons the device might be stuck in the bootloader */
	if (boot != S6SY761_BS_APPLICATION)
		return -ENODEV;

	/* enable touch functionality */
	u8 buf[3] = { S6SY761_TOUCH_FUNCTION, S6SY761_MASK_TOUCH | S6SY761_MASK_PALM | S6SY761_MASK_WET, 0 };
	ret = s6sy761_write_burst(sdata, buf, sizeof(buf));
	if (ret)
		return ret;

	return 0;
}

static int s6sy761_enter_fw_mode(struct s6sy761_data *sdata)
{
	u8 cmd[3] = { S6SY761_ENTER_FW_MODE, 0x55, 0xAC };
	int ret;

	ret = s6sy761_write_burst(sdata, cmd, sizeof(cmd));
	if (ret)
		return ret;
	s6sy761_ktime_msleep(20);

	u8 boot;

	ret = s6sy761_read_reg(sdata, S6SY761_BOOT_STATUS, &boot, 1);
	if (ret)
		return ret;
	if (boot != S6SY761_BS_BOOT_LOADER)
		return -EIO;
	s6sy761_ktime_msleep(10);

	return s6sy761_read_reg(sdata, S6SY761_DEVICE_ID, sdata->boot_ver, 3);
}

static noinline_for_stack int s6sy761_flash_chunk(struct s6sy761_data *sdata,
			       u32 addr, u32 size, const u8 *data, int retry)
{
	u8 page_buf[S6SY761_FW_PAGE_SIZE];
	u8 burst[6];
	u32 page_start = addr / S6SY761_FW_PAGE_SIZE;
	u32 page_num = DIV_ROUND_UP(size, S6SY761_FW_PAGE_SIZE);
	u32 p;
	int ret;

	/* Erase */
	burst[0] = S6SY761_FLASH_ERASE;
	put_unaligned_be16(page_start, &burst[1]);
	put_unaligned_be16(page_num, &burst[3]);
	burst[5] = burst[1] + burst[2] + burst[3] + burst[4];
	ret = s6sy761_write_burst(sdata, burst, 6);
	if (ret)
		return ret;
	s6sy761_ktime_msleep(page_num + 10);

	for (p = page_num; p > 0; p--) {
		u32 idx = p - 1;
		u32 copy = (idx == page_num - 1) ?
			(size % S6SY761_FW_PAGE_SIZE ? :
			 S6SY761_FW_PAGE_SIZE) : S6SY761_FW_PAGE_SIZE;
		int attempt, pass;

		memset(page_buf, 0, sizeof(page_buf));
		memcpy(page_buf, data + idx * S6SY761_FW_PAGE_SIZE, copy);

		for (pass = 0; pass < (retry ? 2 : 1); pass++) {
			if (sdata->boot_ver[0] == 0xB2) {
				u8 frame[1 + 2 + S6SY761_FW_PAGE_SIZE + 1];
				u32 sum = 0;
				int i;

				frame[0] = S6SY761_FLASH_WRITE;
				put_unaligned_be16(idx, &frame[1]);
				memcpy(&frame[3], page_buf, S6SY761_FW_PAGE_SIZE);
				for (i = 1; i < 3 + S6SY761_FW_PAGE_SIZE; i++)
					sum += frame[i];
				frame[3 + S6SY761_FW_PAGE_SIZE] = sum;
				ret = s6sy761_write_burst(sdata, frame, sizeof(frame));
				if (ret)
					return ret;
			} else {
				u8 payload[2 + S6SY761_FW_PAGE_SIZE + 1];
				u32 sum = 0;
				int i, off = 0, first = 1;

				put_unaligned_be16(idx, &payload[0]);
				memcpy(&payload[2], page_buf, S6SY761_FW_PAGE_SIZE);
				for (i = 0; i < 2 + S6SY761_FW_PAGE_SIZE; i++)
					sum += payload[i];
				payload[2 + S6SY761_FW_PAGE_SIZE] = sum;
				while (off < (int)sizeof(payload)) {
					u8 frame[1 + S6SY761_FW_WRITE_CHUNK];
					int chunk = min_t(int,
						S6SY761_FW_WRITE_CHUNK,
						(int)sizeof(payload) - off);

					frame[0] = first ? S6SY761_FLASH_WRITE :
							   S6SY761_FLASH_PADDING;
					memcpy(&frame[1], &payload[off], chunk);
					ret = s6sy761_write_burst(sdata, frame,
								  chunk + 1);
					if (ret)
						return ret;
					first = 0;
					off += chunk;
				}
			}
			if (retry && pass == 0)
				s6sy761_ktime_msleep(5);
			(void)attempt;
			usleep_range(5000, 5000);
		}
	}

	for (p = 0; p < size; p += S6SY761_FW_VERIFY_CHUNK) {
		u8 rbuf[S6SY761_FW_VERIFY_CHUNK];
		u32 len = min_t(u32, S6SY761_FW_VERIFY_CHUNK, size - p);
		int try;

		for (try = 0; try < 3; try++) {
			burst[0] = S6SY761_FLASH_READ_ADDR;
			put_unaligned_be32(addr + p, &burst[1]);
			ret = s6sy761_write_burst(sdata, burst, 5);
			if (ret)
				continue;
			udelay(10);
			burst[0] = S6SY761_FLASH_READ_SIZE;
			put_unaligned_be16(len, &burst[1]);
			ret = s6sy761_write_burst(sdata, burst, 3);
			if (ret)
				continue;
			udelay(10);
			ret = s6sy761_read_reg(sdata, S6SY761_FLASH_READ_DATA,
					       rbuf, len);
			if (!ret && !memcmp(rbuf, data + p, len))
				break;
		}
		if (try == 3)
			return -EIO;
	}

	return 0;
}

static noinline_for_stack int s6sy761_firmware_flash(struct s6sy761_data *sdata,
				  const u8 *fw, int fw_size, int retry)
{
	u32 num_chunk, off;
	int ret, i;

	ret = s6sy761_enter_fw_mode(sdata);
	if (ret)
		return ret;

	num_chunk = get_unaligned_le32(fw + 52);
	off = 64;
	for (i = 0; i < (int)num_chunk; i++) {
		u32 addr = get_unaligned_le32(fw + off + 4);
		u32 size = get_unaligned_le32(fw + off + 8);

		ret = s6sy761_flash_chunk(sdata, addr, size, fw + off + 16, retry);
		if (ret)
			return ret;
		off += 16 + size;
	}

	/* SW reset into application. */
	{
		u8 cmd = S6SY761_SW_RESET;

		ret = s6sy761_write_burst(sdata, &cmd, 1);
		if (ret)
			return ret;
	}
	s6sy761_ktime_msleep(100);

	ret = s6sy761_wait_boot_ready(sdata);
	if (ret)
		dev_warn(&sdata->client->dev,
			 "boot not ready after fw reset (%d), checking boot status\n", ret);

	u8 cmd = S6SY761_SENSE_ON;
	u8 boot;

	ret = s6sy761_write_burst(sdata, &cmd, sizeof(cmd));
	if (ret)
		return ret;

	ret = s6sy761_read_reg(sdata, S6SY761_BOOT_STATUS, &boot, 1);
	if (ret)
		return ret;
	if (boot != S6SY761_BS_APPLICATION)
		return -EIO;

	return 0;
}

static int s6sy761_fw_update(struct s6sy761_data *sdata, bool force)
{
	const struct firmware *fw;
	u32 total, num_chunk, off, i;
	bool need = false;
	int ret, attempt;
	u8 ic[4];

	if (!sdata->fw_name)
		return 0;

	dev_info(&sdata->client->dev, "initial firmware update %s\n",
		 sdata->fw_name);
	ret = request_firmware(&fw, sdata->fw_name, &sdata->client->dev);
	if (ret)
		return ret;
	dev_info(&sdata->client->dev, "request firmware done! size = %d\n",
		 (int)fw->size);

	num_chunk = 0;
	if (fw->size >= 64 &&
	    get_unaligned_le32(fw->data) == S6SY761_FW_HEADER_SIGN) {
		total = get_unaligned_le32(fw->data + 8);
		num_chunk = get_unaligned_le32(fw->data + 52);
		off = 64;
		if (total == fw->size && num_chunk <= 8) {
			for (i = 0; i < num_chunk; i++) {
				u32 size;

				if (off + 16 > fw->size ||
				    get_unaligned_le32(fw->data + off) !=
				    S6SY761_FW_CHUNK_SIGN)
					break;
				size = get_unaligned_le32(fw->data + off + 8);
				off += 16 + size;
			}
			if (i == num_chunk && off == fw->size)
				need = true;
		}
	}
	if (!need) {
		dev_err(&sdata->client->dev, "invalid fw header\n");
		release_firmware(fw);
		return -EINVAL;
	}

	u8 boot;

	ret = s6sy761_read_reg(sdata, S6SY761_BOOT_STATUS, &boot, 1);
	if (ret == 0 && boot == S6SY761_BS_BOOT_LOADER) {
		need = true;
	} else if (!ret) {
		ret = s6sy761_read_reg(sdata, S6SY761_READ_IMG_VERSION, ic, 4);
		if (ret) {
			release_firmware(fw);
			return ret;
		}
		need = memcmp(ic, fw->data + 16, 3) != 0 ||
		       ic[3] < fw->data[19];
	} else {
		release_firmware(fw);
		return ret;
	}

	if (!need && !force) {
		dev_info(&sdata->client->dev, "skip fw update\n");
		release_firmware(fw);
		return 0;
	}

	{
		ktime_t start = ktime_get();

		for (attempt = 0; attempt < 3; attempt++) {
			if (attempt) {
				s64 elapsed_ms = ktime_to_ms(ktime_sub(ktime_get(),
								      start));

				if (elapsed_ms > S6SY761_FW_RETRY_DEADLINE_MS &&
				    !s6sy761_read_reg(sdata, S6SY761_BOOT_STATUS,
						      &boot, 1) &&
				    boot == S6SY761_BS_APPLICATION) {
					u8 integrity;

					if (!s6sy761_read_reg(sdata,
							      S6SY761_FIRMWARE_INTEGRITY,
							      &integrity, 1) &&
					    (integrity & S6SY761_FW_OK)) {
						dev_warn(&sdata->client->dev,
							 "fw retry deadline (%lld ms), skipping attempt %d\n",
							 elapsed_ms, attempt);
						release_firmware(fw);
						return 0;
					}
				}
			}
			ret = s6sy761_firmware_flash(sdata, fw->data, fw->size,
						     attempt);
			if (!ret)
				break;
		}
	}
	release_firmware(fw);
	if (attempt == 3)
		return -EIO;

	dev_info(&sdata->client->dev, "fw update success\n");
	return 0;
}

static int s6sy761_hw_init(struct s6sy761_data *sdata,
			   unsigned int *max_x, unsigned int *max_y)
{
	u8 buffer[S6SY761_PANEL_ID_SIZE]; /* larger read size */
	u8 ts_status[4] = { 0 };
	u8 integrity = 0, boot = 0;
	bool valid = false, force;
	int ret;

	ret = s6sy761_power_on_raw(sdata);
	if (ret)
		return ret;

	ret = s6sy761_wait_boot_ready(sdata);
	if (ret)
		dev_warn(&sdata->client->dev,
			 "boot not ready (%d), continuing to fw check\n", ret);

	ret = s6sy761_read_reg(sdata, S6SY761_DEVICE_ID, buffer,
			       S6SY761_DEVID_SIZE);
	if (ret < 0)
		return ret;

	sdata->devid = get_unaligned_be16(buffer + 1);

	ret = s6sy761_read_reg(sdata, S6SY761_FIRMWARE_INTEGRITY,
			       &integrity, 1);
	if (ret)
		dev_warn(&sdata->client->dev, "integrity read err %d\n", ret);

	ret = s6sy761_read_reg(sdata, S6SY761_BOOT_STATUS, &boot, 1);
	if (ret)
		dev_warn(&sdata->client->dev, "boot status read err %d\n", ret);

	if (boot == S6SY761_BS_APPLICATION) {
		ret = s6sy761_read_reg(sdata, S6SY761_READ_TS_STATUS,
				       ts_status, 4);
		if (ret)
			dev_warn(&sdata->client->dev, "ts status read err %d\n", ret);
	}

	valid = (integrity & 0x80) != 0;
	force = !valid || (boot == S6SY761_BS_APPLICATION &&
			   ts_status[1] == S6SY761_TS_MODE_FLASH);

	ret = s6sy761_fw_update(sdata, force);
	if (ret && (!valid || boot != S6SY761_BS_APPLICATION))
		return ret;
	if (ret)
		dev_warn(&sdata->client->dev,
			 "fw update failed (%d) but IC healthy, continuing\n", ret);

	ret = s6sy761_read_reg(sdata, S6SY761_PANEL_INFO, buffer,
			       S6SY761_PANEL_ID_SIZE);
	if (ret < 0)
		return ret;

	*max_x = get_unaligned_be16(buffer);
	*max_y = get_unaligned_be16(buffer + 2);
	if (!*max_x || !*max_y)
		return -ENODEV;

	/* slots clamp to finger count; at least keep one */
	sdata->tx_channel = max_t(u8, min_t(u8, buffer[8],
					    S6SY761_MAX_FINGERS), 1);

	ret = s6sy761_read_reg(sdata, S6SY761_FIRMWARE_INTEGRITY,
			       &integrity, 1);
	if (ret < 0)
		return ret;
	else if (!(integrity & S6SY761_FW_OK))
		return -ENODEV;

	u8 buf[3] = { S6SY761_TOUCH_FUNCTION, S6SY761_MASK_TOUCH | S6SY761_MASK_PALM | S6SY761_MASK_WET, 0 };
	ret = s6sy761_write_burst(sdata, buf, sizeof(buf));
	if (ret)
		return ret;

	return 0;
}

static void s6sy761_power_off(void *data)
{
	struct s6sy761_data *sdata = data;

	if (sdata->irq_requested)
		disable_irq(sdata->client->irq);

	mutex_lock(&sdata->lock);
	sdata->powered = false;
	regulator_bulk_disable(1,
			       &sdata->regulators[S6SY761_REGULATOR_AVDD]);
	if (sdata->vdd)
		regulator_disable(sdata->vdd);
	mutex_unlock(&sdata->lock);
}

static int s6sy761_probe(struct i2c_client *client)
{
	struct s6sy761_data *sdata;
	unsigned int max_x, max_y;
	int err;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C |
						I2C_FUNC_SMBUS_BYTE_DATA |
						I2C_FUNC_SMBUS_I2C_BLOCK))
		return -ENODEV;

	sdata = devm_kzalloc(&client->dev, sizeof(*sdata), GFP_KERNEL);
	if (!sdata)
		return -ENOMEM;

	i2c_set_clientdata(client, sdata);
	sdata->client = client;
	mutex_init(&sdata->lock);

	sdata->regulators[S6SY761_REGULATOR_AVDD].supply = "avdd";
	err = devm_regulator_bulk_get(&client->dev, 1,
				      &sdata->regulators[S6SY761_REGULATOR_AVDD]);
	if (err)
		return err;

	sdata->vdd = devm_regulator_get_optional(&client->dev, "vdd");
	if (IS_ERR(sdata->vdd)) {
		if (PTR_ERR(sdata->vdd) != -ENODEV)
			return PTR_ERR(sdata->vdd);
		sdata->vdd = NULL;
	}

	sdata->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset",
						    GPIOD_OUT_HIGH);
	if (IS_ERR(sdata->reset_gpio)) {
		if (PTR_ERR(sdata->reset_gpio) == -EBUSY ||
		    PTR_ERR(sdata->reset_gpio) == -EINVAL) {
			dev_warn(&client->dev,
				 "reset GPIO busy, continuing without pulse\n");
			sdata->reset_gpio = NULL;
		} else {
			return PTR_ERR(sdata->reset_gpio);
		}
	}

	sdata->irq_gpio = devm_gpiod_get_optional(&client->dev, "interrupt",
						  GPIOD_IN);
	if (IS_ERR(sdata->irq_gpio))
		return PTR_ERR(sdata->irq_gpio);

	err = devm_add_action_or_reset(&client->dev, s6sy761_power_off, sdata);
	if (err)
		return err;

	{
		const char *names[2] = { NULL, NULL };
		int n;

		n = fwnode_property_read_string_array(dev_fwnode(&client->dev),
						      "firmware-name",
						      names, 2);
		if (n > 0) {
			u8 byte = (s6sy761_lcd_id >> 8) & 0xff;

			if (s6sy761_lcd_id == 0xffffff)
				dev_warn(&client->dev, "PBA lcd_id, skipping fw update\n");
			else if (byte == 0x00)
				sdata->fw_name = names[0];
			else if ((byte == 0x40 || byte == 0x80 || byte == 0x44) && n > 1)
				sdata->fw_name = names[1];
			else
				dev_warn(&client->dev, "unknown lcd byte 0x%02x, skipping fw update\n",
					 byte);
		}
	}

	err = s6sy761_hw_init(sdata, &max_x, &max_y);
	if (err)
		return err;

	sdata->input = devm_input_allocate_device(&client->dev);
	if (!sdata->input)
		return -ENOMEM;

	sdata->input->name = S6SY761_DEV_NAME;
	sdata->input->id.bustype = BUS_I2C;
	sdata->input->open = s6sy761_input_open;
	sdata->input->close = s6sy761_input_close;

	input_set_abs_params(sdata->input, ABS_MT_POSITION_X, 0, max_x, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_POSITION_Y, 0, max_y, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_PRESSURE, 0, 255, 0, 0);

	touchscreen_parse_properties(sdata->input, true, &sdata->prop);

	if (!input_abs_get_max(sdata->input, ABS_X) ||
	    !input_abs_get_max(sdata->input, ABS_Y)) {
		dev_warn(&client->dev, "the axis have not been set\n");
	}

	err = input_mt_init_slots(sdata->input, sdata->tx_channel,
				  INPUT_MT_DIRECT);
	if (err)
		return err;

	input_set_drvdata(sdata->input, sdata);

	err = input_register_device(sdata->input);
	if (err)
		return err;

	device_init_wakeup(&client->dev, true);

	err = devm_request_threaded_irq(&client->dev, client->irq, NULL,
					s6sy761_irq_handler,
					IRQF_TRIGGER_LOW | IRQF_ONESHOT,
					"s6sy761_irq", sdata);
	if (err)
		return err;
	sdata->irq_requested = true;

	pm_runtime_enable(&client->dev);

	return 0;
}

static void s6sy761_remove(struct i2c_client *client)
{
	pm_runtime_disable(&client->dev);
}

static int s6sy761_runtime_sense(struct device *dev, u8 mode)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);
	u8 cmd[2] = { S6SY761_APPLICATION_MODE, mode };
	int ret = -EIO, i;
	u32 gen;

	if (!sdata->input)
		return s6sy761_write_burst(sdata, cmd, sizeof(cmd));

	if (!mutex_trylock(&sdata->input->mutex))
		return -EAGAIN;
	gen = sdata->sense_gen;
	for (i = 0; i < 3; i++) {
		ret = s6sy761_write_once(sdata, cmd, sizeof(cmd));
		if (!ret) {
			sdata->sense_gen++;
			mutex_unlock(&sdata->input->mutex);
			return 0;
		}
		if (i == 2)
			break;
		mutex_unlock(&sdata->input->mutex);
		usleep_range(1000, 1000);
		if (!mutex_trylock(&sdata->input->mutex))
			return -EAGAIN;
		if (sdata->sense_gen != gen) {
			mutex_unlock(&sdata->input->mutex);
			return -EAGAIN;
		}
	}
	mutex_unlock(&sdata->input->mutex);
	return ret;
}

static int s6sy761_runtime_suspend(struct device *dev)
{
	return s6sy761_runtime_sense(dev, S6SY761_APP_SLEEP);
}

static int s6sy761_runtime_resume(struct device *dev)
{
	return s6sy761_runtime_sense(dev, S6SY761_APP_NORMAL);
}

static int s6sy761_suspend(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	if (device_may_wakeup(dev)) {
		enable_irq_wake(sdata->client->irq);
		disable_irq(sdata->client->irq);
		return 0;
	}

	s6sy761_power_off(sdata);

	return 0;
}

static int s6sy761_resume(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);
	int err;

	if (device_may_wakeup(dev))
		disable_irq_wake(sdata->client->irq);

	err = s6sy761_power_on(sdata);
	if (err) {
		s6sy761_release_all(sdata);
		enable_irq(sdata->client->irq);
		return err;
	}

	if (mutex_trylock(&sdata->input->mutex)) {
		s6sy761_release_all(sdata);

		if (!input_device_enabled(sdata->input)) {
			enable_irq(sdata->client->irq);
			mutex_unlock(&sdata->input->mutex);
			return 0;
		}

		u8 cmd = S6SY761_SENSE_ON;

		err = s6sy761_write_burst(sdata, &cmd, sizeof(cmd));
		if (!err)
			sdata->sense_gen++;
		enable_irq(sdata->client->irq);
		mutex_unlock(&sdata->input->mutex);
		return err;
	}

	s6sy761_release_all(sdata);
	enable_irq(sdata->client->irq);
	return 0;
}

static const struct dev_pm_ops s6sy761_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(s6sy761_suspend, s6sy761_resume)
	RUNTIME_PM_OPS(s6sy761_runtime_suspend, s6sy761_runtime_resume, NULL)
};

#ifdef CONFIG_OF
static const struct of_device_id s6sy761_of_match[] = {
	{ .compatible = "samsung,s6sy761", },
	{ .compatible = "sec,sec_ts", },
	{ },
};
MODULE_DEVICE_TABLE(of, s6sy761_of_match);
#endif

static const struct i2c_device_id s6sy761_id[] = {
	{ "s6sy761" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, s6sy761_id);

static struct i2c_driver s6sy761_driver = {
	.driver = {
		.name = S6SY761_DEV_NAME,
		.dev_groups = s6sy761_sysfs_groups,
		.of_match_table = of_match_ptr(s6sy761_of_match),
		.pm = pm_ptr(&s6sy761_pm_ops),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = s6sy761_probe,
	.remove = s6sy761_remove,
	.id_table = s6sy761_id,
};

module_i2c_driver(s6sy761_driver);

MODULE_FIRMWARE("tsp_sec/y771_a71.bin");
MODULE_FIRMWARE("tsp_sec/y771_a71_1l.bin");
MODULE_AUTHOR("Andi Shyti <andi.shyti@samsung.com>");
MODULE_DESCRIPTION("Samsung S6SY761 Touch Screen");
MODULE_LICENSE("GPL v2");
