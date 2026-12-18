// SPDX-License-Identifier: GPL-2.0
/*
 * samd21-bridge.c — reGoggles MODULE2 SAMD21 IO bridge (I2C client).
 *
 * The module exposes 8 GPIO, 4 PWM and 4 ADC channels behind one I2C slave
 * (SAMD21, SERCOM3) sitting on the shared camera bus (V881 TWI1). This
 * driver presents them through the standard kernel subsystems so userspace
 * treats them like any other GPIO/PWM/ADC:
 *
 *   gpiochip  8 lines  (gpioset/gpioget, libgpiod, gpio-keys, ...)
 *   pwmchip   4 channels
 *   IIO       4 voltage channels, 12 bit
 *   sysfs     version, build_id, config_state, boot_count
 *
 * Wire protocol: see the MODULE2 bridge wire-protocol SPEC in the MCU firmware project.
 * Every upstream access is a two-message transfer (pointer write, then a
 * separate read or write). The driver NEVER issues a zero-length upstream
 * write: the sunxi TWI controller misprograms that case and stalls for its
 * full 3 s timeout (SPEC §2.2). Zero-length messages arriving on the fwd
 * adapter (SMBus QUICK probes) are translated into a register read.
 *
 * v2.1 firmware also forwards a downstream bus (SERCOM2 -> J9); this driver
 * registers it as a second adapter ("samd21-bridge-fwd"). Scan probes are
 * translated to register reads, bounded by a short engine budget, and
 * confirmed with a 3-attempt majority to filter the SI1151 comparator's
 * spurious ACKs.
 */
#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/gpio/driver.h>
#include <linux/pwm.h>
#include <linux/iio/iio.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/math64.h>
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/ktime.h>

#include "samd21-bridge.h"

#define SAMD21_BRIDGE_GPIO_COUNT	8
#define SAMD21_BRIDGE_PWM_COUNT	4
#define SAMD21_BRIDGE_ADC_COUNT	4

/* A level-low PH6 must not spin the parent thread forever when the line is
 * stuck low without a source (or the module stops answering I2C). After a
 * few empty dispatches the parent IRQ is disabled and retried once a second;
 * a real pending source is still latched by the module and is delivered on
 * the retry. */
#define SAMD21_IRQ_EMPTY_LIMIT	8
#define SAMD21_IRQ_RETRY_MS	1000

struct samd21_bridge {
	struct i2c_client *client;
	struct mutex lock;		/* one transaction at a time */
	struct gpio_chip gpio;
	struct pwm_chip pwm;
	u8 dir_shadow;			/* cached GPIO_DIR		     */
	u8 out_shadow;			/* cached GPIO_OUT		     */
	u8 version;
	u32 build_id;
	atomic_t rx_count;		/* PH6 forwarding IRQs seen            */
	atomic_t rx_errors;		/* parent-thread I2C failures          */
	atomic_t line_count[SAMD21_BRIDGE_GPIO_COUNT];
	u64 rx_last_ns;			/* boottime of the last one            */
	int rx_irq;			/* 0 = no PH6 line in the DT           */
	struct irq_domain *irq_domain;	/* 8 nested GPIO source IRQs           */
	struct irq_chip irq_chip;
	struct mutex irq_lock;		/* irqchip mask/type serialization     */
	u8 irq_line_rise;		/* configured per-line edges           */
	u8 irq_line_fall;
	u8 irq_line_enabled;		/* requested/unmasked lines            */
	u8 irq_hw_rise;			/* masks last written to the module    */
	u8 irq_hw_fall;
	u8 irq_cfg;			/* cached CFG (enable + polarity)      */
	struct delayed_work irq_retry;	/* re-enable after an empty-IRQ burst  */
	unsigned int empty_irqs;	/* consecutive empty parent IRQs       */
	bool irq_disabled;		/* parent IRQ disabled by the guard    */
	struct i2c_adapter fwd_adap;	/* downstream bus (SERCOM2 -> J9)  */
};

/* ── register access ─────────────────────────────────────────────────── */

/*
 * One transaction per register block: the firmware answers a read with a
 * burst of consecutive registers, so a multi-byte read costs a single
 * transfer. Never issue a zero-length write — the sunxi TWI controller
 * misprograms that case and stalls for its full 3 s timeout (SPEC §2.2).
 */
static int samd21_read(struct samd21_bridge *priv, u8 reg, u8 *buf, size_t len)
{
	struct i2c_client *client = priv->client;
	struct i2c_msg msgs[2];
	int ret;

	msgs[0].addr = client->addr;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = &reg;

	msgs[1].addr = client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = buf;

	mutex_lock(&priv->lock);
	ret = i2c_transfer(client->adapter, msgs, 2);
	mutex_unlock(&priv->lock);

	return ret == 2 ? 0 : (ret < 0 ? ret : -EIO);
}

static int samd21_write(struct samd21_bridge *priv, u8 reg, const u8 *buf, size_t len)
{
	struct i2c_client *client = priv->client;
	u8 tmp[8];
	struct i2c_msg msg;
	int ret;

	/* Registers are single-byte; the only multi-byte writes are the
	 * little-endian OTA fields, which this driver does not touch. */
	if (len > sizeof(tmp) - 1)
		return -EINVAL;

	tmp[0] = reg;
	memcpy(&tmp[1], buf, len);

	msg.addr = client->addr;
	msg.flags = 0;
	msg.len = len + 1;
	msg.buf = tmp;

	mutex_lock(&priv->lock);
	ret = i2c_transfer(client->adapter, &msg, 1);
	mutex_unlock(&priv->lock);

	return ret == 1 ? 0 : (ret < 0 ? ret : -EIO);
}

static int samd21_write_u8(struct samd21_bridge *priv, u8 reg, u8 val)
{
	return samd21_write(priv, reg, &val, 1);
}

static int samd21_read_u8(struct samd21_bridge *priv, u8 reg, u8 *val)
{
	return samd21_read(priv, reg, val, 1);
}

/* ── GPIO ────────────────────────────────────────────────────────────── */

static int samd21_gpio_get_direction(struct gpio_chip *chip, unsigned int offset)
{
	struct samd21_bridge *priv = gpiochip_get_data(chip);

	return (priv->dir_shadow & BIT(offset)) ? GPIO_LINE_DIRECTION_OUT
						: GPIO_LINE_DIRECTION_IN;
}

static int samd21_gpio_direction_input(struct gpio_chip *chip, unsigned int offset)
{
	struct samd21_bridge *priv = gpiochip_get_data(chip);
	u8 dir = priv->dir_shadow & ~BIT(offset);
	int ret;

	ret = samd21_write_u8(priv, RG_REG_GPIO_DIR, dir);
	if (ret)
		return ret;
	priv->dir_shadow = dir;
	return 0;
}

static int samd21_gpio_direction_output(struct gpio_chip *chip, unsigned int offset,
					int value)
{
	struct samd21_bridge *priv = gpiochip_get_data(chip);
	u8 out = value ? (priv->out_shadow | BIT(offset))
		       : (priv->out_shadow & ~BIT(offset));
	u8 dir = priv->dir_shadow | BIT(offset);
	int ret;

	/* Set the level first so the pin does not glitch when it becomes an
	 * output. The firmware drives inputs from the OUT latch, so writing
	 * OUT while the pin is still an input is harmless. */
	ret = samd21_write_u8(priv, RG_REG_GPIO_OUT, out);
	if (ret)
		return ret;
	priv->out_shadow = out;

	ret = samd21_write_u8(priv, RG_REG_GPIO_DIR, dir);
	if (ret)
		return ret;
	priv->dir_shadow = dir;
	return 0;
}

static int samd21_gpio_get(struct gpio_chip *chip, unsigned int offset)
{
	struct samd21_bridge *priv = gpiochip_get_data(chip);
	u8 val;
	int ret;

	ret = samd21_read_u8(priv, RG_REG_GPIO_IN, &val);
	if (ret)
		return ret;
	return !!(val & BIT(offset));
}

static void samd21_gpio_set(struct gpio_chip *chip, unsigned int offset, int value)
{
	struct samd21_bridge *priv = gpiochip_get_data(chip);
	u8 out = value ? (priv->out_shadow | BIT(offset))
		       : (priv->out_shadow & ~BIT(offset));

	if (samd21_write_u8(priv, RG_REG_GPIO_OUT, out) == 0)
		priv->out_shadow = out;
}

static int samd21_gpio_set_config(struct gpio_chip *chip, unsigned int offset,
				  unsigned long config)
{
	/* The module has fixed pull-ups and no drive-strength control. */
	return -ENOTSUPP;
}

/* ── GPIO interrupt sources (protocol v2.3) ─────────────────────────────
 * The module aggregates all eight expansion lines and drives PA15 low while
 * any sticky source bit is set. PH6 is therefore a level interrupt; the
 * threaded parent reads INTFWD_SRC, clears exactly those bits, and dispatches
 * the matching child IRQs. A consumer asks for a line with gpio_to_irq() /
 * the DT and chooses its edge through the standard irq_set_type() path.
 *
 * The irqchip only programs lines that are actually requested: mask/unmask
 * maintain irq_line_enabled, and the bus sync writes the intersection of
 * enabled lines and their configured edges. Lines nobody requested stay at
 * the firmware's power-on mask (both edges off). */
static void samd21_irq_mask(struct irq_data *d)
{
	struct samd21_bridge *priv = irq_data_get_irq_chip_data(d);

	priv->irq_line_enabled &= (u8)~BIT(d->hwirq);
}

static void samd21_irq_unmask(struct irq_data *d)
{
	struct samd21_bridge *priv = irq_data_get_irq_chip_data(d);

	priv->irq_line_enabled |= (u8)BIT(d->hwirq);
}

static int samd21_irq_set_type(struct irq_data *d, unsigned int type)
{
	struct samd21_bridge *priv = irq_data_get_irq_chip_data(d);
	u8 bit = (u8)BIT(d->hwirq);

	if (d->hwirq >= SAMD21_BRIDGE_GPIO_COUNT)
		return -EINVAL;

	switch (type & IRQ_TYPE_SENSE_MASK) {
	case IRQ_TYPE_NONE:
		/* No trigger requested yet: keep the current per-line choice. */
		return 0;
	case IRQ_TYPE_EDGE_RISING:
		priv->irq_line_rise |= bit;
		priv->irq_line_fall &= (u8)~bit;
		break;
	case IRQ_TYPE_EDGE_FALLING:
		priv->irq_line_rise &= (u8)~bit;
		priv->irq_line_fall |= bit;
		break;
	case IRQ_TYPE_EDGE_BOTH:
		priv->irq_line_rise |= bit;
		priv->irq_line_fall |= bit;
		break;
	default:
		/* The module detects edges only; a level request would never
		 * be acknowledged and could hold PH6 low forever. */
		return -EINVAL;
	}
	return 0;
}

static void samd21_irq_bus_lock(struct irq_data *d)
{
	struct samd21_bridge *priv = irq_data_get_irq_chip_data(d);

	mutex_lock(&priv->irq_lock);
}

static void samd21_irq_sync(struct samd21_bridge *priv)
{
	u8 rise = priv->irq_line_rise & priv->irq_line_enabled;
	u8 fall = priv->irq_line_fall & priv->irq_line_enabled;
	bool want_on = priv->irq_line_enabled != 0;
	bool was_on = (priv->irq_cfg & RG_INTFWD_CFG_EN) != 0;

	/* Disable before dropping masks so the last line cannot leave a
	 * pending edge behind; enable only after the masks are in place. */
	if (!want_on && was_on) {
		u8 cfg = priv->irq_cfg & ~RG_INTFWD_CFG_EN;

		if (samd21_write_u8(priv, RG_REG_INTFWD_CFG, cfg))
			return;
		priv->irq_cfg = cfg;
	}

	if (rise != priv->irq_hw_rise || fall != priv->irq_hw_fall) {
		/* Two registers, two transactions: the module has no atomic
		 * pair. If the second fails the cache is left unchanged and
		 * the next sync rewrites both. */
		if (samd21_write_u8(priv, RG_REG_INTFWD_RISE, rise))
			return;
		if (samd21_write_u8(priv, RG_REG_INTFWD_FALL, fall))
			return;
		priv->irq_hw_rise = rise;
		priv->irq_hw_fall = fall;
	}

	if (want_on && !was_on) {
		u8 cfg = priv->irq_cfg | RG_INTFWD_CFG_EN;

		if (samd21_write_u8(priv, RG_REG_INTFWD_CFG, cfg))
			return;
		priv->irq_cfg = cfg;
	}
}

static void samd21_irq_bus_sync_unlock(struct irq_data *d)
{
	struct samd21_bridge *priv = irq_data_get_irq_chip_data(d);

	samd21_irq_sync(priv);
	mutex_unlock(&priv->irq_lock);
}

static int samd21_irq_domain_map(struct irq_domain *d, unsigned int virq,
				 irq_hw_number_t hwirq)
{
	struct samd21_bridge *priv = d->host_data;

	if (hwirq >= SAMD21_BRIDGE_GPIO_COUNT)
		return -EINVAL;

	/* chip_data must exist before the core installs the chip: setting
	 * the handler runs the irq_bus_lock callback, which resolves the
	 * private data through irq_data_get_irq_chip_data(). */
	irq_set_chip_data(virq, priv);
	irq_set_chip_and_handler(virq, &priv->irq_chip, handle_simple_irq);
	irq_set_noprobe(virq);
	return 0;
}

static const struct irq_domain_ops samd21_irq_domain_ops = {
	.map = samd21_irq_domain_map,
	.xlate = irq_domain_xlate_twocell,
};

static int samd21_gpio_to_irq(struct gpio_chip *chip, unsigned int offset)
{
	struct samd21_bridge *priv = gpiochip_get_data(chip);

	if (!priv->irq_domain)
		return -ENXIO;
	return irq_create_mapping(priv->irq_domain, offset);
}

static void samd21_irq_domain_remove(void *data)
{
	struct samd21_bridge *priv = data;

	if (priv->irq_domain) {
		irq_domain_remove(priv->irq_domain);
		priv->irq_domain = NULL;
	}
}

/* ── PWM ─────────────────────────────────────────────────────────────── */

static int samd21_pwm_apply(struct pwm_chip *chip, struct pwm_device *pwm,
			    const struct pwm_state *state)
{
	struct samd21_bridge *priv = container_of(chip, struct samd21_bridge, pwm);
	u8 duty;

	if (pwm->hwpwm >= SAMD21_BRIDGE_PWM_COUNT)
		return -EINVAL;

	if (!state->enabled || !state->duty_cycle)
		duty = 0;
	else if (state->duty_cycle >= state->period)
		duty = 0xFF;
	else
		/* 64-bit division must go through div64_u64(): the kernel image
		 * has no libgcc __udivdi3 on 32-bit targets (modpost error). */
		duty = (u8)div64_u64(state->duty_cycle * 255, state->period);

	/* The module fixes the PWM frequency (~1 kHz / ~2.9 kHz); only the
	 * duty cycle is settable. */
	return samd21_write_u8(priv, RG_REG_PWM_BASE + pwm->hwpwm, duty);
}

static const struct pwm_ops samd21_pwm_ops = {
	.apply = samd21_pwm_apply,
	.owner = THIS_MODULE,
};

/* ── IIO (ADC) ───────────────────────────────────────────────────────── */

static int samd21_adc_read_raw(struct iio_dev *indio_dev,
			       struct iio_chan_spec const *chan,
			       int *val, int *val2, long mask)
{
	struct samd21_bridge *priv = *(struct samd21_bridge **)iio_priv(indio_dev);
	u8 buf[2];
	int ret;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	/* L and H in one transaction, both from the same cached background
	 * conversion (SPEC §4.4) — no straddle possible. */
	ret = samd21_read(priv, RG_REG_ADC_BASE + chan->channel * 2, buf, 2);
	if (ret)
		return ret;

	*val = ((buf[1] & 0x0F) << 8) | buf[0];
	return IIO_VAL_INT;
}

static const struct iio_info samd21_adc_info = {
	.read_raw = samd21_adc_read_raw,
};

#define SAMD21_ADC_CHANNEL(idx)					\
	{							\
		.type = IIO_VOLTAGE,				\
		.indexed = 1,					\
		.channel = (idx),				\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),	\
	}

static const struct iio_chan_spec samd21_adc_channels[] = {
	SAMD21_ADC_CHANNEL(0),
	SAMD21_ADC_CHANNEL(1),
	SAMD21_ADC_CHANNEL(2),
	SAMD21_ADC_CHANNEL(3),
};

/* ── sysfs identity ──────────────────────────────────────────────────── */

static ssize_t version_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u.%u\n", priv->version >> 4, priv->version & 0xF);
}
static DEVICE_ATTR_RO(version);

static ssize_t build_id_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%08x\n", priv->build_id);
}
static DEVICE_ATTR_RO(build_id);

static ssize_t config_state_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret = samd21_read_u8(priv, RG_REG_CONFIG_STATE, &v);

	return ret ? ret : sysfs_emit(buf, "%u\n", v);
}
static DEVICE_ATTR_RO(config_state);

static ssize_t boot_count_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret = samd21_read_u8(priv, RG_REG_BOOT_COUNT, &v);

	return ret ? ret : sysfs_emit(buf, "%u\n", v);
}
static DEVICE_ATTR_RO(boot_count);

/* ── interrupt aggregator sysfs (protocol v2.3) ─────────────────────────
 * Raw view of the module side, used by the debug page and bring-up tests.
 * The standard consumer interface is the gpiochip irqchip above; these
 * attributes let a human drive masks without requesting an IRQ. */
static bool samd21_intfwd_ok(struct samd21_bridge *priv)
{
	return priv->version >= RG_INTFWD_PROTO_MIN;
}

static int samd21_intfwd_cfg_read(struct samd21_bridge *priv, u8 *cfg)
{
	return samd21_read_u8(priv, RG_REG_INTFWD_CFG, cfg);
}

static ssize_t intfwd_enable_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 cfg;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = samd21_intfwd_cfg_read(priv, &cfg);
	return ret ? ret : sysfs_emit(buf, "%u\n", !!(cfg & RG_INTFWD_CFG_EN));
}

static ssize_t intfwd_enable_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 cfg, val;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = kstrtou8(buf, 0, &val);
	if (ret)
		return ret;
	ret = samd21_intfwd_cfg_read(priv, &cfg);
	if (ret)
		return ret;
	cfg = val ? (cfg | RG_INTFWD_CFG_EN) : (cfg & ~RG_INTFWD_CFG_EN);
	ret = samd21_write_u8(priv, RG_REG_INTFWD_CFG, cfg);
	if (!ret)
		priv->irq_cfg = cfg;
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(intfwd_enable);

static ssize_t intfwd_rise_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = samd21_read_u8(priv, RG_REG_INTFWD_RISE, &v);
	return ret ? ret : sysfs_emit(buf, "0x%02x\n", v);
}

static ssize_t intfwd_rise_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = kstrtou8(buf, 0, &v);
	if (ret)
		return ret;
	ret = samd21_write_u8(priv, RG_REG_INTFWD_RISE, v);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(intfwd_rise);

static ssize_t intfwd_fall_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = samd21_read_u8(priv, RG_REG_INTFWD_FALL, &v);
	return ret ? ret : sysfs_emit(buf, "0x%02x\n", v);
}

static ssize_t intfwd_fall_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = kstrtou8(buf, 0, &v);
	if (ret)
		return ret;
	ret = samd21_write_u8(priv, RG_REG_INTFWD_FALL, v);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(intfwd_fall);

static ssize_t intfwd_pending_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = samd21_read_u8(priv, RG_REG_INTFWD_SRC, &v);
	return ret ? ret : sysfs_emit(buf, "0x%02x\n", v);
}
static DEVICE_ATTR_RO(intfwd_pending);

static ssize_t intfwd_level_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = samd21_read_u8(priv, RG_REG_INTFWD_LEVEL, &v);
	return ret ? ret : sysfs_emit(buf, "0x%02x\n", v);
}
static DEVICE_ATTR_RO(intfwd_level);

static ssize_t intfwd_count_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 b[4];
	u32 count;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = samd21_read(priv, RG_REG_INTFWD_CNT, b, sizeof(b));
	if (ret)
		return ret;
	count = b[0] | (b[1] << 8) | (b[2] << 16) | ((u32)b[3] << 24);
	return sysfs_emit(buf, "%u\n", count);
}
static DEVICE_ATTR_RO(intfwd_count);

static ssize_t intfwd_line_count_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	int len = 0;
	unsigned int i;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	for (i = 0; i < SAMD21_BRIDGE_GPIO_COUNT; i++)
		len += sysfs_emit_at(buf, len, i ? " %d" : "%d",
				     atomic_read(&priv->line_count[i]));
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}
static DEVICE_ATTR_RO(intfwd_line_count);

static ssize_t intfwd_clear_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = kstrtou8(buf, 0, &v);
	if (ret)
		return ret;
	ret = samd21_write_u8(priv, RG_REG_INTFWD_SRC, v);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(intfwd_clear);

static ssize_t intfwd_fire_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	u8 v;
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = kstrtou8(buf, 0, &v);
	if (ret)
		return ret;
	ret = samd21_write_u8(priv, RG_REG_INTFWD_FIRE, v);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(intfwd_fire);

/* Clear every pending source and the module's total counter in one go. */
static ssize_t intfwd_reset_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	int ret;

	if (!samd21_intfwd_ok(priv))
		return -EOPNOTSUPP;
	ret = samd21_write_u8(priv, RG_REG_INTFWD_SRC, 0xFF);
	if (ret)
		return ret;
	ret = samd21_write_u8(priv, RG_REG_INTFWD_CNT, 0);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(intfwd_reset);

static void samd21_intfwd_retry(struct work_struct *work)
{
	struct samd21_bridge *priv = container_of(work, struct samd21_bridge,
						  irq_retry.work);

	if (priv->irq_disabled) {
		priv->irq_disabled = false;
		enable_irq(priv->client->irq);
	}
}

/*
 * Parent thread for PH6. The module holds the line low until every pending
 * source bit is cleared, so this runs once per aggregate event, reads the
 * source mask, clears exactly those bits and dispatches the child IRQs.
 * A new edge between the read and the clear sets a fresh bit (the firmware
 * is W1C), which re-triggers PH6 after the ONESHOT unmasks it.
 */
static irqreturn_t samd21_intfwd_thread(int irq, void *data)
{
	struct samd21_bridge *priv = data;
	u8 src;
	unsigned int bit;
	int ret;

	ret = samd21_read_u8(priv, RG_REG_INTFWD_SRC, &src);
	if (ret || !src) {
		if (ret)
			atomic_inc(&priv->rx_errors);

		/* Empty dispatch: the line is low without a source, or the
		 * module did not answer. Do not return HANDLED forever on a
		 * level line: disable the parent and retry after 1 s. The
		 * module keeps a real source latched, so the retry delivers
		 * it; a genuinely stuck line costs one probe per second. */
		if (++priv->empty_irqs >= SAMD21_IRQ_EMPTY_LIMIT &&
		    !priv->irq_disabled) {
			priv->empty_irqs = 0;
			priv->irq_disabled = true;
			disable_irq_nosync(priv->client->irq);
			schedule_delayed_work(&priv->irq_retry,
					      msecs_to_jiffies(SAMD21_IRQ_RETRY_MS));
		}
		return IRQ_HANDLED;
	}

	priv->empty_irqs = 0;
	priv->rx_last_ns = ktime_get_boottime_ns();
	atomic_inc(&priv->rx_count);

	ret = samd21_write_u8(priv, RG_REG_INTFWD_SRC, src);
	if (ret)
		atomic_inc(&priv->rx_errors);

	for (bit = 0; bit < SAMD21_BRIDGE_GPIO_COUNT; bit++) {
		if (!(src & BIT(bit)))
			continue;
		atomic_inc(&priv->line_count[bit]);
		if (priv->irq_domain)
			generic_handle_domain_irq(priv->irq_domain, bit);
	}

	return IRQ_HANDLED;
}

static ssize_t rx_count_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);

	if (!priv->rx_irq)
		return -ENODEV;
	return sysfs_emit(buf, "%d\n", atomic_read(&priv->rx_count));
}
static DEVICE_ATTR_RO(rx_count);

static ssize_t rx_clear_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);
	unsigned int i;

	if (!priv->rx_irq)
		return -ENODEV;
	atomic_set(&priv->rx_count, 0);
	atomic_set(&priv->rx_errors, 0);
	for (i = 0; i < SAMD21_BRIDGE_GPIO_COUNT; i++)
		atomic_set(&priv->line_count[i], 0);
	priv->rx_last_ns = 0;
	return count;
}
static DEVICE_ATTR_WO(rx_clear);

static ssize_t rx_last_ms_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);

	if (!priv->rx_irq)
		return -ENODEV;
	return sysfs_emit(buf, "%llu\n",
			  div_u64(priv->rx_last_ns, NSEC_PER_MSEC));
}
static DEVICE_ATTR_RO(rx_last_ms);

static ssize_t irq_errors_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct samd21_bridge *priv = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", atomic_read(&priv->rx_errors));
}
static DEVICE_ATTR_RO(irq_errors);

static struct attribute *samd21_bridge_attrs[] = {
	&dev_attr_version.attr,
	&dev_attr_build_id.attr,
	&dev_attr_config_state.attr,
	&dev_attr_boot_count.attr,
	&dev_attr_intfwd_enable.attr,
	&dev_attr_intfwd_rise.attr,
	&dev_attr_intfwd_fall.attr,
	&dev_attr_intfwd_pending.attr,
	&dev_attr_intfwd_level.attr,
	&dev_attr_intfwd_count.attr,
	&dev_attr_intfwd_line_count.attr,
	&dev_attr_intfwd_clear.attr,
	&dev_attr_intfwd_fire.attr,
	&dev_attr_intfwd_reset.attr,
	&dev_attr_rx_count.attr,
	&dev_attr_rx_clear.attr,
	&dev_attr_rx_last_ms.attr,
	&dev_attr_irq_errors.attr,
	NULL,
};
ATTRIBUTE_GROUPS(samd21_bridge);

/* ── probe / remove ──────────────────────────────────────────────────── */

/* ── downstream I2C forward (SERCOM2 master -> J9, protocol v2.1) ────── */

#define SAMD21_FWD_MAX_XFER	31
#define SAMD21_FWD_POLL_MS	6000	/* cover the engine's 5 s bound: a stretching slave is waited out, not reported as a spurious miss */

/*
 * Run one downstream transaction: stage target + write payload + read
 * count, arm, then poll FWD_STAT until the main loop on the module has
 * finished. Results come back in a single read from FWD_STAT — the read
 * pointer parks at FWD_RBUF, so [stat, reslen, data...] is one transfer.
 * Uses raw i2c_transfer under priv->lock (the register helpers take the
 * same lock themselves; recursing would deadlock).
 */
static int samd21_fwd_xfer(struct samd21_bridge *priv, u16 addr,
			   const u8 *wbuf, u16 wlen, u8 *rbuf, u16 rlen,
			   bool probe, bool combined)
{
	struct i2c_client *client = priv->client;
	u8 stage[4 + SAMD21_FWD_MAX_XFER];
	u8 go[2] = { RG_REG_FWD_GO, RG_FWD_GO_KEY };
	struct i2c_msg msgs[2];
	int ret, i;
	u8 res[2 + SAMD21_FWD_MAX_XFER];
	u8 statptr;
	unsigned long deadline;

	if (wlen > SAMD21_FWD_MAX_XFER || rlen > SAMD21_FWD_MAX_XFER)
		return -EOPNOTSUPP;

	/* Probe => short engine budget; combined => the write phase is followed
	 * by a repeated START instead of a STOP (standard register read; the
	 * BMP280 requires it). */
	if (combined)
		go[1] = probe ? RG_FWD_GO_KEY_COMBINED_PROBE
			      : RG_FWD_GO_KEY_COMBINED;
	else
		go[1] = probe ? RG_FWD_GO_KEY_PROBE : RG_FWD_GO_KEY;

	/* Two transactions: (1) one auto-increment burst stages
	 * TGT/WCNT/RCNT + the WBUF payload (the slave parks its pointer on
	 * the WBUF FIFO), (2) a separate 2-byte write arms the GO with the
	 * 0x5A key. The old single-burst form put the GO register address
	 * (0x3C) and key (0x5A) where the parked WBUF/STAT registers
	 * receive them, so GO never fired for wlen >= 1. */
	/* Scan probes are staged by samd21_fwd_probe(): a 0x00 pointer
	 * write plus a 1-byte read, the register-read shape the SI1151
	 * tolerates. Never stage a zero-length transaction here: bare
	 * address-class shapes poke the module's comparator into
	 * multi-second SCL holds (measured 2026-12-09). */
	stage[0] = RG_REG_FWD_TGT;
	stage[1] = addr & 0x7f;
	stage[2] = wlen;
	stage[3] = rlen;
	for (i = 0; i < wlen; i++)
		stage[4 + i] = wbuf[i];

	msgs[0].addr = client->addr;
	msgs[0].flags = 0;
	msgs[0].len = 4 + wlen;
	msgs[0].buf = stage;
	msgs[1].addr = client->addr;
	msgs[1].flags = 0;
	msgs[1].len = 2;
	msgs[1].buf = go;

	mutex_lock(&priv->lock);
	/* Space consecutive transfers out. Two failure modes live between
	 * the spacing thresholds, both measured on the bench (2026-12-09):
	 *  - below ~2 ms between probes the SI1151 module GRABS SCL and
	 *    holds it for seconds (every i2cdetect probe then fails until
	 *    the module lets go on its own);
	 *  - below ~500 us between upstream transactions the module slave
	 *    trips TWI1 9th-clock timeouts and the failures cascade.
	 * 400-800 us suffices here — the TWI1 recovery window is the only
	 * constraint (the SI1151's probe-rate sensitivity is paced inside
	 * the engine's pure-probe path, 40 ms per scan probe). The fwd
	 * adapter
	 * only serves J9 devices — the product GPIO/PWM/ADC path runs on the
	 * upstream bus and is unaffected. */
	usleep_range(400, 800);
	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret != 2) {
		mutex_unlock(&priv->lock);
		return ret < 0 ? ret : -EIO;
	}

	/* The first poll used to land microseconds after the GO transaction,
	 * while the slave is still finishing its STOP processing and arming
	 * the engine — probing it then intermittently trips a 9th-clock
	 * timeout on TWI1 (reproduced from userspace with back-to-back
	 * ioctls: zero gap fails ~2/5, a 500 us gap is 5/5 stable). The
	 * downstream transaction runs milliseconds anyway, so this head
	 * start costs nothing. */
	usleep_range(400, 800);

	/* Poll pointer must live in a dedicated byte: res[0] receives the
	 * STAT byte on every read, so reusing it as the register pointer (or
	 * seeding it with the RG_FWD_STAT_BUSY bit, 0x01) polls the VERSION
	 * register instead of STAT — the busy/RESLEN checks then read garbage
	 * (spurious -EIO) and the ~500 us re-poll can trip the slave into a
	 * 9th-clock timeout (sunxi "drv-mode: xfer failed"). */
	statptr = RG_REG_FWD_STAT;
	deadline = jiffies + msecs_to_jiffies(SAMD21_FWD_POLL_MS);
	while (time_before(jiffies, deadline)) {
		msgs[0].len = 1;
		msgs[0].buf = &statptr;		/* reg ptr = FWD_STAT	 */
		msgs[1].addr = client->addr;
		msgs[1].flags = I2C_M_RD;
		msgs[1].len = 2 + rlen;
		msgs[1].buf = res;

		ret = i2c_transfer(client->adapter, msgs, 2);
		if (ret != 2)
			break;
		if (!(res[0] & RG_FWD_STAT_BUSY))
			goto done;
		/* Poll gently: a 400-800 us poll storm during the engine's
		 * pure-probe pacing turned out to be the one remaining
		 * difference between i2cdetect scans (clamped) and shell-loop
		 * scans (clean) — the module does not tolerate a sustained
		 * upstream transaction stream. 2-4 ms keeps TWI1 quiet. */
		usleep_range(2000, 4000);
	}
	mutex_unlock(&priv->lock);
	return ret < 0 ? ret : (res[0] & RG_FWD_STAT_BUSY ? -ETIMEDOUT : -EIO);

done:
	mutex_unlock(&priv->lock);
	if (res[0] & RG_FWD_STAT_ERR)
		return -ENXIO;
	if (res[1] != rlen)
		return -EIO;
	/* Copy the payload for EVERY read shape. The old `if (quick_probe)`
	 * here skipped the copy for normal reads, so every register read
	 * returned zeros while reporting success. */
	if (rlen && rbuf)
		memcpy(rbuf, &res[2], rlen);
	return 0;
}

/* Scan probe, robust against the SI1151's address-comparator glitches.
 *
 * i2cdetect probes every address with an address-only shape; this module's
 * comparator both spuriously ACKs absent addresses and occasionally misses
 * the real one (0x53). A single translated register-read attempt therefore
 * produced false positives and false negatives. Do up to three attempts and
 * require a majority (2): the real device answers in milliseconds, a
 * spurious ACK is transient, and the short probe budget in the engine keeps
 * a glitched attempt cheap.
 */
static int samd21_fwd_probe(struct samd21_bridge *priv, u16 addr, u8 *rbuf)
{
	u8 reg = 0x00, val = 0;
	int ok = 0, ret = -ENXIO, i;

	for (i = 0; i < 3; i++) {
		u8 tmp;

		ret = samd21_fwd_xfer(priv, addr, &reg, 1, &tmp, 1, true, true);
		if (!ret) {
			val = tmp;
			if (++ok >= 2)
				break;
		}
	}

	/* Pace probes: a sustained stream is what pokes the comparator into
	 * glitching. One gap per user-visible probe, not per attempt. */
	usleep_range(5000, 10000);

	if (ok >= 2) {
		if (rbuf)
			*rbuf = val;
		return 0;
	}
	return ret ?: -ENXIO;
}

static int samd21_fwd_master_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
				  int num)
{
	struct samd21_bridge *priv = adap->algo_data;

	/* One GO runs a write phase then a read phase. A combined transfer
	 * (num=2 write+read, the standard register read) joins them with a
	 * repeated START; write-only/read-only transfers end each phase with
	 * a STOP. Scan-shaped probes are translated to a register read before
	 * they reach this switch. Everything else (chains of 3+, NOSTART,
	 * 10-bit) is out of scope for a control bus. */
	switch (num) {
	case 1:
		if (msgs[0].flags & I2C_M_RD) {
			/* SMBus READ_BYTE (i2cdetect -r) is an address-only
			 * read; translate it to the same safe register-read
			 * probe as the quick-write path. */
			if (msgs[0].len == 1)
				return samd21_fwd_probe(priv, msgs[0].addr,
							msgs[0].buf) ?: 1;
			return samd21_fwd_xfer(priv, msgs[0].addr, NULL, 0,
					       msgs[0].buf, msgs[0].len,
					       false, false) ?: 1;
		}
		/* Zero-length write = SMBus QUICK = a scan probe. */
		if (msgs[0].len == 0)
			return samd21_fwd_probe(priv, msgs[0].addr, NULL) ?: 1;
		return samd21_fwd_xfer(priv, msgs[0].addr, msgs[0].buf,
				       msgs[0].len, NULL, 0, false, false) ?: 1;
	case 2:
		if ((msgs[0].flags & I2C_M_RD) || !(msgs[1].flags & I2C_M_RD))
			break;
		return samd21_fwd_xfer(priv, msgs[0].addr, msgs[0].buf,
				       msgs[0].len, msgs[1].buf,
				       msgs[1].len, false, true) ?: 2;
	}
	return -EOPNOTSUPP;
}

static u32 samd21_fwd_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm samd21_fwd_algo = {
	.master_xfer = samd21_fwd_master_xfer,
	.functionality = samd21_fwd_func,
};

/* Boot order on reGoggles EVT2: rc.modules insmods this driver (~7s) but the
 * TWI1 host runs in AMP drv (packet) mode, which only answers once the E907
 * remoteproc is up and its share-irq handshake completes (~11s). The very
 * first ID reads therefore fail (-EINVAL, engine not ready) and without a
 * retry the module would never bind without a manual rebind. Retry the
 * identification for a bounded window; a genuinely absent module still
 * fails the probe, just later. */
#define SAMD21_PROBE_RETRY_MS	250
#define SAMD21_PROBE_ID_RETRIES	40	/* 40 x 250ms = 10s identification window */

static int samd21_bridge_probe(struct i2c_client *client)
{
	struct samd21_bridge *priv;
	struct iio_dev *indio_dev;
	u8 id, ver, build[4];
	int ret;

	priv = devm_kzalloc(&client->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	mutex_init(&priv->lock);
	mutex_init(&priv->irq_lock);
	atomic_set(&priv->rx_count, 0);
	atomic_set(&priv->rx_errors, 0);
	for (unsigned int i = 0; i < SAMD21_BRIDGE_GPIO_COUNT; i++)
		atomic_set(&priv->line_count[i], 0);
	i2c_set_clientdata(client, priv);
	dev_set_drvdata(&client->dev, priv);

	/* Identify before registering anything: a wrong address or an absent
	 * module must fail the probe instead of exposing dead GPIO lines.
	 * See SAMD21_PROBE_* above for why this is a bounded retry loop. */
	{
		int tries;

		for (tries = 0;; tries++) {
			ret = samd21_read_u8(priv, RG_REG_ID, &id);
			if (ret == 0)
				break;
			if (tries >= SAMD21_PROBE_ID_RETRIES)
				return dev_err_probe(&client->dev, ret,
						     "no response at 0x%02x\n",
						     client->addr);
			msleep(SAMD21_PROBE_RETRY_MS);
		}
	}
	if (id != client->addr)
		return dev_err_probe(&client->dev, -ENODEV,
				     "ID register says 0x%02x, expected 0x%02x\n",
				     id, client->addr);

	ret = samd21_read_u8(priv, RG_REG_VERSION, &ver);
	if (ret)
		return ret;
	priv->version = ver;

	ret = samd21_read(priv, RG_REG_BUILD_ID, build, sizeof(build));
	if (ret)
		return ret;
	priv->build_id = build[0] | (build[1] << 8) | (build[2] << 16) |
			 ((u32)build[3] << 24);

	/* Cache the direction/output shadows so read-modify-write operations
	 * do not need an extra round trip. */
	ret = samd21_read_u8(priv, RG_REG_GPIO_DIR, &priv->dir_shadow);
	if (ret)
		return ret;
	ret = samd21_read_u8(priv, RG_REG_GPIO_OUT, &priv->out_shadow);
	if (ret)
		return ret;

	/* Protocol v2.3: register the eight source lines as a proper IRQ
	 * controller before the gpiochip so to_irq() is live as soon as the
	 * chip appears. Older modules keep the gpiochip but have no irqchip. */
	if (ver >= RG_INTFWD_PROTO_MIN) {
		/* A previous driver instance may have left masks and a pending
		 * source behind. Start from a clean slate: no line armed, no
		 * stale aggregate holding PH6 low. Consumers arm their lines
		 * through the irqchip after the gpiochip appears. */
		ret = samd21_read_u8(priv, RG_REG_INTFWD_CFG, &priv->irq_cfg);
		if (ret)
			return ret;
		ret = samd21_write_u8(priv, RG_REG_INTFWD_RISE, 0);
		if (ret)
			return ret;
		ret = samd21_write_u8(priv, RG_REG_INTFWD_FALL, 0);
		if (ret)
			return ret;
		ret = samd21_write_u8(priv, RG_REG_INTFWD_SRC, 0xFF);
		if (ret)
			return ret;
		priv->irq_hw_rise = 0;
		priv->irq_hw_fall = 0;

		priv->irq_chip.name = "samd21-bridge";
		priv->irq_chip.irq_mask = samd21_irq_mask;
		priv->irq_chip.irq_unmask = samd21_irq_unmask;
		priv->irq_chip.irq_set_type = samd21_irq_set_type;
		priv->irq_chip.irq_bus_lock = samd21_irq_bus_lock;
		priv->irq_chip.irq_bus_sync_unlock = samd21_irq_bus_sync_unlock;
		priv->irq_chip.flags = IRQCHIP_SKIP_SET_WAKE;

		priv->irq_domain = irq_domain_add_linear(client->dev.of_node,
							 SAMD21_BRIDGE_GPIO_COUNT,
							 &samd21_irq_domain_ops,
							 priv);
		if (!priv->irq_domain)
			return dev_err_probe(&client->dev, -ENOMEM,
					     "IRQ domain registration failed\n");

		ret = devm_add_action_or_reset(&client->dev,
					       samd21_irq_domain_remove, priv);
		if (ret)
			return ret;

		priv->gpio.to_irq = samd21_gpio_to_irq;
	}

	priv->gpio.label = "samd21-bridge";
	priv->gpio.parent = &client->dev;
	priv->gpio.owner = THIS_MODULE;
	priv->gpio.base = -1;
	priv->gpio.ngpio = SAMD21_BRIDGE_GPIO_COUNT;
	priv->gpio.can_sleep = true;
	priv->gpio.get_direction = samd21_gpio_get_direction;
	priv->gpio.direction_input = samd21_gpio_direction_input;
	priv->gpio.direction_output = samd21_gpio_direction_output;
	priv->gpio.get = samd21_gpio_get;
	priv->gpio.set = samd21_gpio_set;
	priv->gpio.set_config = samd21_gpio_set_config;

	ret = devm_gpiochip_add_data(&client->dev, &priv->gpio, priv);
	if (ret)
		return dev_err_probe(&client->dev, ret, "gpiochip registration failed\n");

	priv->pwm.dev = &client->dev;
	priv->pwm.ops = &samd21_pwm_ops;
	priv->pwm.npwm = SAMD21_BRIDGE_PWM_COUNT;

	ret = devm_pwmchip_add(&client->dev, &priv->pwm);
	if (ret)
		return dev_err_probe(&client->dev, ret, "pwmchip registration failed\n");

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*priv));
	if (!indio_dev)
		return -ENOMEM;
	*((struct samd21_bridge **)iio_priv(indio_dev)) = priv;
	indio_dev->name = "samd21-bridge";
	indio_dev->info = &samd21_adc_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = samd21_adc_channels;
	indio_dev->num_channels = SAMD21_BRIDGE_ADC_COUNT;

	ret = devm_iio_device_register(&client->dev, indio_dev);
	if (ret)
		return dev_err_probe(&client->dev, ret, "iio registration failed\n");

	/* Protocol v2.1+: the downstream forward bus (SERCOM2 -> J9). Devices
	 * on the ecosystem connector then show up as children of this
	 * adapter and are driven by their ordinary drivers. */
	if (ver >= 0x21) {
		priv->fwd_adap.owner = THIS_MODULE;
		priv->fwd_adap.algo = &samd21_fwd_algo;
		priv->fwd_adap.algo_data = priv;
		priv->fwd_adap.dev.parent = &client->dev;
		priv->fwd_adap.dev.of_node = client->dev.of_node;
		strscpy(priv->fwd_adap.name, "samd21-bridge-fwd",
			sizeof(priv->fwd_adap.name));

		ret = i2c_add_adapter(&priv->fwd_adap);
		if (ret)
			return dev_err_probe(&client->dev, ret,
					     "forward adapter registration failed\n");
	}

	/* Parent IRQ: PH6 is a level-low line held by the module until the
	 * source bits are cleared, so the handler must run in process
	 * context (I2C) and ONESHOT prevents a re-entry until it is done. */
	INIT_DELAYED_WORK(&priv->irq_retry, samd21_intfwd_retry);
	if (priv->irq_domain && client->irq > 0) {
		ret = devm_request_threaded_irq(&client->dev, client->irq,
						NULL, samd21_intfwd_thread,
						IRQF_ONESHOT, "samd21-intfwd",
						priv);
		if (ret)
			dev_warn(&client->dev,
				 "PH6 forwarding IRQ unavailable (%d); send side only\n",
				 ret);
		else
			priv->rx_irq = client->irq;
	}

	dev_info(&client->dev,
		 "SAMD21 IO bridge v%u.%u build %08x at 0x%02x%s%s%s\n",
		 ver >> 4, ver & 0xF, priv->build_id, client->addr,
		 ver >= 0x21 ? " + fwd" : "",
		 priv->irq_domain ? " + irq" : "",
		 priv->rx_irq ? " + intfwd-rx" : "");
	return 0;
}

static const struct of_device_id samd21_bridge_of_match[] = {
	{ .compatible = "regoggles,samd21-bridge" },
	{ }
};
MODULE_DEVICE_TABLE(of, samd21_bridge_of_match);

static const struct i2c_device_id samd21_bridge_id[] = {
	{ "samd21-bridge", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, samd21_bridge_id);

static void samd21_bridge_remove(struct i2c_client *client)
{
	struct samd21_bridge *priv = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&priv->irq_retry);
	if (priv->irq_disabled) {
		priv->irq_disabled = false;
		enable_irq(priv->client->irq);
	}

	/* i2c_add_adapter is the only MANUAL registration in probe (gpio/pwm/
	 * iio are devm-managed). Without this delete the adapter outlives the
	 * module: rmmod frees priv, the zombie adapter keeps its sysfs entry
	 * pointing into freed memory — i2cdetect -l segfaults, every i2c tool
	 * dies after, and the stale device sits in devices_kset for the
	 * reboot walk to trip over. */
	if (priv->fwd_adap.algo)
		i2c_del_adapter(&priv->fwd_adap);
}

static struct i2c_driver samd21_bridge_driver = {
	.driver = {
		.name = "samd21-bridge",
		.of_match_table = samd21_bridge_of_match,
		.dev_groups = samd21_bridge_groups,
	},
	.probe = samd21_bridge_probe,
	.remove = samd21_bridge_remove,
	.id_table = samd21_bridge_id,
};
module_i2c_driver(samd21_bridge_driver);

MODULE_AUTHOR("reGoggles");
MODULE_DESCRIPTION("reGoggles MODULE2 SAMD21 IO bridge (GPIO/PWM/ADC over I2C)");
MODULE_LICENSE("GPL v2");