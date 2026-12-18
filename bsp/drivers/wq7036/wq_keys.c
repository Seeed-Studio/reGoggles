// SPDX-License-Identifier: GPL-2.0
/*
 * wq_keys.c — WQ7036AX keys: input device with V881-side press-pattern
 * judgment.
 *
 * The WQ reports only raw PRESS/RELEASE edges (KEY_EVENT 0x14/0x01; it
 * keeps 40 ms debounce and its own 2 s power decision for itself). Single
 * click, double click and long press are judged HERE, in the kernel, with
 * DT-tunable windows, and only the judged patterns reach evdev — raw
 * edges are deliberately not forwarded (double semantics confuse
 * consumers). If a future WQ firmware enables semantic mode (action 2/3/4
 * sent directly), those pass through unchanged.
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/timer.h>

#include "wq7036.h"

#define WQ_KEYS_MAX		3
#define WQ_KEY_ACTION_PRESS	0
#define WQ_KEY_ACTION_RELEASE	1

enum wq_key_state {
	WQ_KS_IDLE = 0,		/* not pressed */
	WQ_KS_DOWN,		/* pressed, outcome pending */
	WQ_KS_WAIT_DOUBLE,	/* released inside click window, hoping for 2nd */
	WQ_KS_LONG,		/* long press confirmed, waiting for release */
};

struct wq_key {
	struct input_dev	*idev;
	/* one key code per judged pattern: [0]=single [1]=double [2]=long */
	u32			codes[3];
	enum wq_key_state	state;
	struct timer_list	timer;
	unsigned long		press_jiffies;
	u8			clicks;		/* clicks inside the current burst */
	struct wq7036		*wq;
};

static struct wq_key wq_keys[WQ_KEYS_MAX];
static int wq_keys_count;
static atomic_t wq_keys_down_mask = ATOMIC_INIT(0);

static ssize_t keys_down_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	return sprintf(buf, "0x%x\n", (unsigned int)atomic_read(&wq_keys_down_mask));
}
static DEVICE_ATTR_RO(keys_down);

/* judgment windows (ms), DT-overridable */
static u32 click_max_ms = 300;
static u32 long_press_ms = 800;
static u32 double_gap_ms = 250;

/* one down/up pair of the PATTERN'S OWN code — applications switch on the
 * code, no sequence interpretation needed */
static void wq_key_report(struct wq_key *k, int pattern)
{
	if (k->codes[pattern] == KEY_RESERVED)
		return;
	dev_dbg(k->idev->dev.parent, "key report pattern=%d code=%u\n",
		pattern, k->codes[pattern]);
	input_report_key(k->idev, k->codes[pattern], 1);
	input_sync(k->idev);
	input_report_key(k->idev, k->codes[pattern], 0);
	input_sync(k->idev);
}

static void wq_key_timer(struct timer_list *t)
{
	struct wq_key *k = from_timer(k, t, timer);

	switch (k->state) {
	case WQ_KS_DOWN:
		/* held past long_press_ms with no release: long press */
		k->state = WQ_KS_LONG;
		if (k->codes[2] != KEY_RESERVED) {
			input_report_key(k->idev, k->codes[2], 1);
			input_sync(k->idev);
		}
		break;
	case WQ_KS_WAIT_DOUBLE:
		/* double window closed: report the judged pattern directly */
		wq_key_report(k, k->clicks >= 2 ? 1 : 0);
		k->state = WQ_KS_IDLE;
		k->clicks = 0;
		break;
	default:
		break;
	}
}

static void wq_keys_rx(struct wq7036 *wq, const struct wq_frame *f)
{
	u8 key_id, action;
	struct wq_key *k;

	/* KEY_EVENT payload: {event_seq, key_id, action, ts_ms:4, press_ms:2} */
	if (f->svc != WQ_SVC_EVENT || f->cmd != WQ_EVENT_KEY || f->plen < 7)
		return;

	key_id = f->payload[1];
	action = f->payload[2];
	dev_dbg(wq->dev, "KEY_EVENT key=%u action=%u (count=%d)\n",
		key_id, action, wq_keys_count);
	if (key_id >= wq_keys_count) {
		dev_info(wq->dev, "key %u out of range\n", key_id);
		return;
	}
	k = &wq_keys[key_id];

	switch (action) {
	case WQ_KEY_ACTION_PRESS:
		atomic_or(BIT(key_id), &wq_keys_down_mask);
		if (k->state == WQ_KS_WAIT_DOUBLE) {
			/* second press inside the window */
			k->clicks++;
			k->state = WQ_KS_DOWN;
			k->press_jiffies = jiffies;
			mod_timer(&k->timer,
				  jiffies + msecs_to_jiffies(long_press_ms));
		} else if (k->state == WQ_KS_IDLE) {
			k->state = WQ_KS_DOWN;
			k->clicks = 1;
			k->press_jiffies = jiffies;
			mod_timer(&k->timer,
				  jiffies + msecs_to_jiffies(long_press_ms));
		}
		break;
	case WQ_KEY_ACTION_RELEASE:
		atomic_andnot(BIT(key_id), &wq_keys_down_mask);
		if (k->state == WQ_KS_DOWN) {
			unsigned long held = jiffies - k->press_jiffies;

			if (held < msecs_to_jiffies(click_max_ms) &&
			    k->codes[1] != KEY_RESERVED) {
				/* quick release: single or double? */
				k->state = WQ_KS_WAIT_DOUBLE;
				mod_timer(&k->timer,
					  jiffies + msecs_to_jiffies(double_gap_ms));
			} else {
				/* single click (no double code, or held past click window) */
				wq_key_report(k, 0);
				k->state = WQ_KS_IDLE;
				k->clicks = 0;
			}
		} else if (k->state == WQ_KS_LONG) {
			if (k->codes[2] != KEY_RESERVED) {
				input_report_key(k->idev, k->codes[2], 0);
				input_sync(k->idev);
			}
			k->state = WQ_KS_IDLE;
			k->clicks = 0;
		}
		break;
	default:
		/* semantic actions (2=single, 3=double, 4=long) from a
		 * firmware with RG_KEY_SEMANTIC_ENABLE: forward as-is */
		if (action == 2)
			wq_key_report(k, 0);
		else if (action == 3)
			wq_key_report(k, 1);
		else if (action == 4)
			wq_key_report(k, 2);
		break;
	}
}

static struct wq_handler wq_keys_h = { .svc = WQ_SVC_EVENT, .rx = wq_keys_rx };

int wq_keys_init(struct wq7036 *wq)
{
	struct device_node *np = wq->dev->of_node;
	struct input_dev *idev;
	const u32 *codes;
	int ncodes, i, ret;

	/* key-codes = <s0 d0 l0  s1 d1 l1  s2 d2 l2>: single/double/long
	 * code per physical key. Defaults below when absent/short. */
	static const u32 def_codes[WQ_KEYS_MAX][3] = {
		{ KEY_POWER,      KEY_RESERVED, KEY_RESERVED },
		{ KEY_VOLUMEUP,   KEY_RESERVED, KEY_RESERVED },
		{ KEY_VOLUMEDOWN, KEY_RESERVED, KEY_RESERVED },
	};

	codes = of_get_property(np, "key-codes", &ncodes);
	ncodes = codes ? ncodes / sizeof(u32) : 0;
	ncodes = min(ncodes, (int)(WQ_KEYS_MAX * 3));
	wq_keys_count = max(ncodes / 3, 1);

	of_property_read_u32(np, "click-max-ms", &click_max_ms);
	of_property_read_u32(np, "long-press-ms", &long_press_ms);
	of_property_read_u32(np, "double-gap-ms", &double_gap_ms);

	/* one input DEVICE per physical key (key_id N -> inputN); each
	 * judged pattern reports its own key code on that key's node */
	for (i = 0; i < wq_keys_count; i++) {
		struct wq_key *k = &wq_keys[i];

		idev = devm_input_allocate_device(wq->dev);
		if (!idev)
			return -ENOMEM;
		k->idev = idev;
		k->wq = wq;
		k->state = WQ_KS_IDLE;
		k->clicks = 0;
		for (int j = 0; j < 3; j++) {
			int idx = i * 3 + j;

			k->codes[j] = (codes && idx < ncodes) ?
				be32_to_cpu(codes[idx]) : def_codes[i][j];
			input_set_capability(idev, EV_KEY, k->codes[j]);
		}
		timer_setup(&k->timer, wq_key_timer, 0);

		idev->name = "wq7036-keys";
		idev->phys = kasprintf(GFP_KERNEL, "wq7036/input%d", i);
		idev->dev.parent = wq->dev;
		ret = input_register_device(idev);
		if (ret)
			return ret;
	}

	if (device_create_file(wq->dev, &dev_attr_keys_down))
		dev_warn(wq->dev, "keys_down sysfs failed\n");
	wq_core_register_handler(wq, &wq_keys_h);
	return 0;
}
