// SPDX-License-Identifier: GPL-2.0
/*
 * lsm6dsv.c — IIO driver for ST LSM6DSVQTR 6-axis IMU
 *
 * Clean-room driver written to the LSM6DSVQTR datasheet (Rev 3,
 * 314000021). The upstream st_lsm6dsx driver uses the older
 * LSM6DSL/DSM register map and does not support the DSV's
 * main-page FUNCTIONS_ENABLE/DEN registers or FSYNC input.
 *
 * Key differences from st_lsm6dsx:
 *   - TIMESTAMP_EN is bit6 of FUNCTIONS_ENABLE (0x50, main page)
 *   - DEN (FSYNC input) config is at 0x51, main page
 *   - 32-bit timestamp at 21.75 µs/LSB (0x40-0x43)
 *   - No embedded-page switching needed for these registers
 *
 * reGoggles EVT2: two instances on TWI2 (0x6B=IMU1 body,
 * 0x6A=IMU2 power board). INT2/DEN pin wired to camera FSYNC
 * for XVS-triggered sample synchronization.
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/regmap.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/buffer.h>
#include <linux/iio/triggered_buffer.h>
#include <linux/iio/trigger.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/interrupt.h>
#include <linux/of_irq.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/workqueue.h>

#include "lsm6dsv.h"

#define DRV_NAME "lsm6dsv"

struct lsm6dsv_data {
	struct i2c_client	*client;
	struct regmap		*regmap;
	struct device		*dev;

	/* configuration */
	u32			accel_odr_reg;	/* CTRL1[7:4] */
	u32			gyro_odr_reg;	/* CTRL2[7:4] */
	bool			den_enable;	/* FSYNC on INT2/DEN pin */
	bool			timestamp_en;

	/* runtime */
	s64			timestamp;	/* last captured timestamp */
	struct mutex		lock;
	struct delayed_work	den_watch;

	/* IRQ */
	int			irq;
	u64			irq_count;	/* INT1 DRDY pulse counter */
	bool			irq_enabled;
	struct iio_trigger	*trig;
	u32			last_chip_ts;	/* 0x40 regs @21.75us/LSB */
};

/* --- INT1 data-ready IRQ (hardware trace verification) --- */
static irqreturn_t lsm6dsv_irq_handler(int irq, void *private)
{
	struct lsm6dsv_data *data = private;

	data->irq_count++;
	if (data->trig)
		iio_trigger_poll(data->trig);
	return IRQ_HANDLED;
}

static irqreturn_t lsm6dsv_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct lsm6dsv_data *data = iio_priv(indio_dev);
	/* 0x22..0x2D: gyro XYZ then accel XYZ, LE s16 each */
	struct {
		__le16 raw[6];
		s64 ts __aligned(8);
	} scan;
	__le32 chip_ts;
	int ret;

	memset(&scan, 0, sizeof(scan));
	ret = regmap_bulk_read(data->regmap, LSM6DSV_OUTX_L_G, scan.raw,
			       sizeof(scan.raw));
	if (ret < 0)
		goto done;
	if (regmap_bulk_read(data->regmap, LSM6DSV_TIMESTAMP0, &chip_ts,
			     sizeof(chip_ts)) == 0)
		data->last_chip_ts = le32_to_cpu(chip_ts);
	/* scan order is scan_index order: accel(0..2) then gyro(3..5) */
	{
		__le16 gyro[3];

		memcpy(gyro, scan.raw, sizeof(gyro));
		memcpy(scan.raw, scan.raw + 3, 3 * sizeof(__le16));
		memcpy(scan.raw + 3, gyro, sizeof(gyro));
	}
	iio_push_to_buffers_with_timestamp(indio_dev, &scan, pf->timestamp);
done:
	iio_trigger_notify_done(indio_dev->trig);
	return IRQ_HANDLED;
}

/* --- I2C regmap config --- */
static const struct regmap_config lsm6dsv_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xFF,
	.cache_type = REGCACHE_NONE, /* IMU registers change autonomously */
};

/* --- Raw read helpers --- */
static int lsm6dsv_read_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int *val, int *val2, long mask)
{
	struct lsm6dsv_data *data = iio_priv(indio_dev);
	__le16 buf;
	int ret;
	unsigned int ts_raw;
	u8 ts_bytes[4];

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		mutex_lock(&data->lock);
		ret = regmap_bulk_read(data->regmap, chan->address,
				       &buf, sizeof(buf));
		mutex_unlock(&data->lock);
		if (ret < 0)
			return ret;
		*val = (s16)le16_to_cpu(buf);
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		switch (chan->type) {
		case IIO_ACCEL:
			/* ±2g: 0.061 mg/LSB = 598 µm/s² per LSB */
			*val = 0;
			*val2 = 598;
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_ANGL_VEL:
			/* ±250dps (set in CTRL6): 8.75 mdps/LSB = 153 µrad/s */
			*val = 0;
			*val2 = 153;
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_TEMP:
			*val = 100; /* 100 m°C per LSB */
			return IIO_VAL_INT;
		default:
			return -EINVAL;
		}

	case IIO_CHAN_INFO_SAMP_FREQ:
		/* Map ODR reg value to Hz */
		{
			u32 odr = (chan->type == IIO_ACCEL) ?
				data->accel_odr_reg : data->gyro_odr_reg;
			switch (odr) {
			case LSM6DSV_XL_ODR_1Hz875: *val = 1; *val2 = 875000; break;
			case LSM6DSV_XL_ODR_7Hz5:   *val = 7; *val2 = 500000; break;
			case LSM6DSV_XL_ODR_15H:    *val = 15; *val2 = 0; break;
			case LSM6DSV_XL_ODR_30H:    *val = 30; *val2 = 0; break;
			case LSM6DSV_XL_ODR_60H:    *val = 60; *val2 = 0; break;
			case LSM6DSV_XL_ODR_120H:   *val = 120; *val2 = 0; break;
			case LSM6DSV_XL_ODR_240H:   *val = 240; *val2 = 0; break;
			case LSM6DSV_XL_ODR_480H:   *val = 480; *val2 = 0; break;
			case LSM6DSV_XL_ODR_960H:   *val = 960; *val2 = 0; break;
			default: *val = 0; *val2 = 0; break;
			}
			return IIO_VAL_INT_PLUS_MICRO;
		}

	default:
		return -EINVAL;
	}
}

static int lsm6dsv_write_raw(struct iio_dev *indio_dev,
			      struct iio_chan_spec const *chan,
			      int val, int val2, long mask)
{
	struct lsm6dsv_data *data = iio_priv(indio_dev);
	int ret;
	u8 odr_reg;

	if (mask != IIO_CHAN_INFO_SAMP_FREQ)
		return -EINVAL;

	/* Convert Hz to ODR register nibble (DSV ladder) */
	if (val <= 7) odr_reg = LSM6DSV_XL_ODR_7Hz5;
	else if (val <= 15) odr_reg = LSM6DSV_XL_ODR_15H;
	else if (val <= 30) odr_reg = LSM6DSV_XL_ODR_30H;
	else if (val <= 60) odr_reg = LSM6DSV_XL_ODR_60H;
	else if (val <= 120) odr_reg = LSM6DSV_XL_ODR_120H;
	else if (val <= 240) odr_reg = LSM6DSV_XL_ODR_240H;
	else if (val <= 480) odr_reg = LSM6DSV_XL_ODR_480H;
	else if (val <= 960) odr_reg = LSM6DSV_XL_ODR_960H;
	else return -EINVAL;

	mutex_lock(&data->lock);
	if (chan->type == IIO_ACCEL) {
		/* Set ODR nibble [3:0], keep OP_MODE [6:4] = high-performance */
		ret = regmap_update_bits(data->regmap, LSM6DSV_CTRL1,
					 0x0F, odr_reg);
		if (!ret)
			data->accel_odr_reg = odr_reg;
	} else {
		ret = regmap_update_bits(data->regmap, LSM6DSV_CTRL2,
					 0x0F, odr_reg);
		if (!ret)
			data->gyro_odr_reg = odr_reg;
	}
	mutex_unlock(&data->lock);

	return ret;
}

/* --- Timestamp sysfs interface --- */
static ssize_t lsm6dsv_show_timestamp(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct lsm6dsv_data *data = iio_priv(indio_dev);
	u8 ts[4];
	u32 ts_raw;
	int ret;

	mutex_lock(&data->lock);
	ret = regmap_bulk_read(data->regmap, LSM6DSV_TIMESTAMP0,
			       ts, sizeof(ts));
	mutex_unlock(&data->lock);
	if (ret < 0)
		return ret;

	ts_raw = ts[0] | (ts[1] << 8) | (ts[2] << 16) | (ts[3] << 24);
	return sprintf(buf, "%u\n", ts_raw);
}

static IIO_DEVICE_ATTR(timestamp_raw, 0444,
		       lsm6dsv_show_timestamp, NULL, 0);

/* --- DEN/FSYNC sysfs interface --- */
static ssize_t lsm6dsv_show_den_status(struct device *dev,
					 struct device_attribute *attr,
					 char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct lsm6dsv_data *data = iio_priv(indio_dev);
	unsigned int den_reg;
	int ret;

	mutex_lock(&data->lock);
	ret = regmap_read(data->regmap, LSM6DSV_DEN, &den_reg);
	mutex_unlock(&data->lock);
	if (ret < 0)
		return ret;

	return sprintf(buf, "0x%02x (LVL1=%d LVL2=%d XL_EN=%d DEN_XL_G=%d)\n",
		       den_reg,
		       !!(den_reg & LSM6DSV_DEN_LVL1_EN),
		       !!(den_reg & LSM6DSV_DEN_LVL2_EN),
		       !!(den_reg & LSM6DSV_DEN_XL_EN),
		       !!(den_reg & LSM6DSV_DEN_XL_G));
}

static u8 lsm6dsv_den_value(bool enable)
{
	if (enable) {
		/*
		 * FSYNC hardware-verify mode (board-validated 2026-10-20):
		 * level-sensitive trigger + DEN level stamped into the LSB
		 * of accel X/Y/Z — the FSYNC input level becomes directly
		 * observable in the raw data (even LSBs = low, odd = high).
		 * No accel gating (DEN_XL_EN stays off).
		 */
		return LSM6DSV_DEN_LVL1_EN | LSM6DSV_DEN_X |
		       LSM6DSV_DEN_Y | LSM6DSV_DEN_Z | LSM6DSV_DEN_XL_G;
	}
	return 0x0e;   /* reset default: X/Y/Z stamp bits set */
}

/*
 * Something else on the board rewrites DEN (0x51) after boot (observed
 * 0x80 — reserved bit, freezes gyro conversion until restored; suspects
 * bypass the Linux I2C stack entirely). Re-assert the expected value;
 * the warning timestamp records when the writer struck.
 */
static void lsm6dsv_den_watch(struct work_struct *work)
{
	struct lsm6dsv_data *data =
		container_of(work, struct lsm6dsv_data, den_watch.work);
	unsigned int val;
	u8 expect = lsm6dsv_den_value(data->den_enable);

	mutex_lock(&data->lock);
	if (regmap_read(data->regmap, LSM6DSV_DEN, &val) == 0 &&
	    val != expect) {
		dev_warn_ratelimited(data->dev,
				     "DEN 0x51 hijacked: 0x%02x (expect 0x%02x), restored\n",
				     val, expect);
		regmap_write(data->regmap, LSM6DSV_DEN, expect);
	}
	mutex_unlock(&data->lock);
	schedule_delayed_work(&data->den_watch, msecs_to_jiffies(5000));
}

static ssize_t lsm6dsv_store_den_enable(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t len)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct lsm6dsv_data *data = iio_priv(indio_dev);
	bool enable;
	int ret;
	u8 den_val;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	den_val = lsm6dsv_den_value(enable);

	mutex_lock(&data->lock);
	ret = regmap_write(data->regmap, LSM6DSV_DEN, den_val);
	mutex_unlock(&data->lock);
	if (ret < 0)
		return ret;

	data->den_enable = enable;
	dev_info(data->dev, "DEN/FSYNC %s (reg 0x51 = 0x%02x)\n",
		 enable ? "enabled" : "disabled", den_val);

	return len;
}

static IIO_DEVICE_ATTR(den_status, 0444, lsm6dsv_show_den_status, NULL, 0);
static ssize_t lsm6dsv_show_den_enable(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct lsm6dsv_data *data = iio_priv(indio_dev);

	return sprintf(buf, "%u\n", data->den_enable ? 1 : 0);
}

static IIO_DEVICE_ATTR(den_enable, 0644, lsm6dsv_show_den_enable,
		       lsm6dsv_store_den_enable, 0);

/* --- INT1 DRDY gate --- */
static ssize_t lsm6dsv_show_int_enable(struct device *dev,
					   struct device_attribute *attr,
					   char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct lsm6dsv_data *data = iio_priv(indio_dev);
	unsigned int val;

	if (regmap_read(data->regmap, LSM6DSV_INT1_CTRL, &val) < 0)
		val = 0;
	return sprintf(buf, "%u\n", val ? 1 : 0);
}

static ssize_t lsm6dsv_store_int_enable(struct device *dev,
					   struct device_attribute *attr,
					   const char *buf, size_t len)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct lsm6dsv_data *data = iio_priv(indio_dev);
	bool enable;
	int ret;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	mutex_lock(&data->lock);
	/* INT1_CTRL bit0 XL_DRDY | bit1 G_DRDY; 0 mutes the pin */
	ret = regmap_write(data->regmap, LSM6DSV_INT1_CTRL,
			   enable ? 0x03 : 0x00);
	mutex_unlock(&data->lock);
	if (ret < 0)
		return ret;
	return len;
}

static IIO_DEVICE_ATTR(int_enable, 0644, lsm6dsv_show_int_enable,
			lsm6dsv_store_int_enable, 0);

/* --- INT1 DRDY counter sysfs (read = count, write = reset) --- */
static ssize_t lsm6dsv_show_irq_count(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct lsm6dsv_data *data = iio_priv(indio_dev);

	return sprintf(buf, "%llu\n", data->irq_count);
}

static ssize_t lsm6dsv_store_irq_count(struct device *dev,
					   struct device_attribute *attr,
					   const char *buf, size_t len)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct lsm6dsv_data *data = iio_priv(indio_dev);

	data->irq_count = 0;
	return len;
}

static IIO_DEVICE_ATTR(irq_count, 0644,
		       lsm6dsv_show_irq_count, lsm6dsv_store_irq_count, 0);

static struct attribute *lsm6dsv_attributes[] = {
	&iio_dev_attr_timestamp_raw.dev_attr.attr,
	&iio_dev_attr_den_status.dev_attr.attr,
	&iio_dev_attr_den_enable.dev_attr.attr,
	&iio_dev_attr_int_enable.dev_attr.attr,
	&iio_dev_attr_irq_count.dev_attr.attr,
	NULL
};

static const struct attribute_group lsm6dsv_attribute_group = {
	.attrs = lsm6dsv_attributes,
};

/* --- IIO channel definitions --- */
#define LSM6DSV_ACCEL_CHANNEL(_axis, _addr, _si) {			\
	.type = IIO_ACCEL,					\
	.modified = 1,						\
	.channel2 = IIO_MOD_##_axis,				\
	.address = _addr,					\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),		\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE) |\
		BIT(IIO_CHAN_INFO_SAMP_FREQ),			\
	.scan_index = _si,					\
	.scan_type = {						\
		.sign = 's',					\
		.realbits = 16,					\
		.storagebits = 16,				\
		.endianness = IIO_LE,				\
	},							\
}

#define LSM6DSV_GYRO_CHANNEL(_axis, _addr, _si) {			\
	.type = IIO_ANGL_VEL,					\
	.modified = 1,						\
	.channel2 = IIO_MOD_##_axis,				\
	.address = _addr,					\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),		\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE) |\
		BIT(IIO_CHAN_INFO_SAMP_FREQ),			\
	.scan_index = _si,					\
	.scan_type = {						\
		.sign = 's',					\
		.realbits = 16,					\
		.storagebits = 16,				\
		.endianness = IIO_LE,				\
	},							\
}

static const struct iio_chan_spec lsm6dsv_channels[] = {
	LSM6DSV_ACCEL_CHANNEL(X, LSM6DSV_OUTX_L_A, 0),
	LSM6DSV_ACCEL_CHANNEL(Y, LSM6DSV_OUTY_L_A, 1),
	LSM6DSV_ACCEL_CHANNEL(Z, LSM6DSV_OUTZ_L_A, 2),
	LSM6DSV_GYRO_CHANNEL(X, LSM6DSV_OUTX_L_G, 3),
	LSM6DSV_GYRO_CHANNEL(Y, LSM6DSV_OUTY_L_G, 4),
	LSM6DSV_GYRO_CHANNEL(Z, LSM6DSV_OUTZ_L_G, 5),
	IIO_CHAN_SOFT_TIMESTAMP(6),
};

static const struct iio_info lsm6dsv_info = {
	.read_raw = lsm6dsv_read_raw,
	.write_raw = lsm6dsv_write_raw,
	.attrs = &lsm6dsv_attribute_group,
};

/* --- Probe / Remove --- */
static int lsm6dsv_probe(struct i2c_client *client)
{
	struct lsm6dsv_data *data;
	struct iio_dev *indio_dev;
	unsigned int who_am_i, ctrl;
	struct device_node *np = client->dev.of_node;
	int ret;

	dev_info(&client->dev, "lsm6dsv probe (addr 0x%02x)\n", client->addr);

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	i2c_set_clientdata(client, indio_dev);
	data->client = client;
	data->dev = &client->dev;
	mutex_init(&data->lock);

	data->regmap = devm_regmap_init_i2c(client, &lsm6dsv_regmap_config);
	if (IS_ERR(data->regmap))
		return PTR_ERR(data->regmap);

	/* Verify identity */
	ret = regmap_read(data->regmap, LSM6DSV_WHO_AM_I_REG, &who_am_i);
	if (ret < 0) {
		dev_err(&client->dev, "failed to read WHO_AM_I: %d\n", ret);
		return ret;
	}
	if (who_am_i != LSM6DSV_WHO_AM_I_VAL) {
		dev_err(&client->dev, "WHO_AM_I mismatch: 0x%02x (expect 0x%02x)\n",
			who_am_i, LSM6DSV_WHO_AM_I_VAL);
		return -ENODEV;
	}
	dev_info(&client->dev, "LSM6DSV detected (WHO_AM_I=0x%02x)\n", who_am_i);

	/* Read DT properties */
	if (np) {
		u32 val;
		if (!of_property_read_u32(np, "accel-odr", &val))
			data->accel_odr_reg = val;
		else
			data->accel_odr_reg = LSM6DSV_XL_ODR_120H;

		if (!of_property_read_u32(np, "gyro-odr", &val))
			data->gyro_odr_reg = val;
		else
			data->gyro_odr_reg = LSM6DSV_G_ODR_120H;

		data->den_enable = of_property_read_bool(np, "den-enable");
		data->timestamp_en = of_property_read_bool(np, "timestamp-enable");
		if (!data->timestamp_en)
			data->timestamp_en = true; /* enable by default */
	} else {
		data->accel_odr_reg = LSM6DSV_XL_ODR_120H;
		data->gyro_odr_reg = LSM6DSV_G_ODR_120H;
		data->timestamp_en = true;
	}

	/* Configure sensor */
	mutex_lock(&data->lock);

	/* Software reset */
	regmap_write(data->regmap, LSM6DSV_CTRL3, LSM6DSV_SW_RESET);
	msleep(50);

	/* CTRL3: BDU=1, IF_INC=1 (auto-increment for burst reads) */
	regmap_write(data->regmap, LSM6DSV_CTRL3,
		     LSM6DSV_BDU | LSM6DSV_IF_INC);

	/*
	 * CTRL1/CTRL2: OP_MODE=000 (high-performance) in [6:4] + ODR
	 * nibble in [3:0]. The DSV ODR field is the LOW nibble — writing
	 * the classic LSM6DSL-style 0x70 here would select power-down.
	 */
	regmap_write(data->regmap, LSM6DSV_CTRL1, data->accel_odr_reg);
	regmap_write(data->regmap, LSM6DSV_CTRL2, data->gyro_odr_reg);

	/* CTRL6: gyro FS ±250 dps (8.75 mdps/LSB); LPF1 stays widest */
	regmap_update_bits(data->regmap, LSM6DSV_CTRL6,
			   LSM6DSV_CTRL6_FS_G_MASK, LSM6DSV_FS_G_250DPS);

	/* CTRL8: accel FS ±2 g (0.061 mg/LSB) */
	regmap_update_bits(data->regmap, LSM6DSV_CTRL8,
			   LSM6DSV_CTRL8_FS_XL_MASK, LSM6DSV_FS_XL_2G);

	/* Enable timestamp — FUNCTIONS_ENABLE (0x50) bit6, MAIN PAGE */
	if (data->timestamp_en) {
		ret = regmap_write(data->regmap, LSM6DSV_FUNCTIONS_ENABLE,
				   LSM6DSV_TIMESTAMP_EN);
		if (ret < 0)
			dev_warn(&client->dev, "timestamp enable failed: %d\n", ret);
		else
			dev_info(&client->dev, "timestamp enabled (0x50=0x%02x)\n",
				 LSM6DSV_TIMESTAMP_EN);
	}

	/* Enable DEN/FSYNC if requested — DEN (0x51), MAIN PAGE */
	if (data->den_enable) {
		u8 den_val = LSM6DSV_DEN_LVL1_EN | LSM6DSV_DEN_X |
			     LSM6DSV_DEN_Y | LSM6DSV_DEN_Z |
			     LSM6DSV_DEN_XL_G;
		ret = regmap_write(data->regmap, LSM6DSV_DEN, den_val);
		if (ret < 0)
			dev_warn(&client->dev, "DEN enable failed: %d\n", ret);
		else
			dev_info(&client->dev, "DEN/FSYNC enabled (0x51=0x%02x)\n",
				 den_val);
	}

	/* Request INT1 data-ready IRQ — counts DRDY pulses on the pin */
	data->irq = client->irq;
	if (data->irq > 0) {
		ret = devm_request_irq(&client->dev, data->irq,
				       lsm6dsv_irq_handler,
				       IRQF_TRIGGER_RISING, "lsm6dsv_drdy",
				       data);
		if (ret < 0) {
			dev_warn(&client->dev, "IRQ request failed: %d\n",
				 ret);
		} else {
			data->irq_enabled = true;
			/*
			 * FUNCTIONS_ENABLE bit7 = INTERRUPTS_ENABLE: master
			 * gate for ALL interrupt generation — without it the
			 * INT1 pin never toggles regardless of INT1_CTRL.
			 */
			regmap_update_bits(data->regmap,
					   LSM6DSV_FUNCTIONS_ENABLE,
					   LSM6DSV_INTERRUPTS_EN,
					   LSM6DSV_INTERRUPTS_EN);
			/*
			 * CTRL4 bit1 = DRDY_PULSED: 65µs pulse per DRDY.
			 * Default is latched mode — the pin sticks HIGH after
			 * the first data-ready (one edge total, then silent).
			 */
			regmap_update_bits(data->regmap, LSM6DSV_CTRL4,
					   LSM6DSV_DRDY_PULSED,
					   LSM6DSV_DRDY_PULSED);
			/* INT1_CTRL: bit0 = XL_DRDY, bit1 = G_DRDY */
			regmap_write(data->regmap, LSM6DSV_INT1_CTRL, 0x03);
			dev_info(&client->dev,
				 "INT1 DRDY armed (irq=%d, counting)\n",
				 data->irq);
		}
	}

	/* Verify configuration took effect */
	regmap_read(data->regmap, LSM6DSV_CTRL1, &ctrl);
	dev_info(&client->dev, "verify: CTRL1=0x%02x (accel, expect 0x%02x)\n",
		 ctrl, data->accel_odr_reg);

	regmap_read(data->regmap, LSM6DSV_CTRL2, &ctrl);
	dev_info(&client->dev, "verify: CTRL2=0x%02x (gyro, expect 0x%02x)\n",
		 ctrl, data->gyro_odr_reg);

	regmap_read(data->regmap, LSM6DSV_CTRL6, &ctrl);
	dev_info(&client->dev, "verify: CTRL6=0x%02x (FS_G, expect 0x%02x)\n",
		 ctrl, LSM6DSV_FS_G_250DPS);

	regmap_read(data->regmap, LSM6DSV_FUNCTIONS_ENABLE, &ctrl);
	dev_info(&client->dev, "verify: FUNCTIONS_ENABLE=0x%02x "
		 "(expect 0x%02x)\n", ctrl, LSM6DSV_TIMESTAMP_EN);

	regmap_read(data->regmap, LSM6DSV_DEN, &ctrl);
	dev_info(&client->dev, "verify: DEN=0x%02x\n", ctrl);

	mutex_unlock(&data->lock);

	/* Register IIO device */
	indio_dev->dev.parent = &client->dev;
	indio_dev->name = DRV_NAME;
	indio_dev->info = &lsm6dsv_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = lsm6dsv_channels;
	indio_dev->num_channels = ARRAY_SIZE(lsm6dsv_channels);

	/* Triggered buffer fed by the INT1 DRDY irq: the hard-irq polls
	 * the trigger, the poll thread bulk-reads gyro+accel and pushes
	 * with the irq-arrival timestamp */
	data->trig = devm_iio_trigger_alloc(&client->dev, "%s-dev%d",
					    indio_dev->name,
					    iio_device_id(indio_dev));
	if (data->trig) {
		iio_trigger_set_drvdata(data->trig, indio_dev);
		ret = devm_iio_trigger_register(&client->dev, data->trig);
		if (ret < 0) {
			dev_warn(&client->dev, "trigger register failed: %d\n",
				 ret);
			data->trig = NULL;
		}
	}
	ret = devm_iio_triggered_buffer_setup(&client->dev, indio_dev,
					      iio_pollfunc_store_time,
					      lsm6dsv_trigger_handler,
					      NULL);
	if (ret < 0)
		dev_warn(&client->dev, "buffer setup failed: %d\n", ret);
	else
		dev_info(&client->dev, "triggered buffer registered\n");

	ret = devm_iio_device_register(&client->dev, indio_dev);
	if (ret < 0) {
		dev_err(&client->dev, "failed to register IIO device: %d\n", ret);
		return ret;
	}

	dev_info(&client->dev, "lsm6dsv registered: addr=0x%02x "
		 "accel_odr=0x%02x gyro_odr=0x%02x ts=%s den=%s irq=%d\n",
		 client->addr, data->accel_odr_reg, data->gyro_odr_reg,
		 data->timestamp_en ? "on" : "off",
		 data->den_enable ? "on" : "off", data->irq);

	INIT_DELAYED_WORK(&data->den_watch, lsm6dsv_den_watch);
	schedule_delayed_work(&data->den_watch, msecs_to_jiffies(2000));

	return 0;
}

static void lsm6dsv_remove(struct i2c_client *client)
{
	struct iio_dev *indio_dev = i2c_get_clientdata(client);
	struct lsm6dsv_data *data = iio_priv(indio_dev);

	cancel_delayed_work_sync(&data->den_watch);

	/* Power down accel + gyro */
	mutex_lock(&data->lock);
	regmap_write(data->regmap, LSM6DSV_CTRL1, LSM6DSV_XL_ODR_OFF);
	regmap_write(data->regmap, LSM6DSV_CTRL2, LSM6DSV_G_ODR_OFF);
	mutex_unlock(&data->lock);

	dev_info(&client->dev, "lsm6dsv removed\n");
}

static const struct of_device_id lsm6dsv_of_match[] = {
	{ .compatible = "st,lsm6dsv" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, lsm6dsv_of_match);

static const struct i2c_device_id lsm6dsv_id[] = {
	{ "lsm6dsv", 0 },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, lsm6dsv_id);

static struct i2c_driver lsm6dsv_driver = {
	.driver = {
		.name = DRV_NAME,
		.of_match_table = lsm6dsv_of_match,
	},
	.probe = lsm6dsv_probe,
	.remove = lsm6dsv_remove,
	.id_table = lsm6dsv_id,
};

module_i2c_driver(lsm6dsv_driver);

MODULE_AUTHOR("reGoggles");
MODULE_DESCRIPTION("ST LSM6DSVQTR 6-axis IMU driver with FSYNC support");
MODULE_LICENSE("GPL v2");
