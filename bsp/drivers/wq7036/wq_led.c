// SPDX-License-Identifier: GPL-2.0
/*
 * wq_led.c — WQ7036AX white LED via the leds class (/sys/class/leds/wq:white).
 *
 * Maps the standard leds API onto LED_CTL (0x10/0x01). Hardware quirks the
 * WQ firmware enforces (bench-verified 2026-10-24):
 *   - ON/OFF modes require brightness exactly 0/100 and zero timing fields
 *   - BLINK/BREATHE are autonomous on the WQ (repeat=0 means forever)
 *   - turning the LED off while the WQ record bridge captures returns
 *     STATE — surfaced to the caller as -EBUSY
 */

#include <linux/kernel.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/slab.h>

#include "wq7036.h"

#define WQ_LED_TARGET_WHITE	1
#define WQ_LED_MODE_OFF		0
#define WQ_LED_MODE_ON		1
#define WQ_LED_MODE_BLINK	2
#define WQ_LED_MODE_BREATHE	3
#define WQ_LED_MODE_FOLLOW_REC	4

struct wq_led {
	struct wq7036		*wq;
	struct led_classdev	cdev;
	u8			breathing;
};

static struct wq_led *to_wq_led(struct led_classdev *cdev)
{
	return container_of(cdev, struct wq_led, cdev);
}

/* mode select helper: ON/OFF need brightness {0,100} + zero timing */
static int wq_led_ctl(struct wq7036 *wq, u8 mode, u8 brightness,
		      u16 on_ms, u16 off_ms, u8 repeat)
{
	u8 pl[11] = {
		WQ_LED_TARGET_WHITE,
		mode,
		255, 255, 255,			/* white (monochrome hardware) */
		brightness,
		on_ms & 0xFF, on_ms >> 8,
		off_ms & 0xFF, off_ms >> 8,
		repeat,
	};
	u8 result;
	u16 body_len = 0;
	int ret;

	ret = wq_send_req_sync(wq, WQ_SVC_CTRL, WQ_CTRL_LED_CTL,
			       pl, sizeof(pl), &result, NULL, &body_len, 500);
	if (ret == -ETIMEDOUT)
		return ret;
	if (ret == -EIO) {
		/* STATE(0x05) = record-period lock */
		return result == WQ_ERR_STATE ? -EBUSY : -EIO;
	}
	return 0;
}

static int wq_led_set(struct led_classdev *cdev, enum led_brightness b)
{
	struct wq_led *led = to_wq_led(cdev);

	if (b == LED_OFF)
		return wq_led_ctl(led->wq, WQ_LED_MODE_OFF, 0, 0, 0, 0);
	return wq_led_ctl(led->wq, WQ_LED_MODE_ON, b > 100 ? 100 : (u8)b, 0, 0, 0);
}

/* hardware blink: the WQ cycles on_ms/off_ms by itself */
static int wq_led_blink_set(struct led_classdev *cdev,
			    unsigned long *delay_on, unsigned long *delay_off)
{
	struct wq_led *led = to_wq_led(cdev);
	u16 on = *delay_on ? *delay_on : 250;
	u16 off = *delay_off ? *delay_off : 250;

	if (on > 0xFFFF || off > 0xFFFF)
		return -EINVAL;

	*delay_on = on;
	*delay_off = off;
	return wq_led_ctl(led->wq, WQ_LED_MODE_BLINK, 100, on, off, 0);
}

/* ---- extra sysfs modes with no leds-class equivalent ---- */
static struct wq_led *wq_led_from_dev(struct device *dev)
{
	/* leds class sets drvdata to the led_classdev */
	return to_wq_led(dev_get_drvdata(dev));
}

static ssize_t breathe_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "%u\n", wq_led_from_dev(dev)->breathing);
}

static ssize_t breathe_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct wq_led *led = wq_led_from_dev(dev);
	unsigned int enable;
	int ret;

	if (kstrtouint(buf, 0, &enable))
		return -EINVAL;
	ret = enable ? wq_led_ctl(led->wq, WQ_LED_MODE_BREATHE, 100, 1000, 500, 0)
		     : wq_led_ctl(led->wq, WQ_LED_MODE_OFF, 0, 0, 0, 0);
	if (!ret)
		led->breathing = !!enable;
	return ret ? ret : count;
}

static ssize_t follow_record_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct wq_led *led = wq_led_from_dev(dev);
	unsigned int enable;
	int ret;

	if (kstrtouint(buf, 0, &enable))
		return -EINVAL;
	ret = enable ? wq_led_ctl(led->wq, WQ_LED_MODE_FOLLOW_REC, 100, 0, 0, 0)
		     : wq_led_ctl(led->wq, WQ_LED_MODE_OFF, 0, 0, 0, 0);
	return ret ? ret : count;
}

static DEVICE_ATTR_RW(breathe);
static DEVICE_ATTR_WO(follow_record);

int wq_led_init(struct wq7036 *wq)
{
	struct wq_led *led;
	int ret;

	led = devm_kzalloc(wq->dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;
	led->wq = wq;
	wq->led = led;

	led->cdev.name = "wq:white";
	led->cdev.brightness = LED_OFF;
	led->cdev.max_brightness = 100;
	led->cdev.brightness_set_blocking = wq_led_set;
	led->cdev.blink_set = wq_led_blink_set;

	ret = devm_led_classdev_register(wq->dev, &led->cdev);
	if (ret)
		return ret;

	ret = device_create_file(led->cdev.dev, &dev_attr_breathe);
	if (ret)
		dev_warn(wq->dev, "breathe attr failed: %d\n", ret);
	ret = device_create_file(led->cdev.dev, &dev_attr_follow_record);
	if (ret)
		dev_warn(wq->dev, "follow_record attr failed: %d\n", ret);
	return 0;
}
